/*

Kasaria -- A powerful and High efficiency MIDI Synth based on TiMidity
Copyright (C) 2026 Kiptunor

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.

ksr_dsm.c

Direct Sample Mixing (Requires pre-resampling to be performed at soundfont loading)

*/

#include "ksr_internal.h"

#if defined(__AVX2__) && !defined(LOOKUP_HACK)
    #define KSR_DSM_SIMD 1
    #include <immintrin.h>
    #define DSM_BLOCK 8
    #define KSR_DSM_MAX_INCR (1L << 27)
    #define KSR_DSM_MAX_IDX  0x7F000000L
    #define KSR_DSM_MIN_IDX  (-0x7F000000L)
    static inline int dsm_block_ok(long ofs, long incr, long lim, long data_len)
    {
        if (incr <= 0 || incr > KSR_DSM_MAX_INCR || ofs < 0)
            return 0;
        if (ofs + (long)DSM_BLOCK * incr >= lim)
            return 0;
    
        long base = ofs >> FRACTION_BITS;
        if (base > KSR_DSM_MAX_IDX || base < KSR_DSM_MIN_IDX)
            return 0;
    
        long hi = (ofs + (long)(DSM_BLOCK - 1) * incr) >> FRACTION_BITS;
        if (hi + 1 >= (data_len >> FRACTION_BITS))
            return 0;
    
        return 1;
    }
    
    static inline void dsm_block8(long ofs, long incr, const sample_t *__restrict src, sample_t *__restrict dest)
    {
        long    base = ofs >> FRACTION_BITS;
        int32_t lo   = (int32_t)(ofs & FRACTION_MASK);
        int32_t inc  = (int32_t)incr;
    
        __m256i kv   = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
        __m256i t    = _mm256_add_epi32(_mm256_set1_epi32(lo), _mm256_mullo_epi32(kv, _mm256_set1_epi32(inc)));
        __m256i q    = _mm256_srai_epi32(t, FRACTION_BITS);
        __m256i frac = _mm256_and_si256(t, _mm256_set1_epi32((int)FRACTION_MASK));
        __m256i idx  = _mm256_add_epi32(_mm256_set1_epi32((int32_t)base), q);
    
        __m256i g    = _mm256_i32gather_epi32((const int *)src, idx, 2);
        __m256i v1   = _mm256_srai_epi32(_mm256_slli_epi32(g, 16), 16);
        __m256i v2   = _mm256_srai_epi32(g, 16);
    
        __m256i d    = _mm256_mullo_epi32(_mm256_sub_epi32(v2, v1), frac);
        d            = _mm256_add_epi32(_mm256_srai_epi32(d, FRACTION_BITS), v1);
    
        _mm_storeu_si128((__m128i *)dest, _mm_packs_epi32(_mm256_castsi256_si128(d), _mm256_extracti128_si256(d, 1)));
    }
#else
    #define KSR_DSM_SIMD 0
#endif






sample_t *mix_sample_voice(Kasaria *ksr, int v, long *countptr)
{
    Voice    *vp    = &ksr->voice[v];
    sample_t *src   = vp->sample->data;
    sample_t *dest  = ksr->resample_buffer;
    long      ofs   = vp->sample_offset;
    long      incr  = vp->sample_increment;
    long      end   = vp->sample->data_length;
    long      count = *countptr;
    long      i;
    int       looping;
    long      max_idx;

    if(!src || count <= 0)
    {
        *countptr = 0;
        return ksr->resample_buffer;
    }

    /* Pre-resampled path only: samples are rate-normalized at load time.
     * Pitch is preserved via sample_increment (computed from note/root_freq). */
    if(incr == 0)
        incr = (1L << FRACTION_BITS);

    max_idx = (end >> FRACTION_BITS) - 1;
    
    if(max_idx < 0)
    {
        vp->status = VOICE_FREE;
        *countptr = 0;
        return ksr->resample_buffer;
    }

    looping = (vp->sample->modes & MODES_LOOPING) && ((vp->sample->modes & MODES_ENVELOPE) || (vp->status == VOICE_ON || vp->status == VOICE_SUSTAINED));

    if(looping)
    {
        long le = vp->sample->loop_end;
        long ls = vp->sample->loop_start;
        long ll = le - ls;
        long le_idx = (le >> FRACTION_BITS);
        long ls_idx = (ls >> FRACTION_BITS);
        int  pingpong = (vp->sample->modes & MODES_PINGPONG) != 0;

        if(ll <= 0 || le <= 0)
        {
            vp->status = VOICE_FREE;
            *countptr = 0;
            return ksr->resample_buffer;
        }

        for(i = 0; i < count; i++)
        {
            long idx, frac, i2;
            sample_t v1, v2;

            if(pingpong)
            {
                if(incr > 0)
                {
                    while(ofs >= le)
                    {
                        ofs  = le - (ofs - le) - 1;
                        incr = -incr;
                        
                        if(ofs < ls)
                        {
                            ofs = ls;
                            break;
                        }
                    }
                }
                else
                {
                    while(ofs < ls)
                    {
                        ofs  = ls + (ls - ofs);
                        incr = -incr;
                        
                        if(ofs >= le)
                        {
                            ofs = le - 1;
                            break;
                        }
                    }
                }
            }
            else
            {
                if(ofs >= le)
                    ofs = ls + ((ofs - le) % ll);
                
                if(ofs < ls)
                    ofs = ls;
            }

            idx = ofs >> FRACTION_BITS;
            if(idx < 0)
                idx = 0;
            
            if(idx > max_idx)
                idx = max_idx;

            // Fastest interpolation: linear (2-point).
            i2 = idx + 1;
            if(!pingpong)
            {
                if(i2 >= le_idx)
                    i2 = ls_idx;
            }
            else
            {
                if(i2 > max_idx)
                    i2 = max_idx;
            }
            if(i2 < 0)
                i2 = 0;
            
            if(i2 > max_idx)
                i2 = max_idx;

            v1      = src[idx];
            v2      = src[i2];
            frac    = ofs & FRACTION_MASK;
            dest[i] = (sample_t)(v1 + (((v2 - v1) * frac) >> FRACTION_BITS));
            ofs    += incr;
        }

        vp->sample_offset    = ofs;
        vp->sample_increment = incr;
        
        return ksr->resample_buffer;
    }

#if KSR_DSM_SIMD
    while((count - i) >= DSM_BLOCK && dsm_block_ok(ofs, incr, max_idx << FRACTION_BITS, end))
    {
        dsm_block8(ofs, incr, src, &dest[i]);
        ofs += (long)DSM_BLOCK * incr;
        i   += DSM_BLOCK;
    }
#endif

    for(i = 0; i < count; i++)
    {
        long idx = ofs >> FRACTION_BITS;
        long frac;
        long i2;
        sample_t v1, v2;

        if(idx < 0 || idx >= max_idx)
            break;

        i2 = idx + 1;
        
        if(i2 > max_idx)
            i2 = max_idx;
        
        v1      = src[idx];
        v2      = src[i2];
        frac    = ofs & FRACTION_MASK;
        dest[i] = (sample_t)(v1 + (((v2 - v1) * frac) >> FRACTION_BITS));
        ofs    += incr;
    }

    if(i < count)
    {
        // reached end
        vp->status = VOICE_FREE;
        *countptr = i;
    }
    else
        vp->sample_offset = ofs;
    

    return ksr->resample_buffer;
}

sample_t *mix_sample_voice_right(Kasaria *ksr, int v, long *countptr)
{
    Voice    *vp   = &ksr->voice[v];
    sample_t *src;
    sample_t *dest = ksr->resample_buffer_right;
    long      ofs;
    long      incr;
    long      end;
    long      count = *countptr;
    long      i;
    int       looping;
    long      max_idx;

    if(!vp->sample_right)
    {
        memset(ksr->resample_buffer_right, 0, *countptr * sizeof(sample_t));
        return ksr->resample_buffer_right;
    }

    src  = vp->sample_right->data;
    ofs  = vp->sample_offset_right;
    incr = vp->sample_increment_right;
    end  = vp->sample_right->data_length;

    if(!src || count <= 0)
    {
        *countptr = 0;
        return ksr->resample_buffer_right;
    }

    if(incr == 0)
        incr = (1L << FRACTION_BITS);

    max_idx = (end >> FRACTION_BITS) - 1;
    
    if(max_idx < 0)
    {
        *countptr = 0;
        return ksr->resample_buffer_right;
    }

    looping = (vp->sample_right->modes & MODES_LOOPING) && ((vp->sample_right->modes & MODES_ENVELOPE) || (vp->status == VOICE_ON || vp->status == VOICE_SUSTAINED));

    if(looping)
    {
        long le       = vp->sample_right->loop_end;
        long ls       = vp->sample_right->loop_start;
        long ll       = le - ls;
        long le_idx   = (le >> FRACTION_BITS);
        long ls_idx   = (ls >> FRACTION_BITS);
        int  pingpong = (vp->sample_right->modes & MODES_PINGPONG) != 0;

        if(ll <= 0 || le <= 0)
        {
            *countptr = 0;
            return ksr->resample_buffer_right;
        }

        for(i = 0; i < count; i++)
        {
            long idx, i2, frac;
            sample_t v1, v2;

            if(pingpong)
            {
                if(incr > 0)
                {
                    while(ofs >= le)
                    {
                        ofs  = le - (ofs - le) - 1;
                        incr = -incr;
                        
                        if(ofs < ls)
                        {
                            ofs = ls;
                            break;
                        }
                    }
                }
                else
                {
                    while(ofs < ls)
                    {
                        ofs  = ls + (ls - ofs);
                        incr = -incr;
                        
                        if(ofs >= le)
                        {
                            ofs = le - 1;
                            break;
                        }
                    }
                }
            }
            else
            {
                if(ofs >= le)
                    ofs = ls + ((ofs - le) % ll);
                
                if(ofs < ls)
                    ofs = ls;
            }

            idx = ofs >> FRACTION_BITS;
            
            if(idx < 0)
                idx = 0;
            
            if(idx > max_idx)
                idx = max_idx;
            
            i2 = idx + 1;
            
            if(!pingpong)
            {
                if(i2 >= le_idx)
                    i2 = ls_idx;
            }
            else if(i2 > max_idx)
                i2 = max_idx;
            
            if(i2 < 0)
                i2 = 0;
            
            if(i2 > max_idx)
                i2 = max_idx;

            v1      = src[idx];
            v2      = src[i2];
            frac    = ofs & FRACTION_MASK;
            dest[i] = (sample_t)(v1 + (((v2 - v1) * frac) >> FRACTION_BITS));
            ofs    += incr;
        }

        vp->sample_offset_right    = ofs;
        vp->sample_increment_right = incr;
        
        return ksr->resample_buffer_right;
    }

#if KSR_DSM_SIMD
    while((count - i) >= DSM_BLOCK && dsm_block_ok(ofs, incr, max_idx << FRACTION_BITS, end))
    {
        dsm_block8(ofs, incr, src, &dest[i]);
        ofs += (long)DSM_BLOCK * incr;
        i   += DSM_BLOCK;
    }
#endif

    for(i = 0; i < count; i++)
    {
        long idx = ofs >> FRACTION_BITS;
        long i2, frac;
        sample_t v1, v2;

        if(idx < 0 || idx >= max_idx)
            break;
        
        i2 = idx + 1;
        
        if(i2 > max_idx)
            i2 = max_idx;
        
        v1      = src[idx];
        v2      = src[i2];
        frac    = ofs & FRACTION_MASK;
        dest[i] = (sample_t)(v1 + (((v2 - v1) * frac) >> FRACTION_BITS));
        ofs    += incr;
    }

    if(i < count)
        *countptr = i;
    else
        vp->sample_offset_right = ofs;

    return ksr->resample_buffer_right;
}