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