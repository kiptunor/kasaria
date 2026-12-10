/*

Kasaria -- A powerful and High efficiency MIDI Synth based on TiMidity
Copyright (C) 1995 Tuukka Toivonen <toivonen@clinet.fi>
Copyright (C) 2026 Kiptunor

Suddenly, you realize that this program is free software; you get
an overwhelming urge to redistribute it and/or modify it under the
terms of the GNU General Public License as published by the Free
Software Foundation; either version 2 of the License, or (at your
option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received another copy of the GNU General Public
License along with this program; if not, write to the Free
Software Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
I bet they'll be amazed.

mix.c */







#define KSR_RELEASE_FAST_FREE 9500 // free voices below this → fast release

// release-rate multiplier under pressure
#define KSR_RELEASE_FAST_MULT 4 // Larger multiplication shorter release





#ifndef KSR_USE_MIX_SIMD
    #define KSR_USE_MIX_SIMD 1
#endif


#include <malloc.h>


#include "ext_deps/log_c/log.h"
#include "ksr_internal.h"



#if defined(__AVX2__) && !defined(LOOKUP_HACK) && KSR_USE_MIX_SIMD
    #define KSR_MIX_SIMD 1
    #include <immintrin.h>
    #define MIX_BLOCK 8

/* 8 input samples -> 16 interleaved stereo outputs:
   lp[2k] += left*s_k, lp[2k+1] += right*s_k. */
static inline void mix_stereo_block(f32 *__restrict lp, const sample_t *__restrict sp, long left, long right)
{
    __m256i s  = _mm256_cvtepi16_epi32(_mm_loadu_si128((const __m128i *)sp));
    __m256i l  = _mm256_mullo_epi32(s, _mm256_set1_epi32((int)left));
    __m256i r  = _mm256_mullo_epi32(s, _mm256_set1_epi32((int)right));
    __m256  fl = _mm256_cvtepi32_ps(l);
    __m256  fr = _mm256_cvtepi32_ps(r);

    __m256  t0 = _mm256_unpacklo_ps(fl, fr);
    __m256  t1 = _mm256_unpackhi_ps(fl, fr);
    __m256  o0 = _mm256_permute2f128_ps(t0, t1, 0x20);
    __m256  o1 = _mm256_permute2f128_ps(t0, t1, 0x31);

    _mm256_storeu_ps(lp, _mm256_add_ps(_mm256_loadu_ps(lp), o0));
    _mm256_storeu_ps(lp + 8, _mm256_add_ps(_mm256_loadu_ps(lp + 8), o1));
}

static inline void mix_stereo_block_lr(f32 *__restrict lp, const sample_t *__restrict sp_l, const sample_t *__restrict sp_r, long left, long right)
{
    __m256i sl = _mm256_cvtepi16_epi32(_mm_loadu_si128((const __m128i *)sp_l));
    __m256i sr = _mm256_cvtepi16_epi32(_mm_loadu_si128((const __m128i *)sp_r));
    __m256i ll = _mm256_mullo_epi32(sl, _mm256_set1_epi32((int)left));
    __m256i rr = _mm256_mullo_epi32(sr, _mm256_set1_epi32((int)right));
    __m256  fl = _mm256_cvtepi32_ps(ll);
    __m256  fr = _mm256_cvtepi32_ps(rr);

    __m256  t0 = _mm256_unpacklo_ps(fl, fr);
    __m256  t1 = _mm256_unpackhi_ps(fl, fr);
    __m256  o0 = _mm256_permute2f128_ps(t0, t1, 0x20);
    __m256  o1 = _mm256_permute2f128_ps(t0, t1, 0x31);

    _mm256_storeu_ps(lp, _mm256_add_ps(_mm256_loadu_ps(lp), o0));
    _mm256_storeu_ps(lp + 8, _mm256_add_ps(_mm256_loadu_ps(lp + 8), o1));
}

// 8 input samples -> add left*s_k to lp[2k] only (one channel of stereo).
static inline void mix_single_block(f32 *__restrict lp, const sample_t *__restrict sp, long left)
{
    __m256i s  = _mm256_cvtepi16_epi32(_mm_loadu_si128((const __m128i *)sp));
    __m256i p  = _mm256_mullo_epi32(s, _mm256_set1_epi32((int)left));
    __m256  f  = _mm256_cvtepi32_ps(p);
    __m256  z  = _mm256_setzero_ps();

    __m256  t0 = _mm256_unpacklo_ps(f, z);
    __m256  t1 = _mm256_unpackhi_ps(f, z);
    __m256  o0 = _mm256_permute2f128_ps(t0, t1, 0x20);
    __m256  o1 = _mm256_permute2f128_ps(t0, t1, 0x31);

    _mm256_storeu_ps(lp, _mm256_add_ps(_mm256_loadu_ps(lp), o0));
    _mm256_storeu_ps(lp + 8, _mm256_add_ps(_mm256_loadu_ps(lp + 8), o1));
}

// 8 input samples -> add left*s_k to lp[k] (mono).
static inline void mix_mono_block(f32 *__restrict lp, const sample_t *__restrict sp, long left)
{
    __m256i s = _mm256_cvtepi16_epi32(_mm_loadu_si128((const __m128i *)sp));
    __m256i p = _mm256_mullo_epi32(s, _mm256_set1_epi32((int)left));
    __m256  f = _mm256_cvtepi32_ps(p);
    _mm256_storeu_ps(lp, _mm256_add_ps(_mm256_loadu_ps(lp), f));
}
#else
    #define KSR_MIX_SIMD 0
#endif

// Returns 1 if envelope runs out
int recompute_envelope(Kasaria *ksr, int v)
{
    int stage;

    stage = ksr->voice[v].envelope_stage;

    if(stage > 5)
    {
        // Envelope ran out.
        int tmp              = (ksr->voice[v].status == VOICE_DIE); // Already displayed as dead
        ksr->voice[v].status = VOICE_FREE;
        free_voice_push(ksr, v);
        if(!tmp)
            return 1;
    }

    if(ksr->voice[v].sample->modes & MODES_ENVELOPE)
    {
        if(ksr->voice[v].status == VOICE_ON || ksr->voice[v].status == VOICE_SUSTAINED)
        {
            if(stage > 2)
            {
                // Freeze envelope until note turns off. Trumpets want this.
                ksr->voice[v].envelope_increment = 0;
                return 0;
            }
        }
    }
    ksr->voice[v].envelope_stage = stage + 1;
    if(ksr->voice[v].envelope_volume == ksr->voice[v].sample->envelope_offset[stage] || (stage > 2 && ksr->voice[v].envelope_volume < ksr->voice[v].sample->envelope_offset[stage]))
        return recompute_envelope(ksr, v);

    ksr->voice[v].envelope_target    = ksr->voice[v].sample->envelope_offset[stage];
    ksr->voice[v].envelope_increment = ksr->voice[v].sample->envelope_rate[stage];
    if(ksr->voice[v].envelope_target < ksr->voice[v].envelope_volume)
        ksr->voice[v].envelope_increment = -ksr->voice[v].envelope_increment;

    if(stage >= 3 && ksr->free_voice_count < KSR_RELEASE_FAST_FREE)
        ksr->voice[v].envelope_increment *= KSR_RELEASE_FAST_MULT;
    // if(stage >= 3 && ksr->free_voice_count < (ksr->voices >> 1))
    //     ksr->voice[v].envelope_increment *= KSR_RELEASE_FAST_MULT;

    return 0;
}

void apply_envelope_to_amp(Kasaria *ksr, int v)
{
    f64  lamp = ksr->voice[v].left_amp, ramp;
    long la, ra;

    if(ksr->voice[v].panned == PANNED_MYSTERY || ksr->voice[v].sample_right)
    {
        ramp = ksr->voice[v].right_amp;
        if(ksr->voice[v].tremolo_phase_increment)
        {
            lamp *= ksr->voice[v].tremolo_volume;
            ramp *= ksr->voice[v].tremolo_volume;
        }
        if(ksr->voice[v].sample->modes & MODES_ENVELOPE)
        {
            lamp *= (f64)(ksr->voice[v].envelope_volume >> 23) / 127.0;
            if(ksr->voice[v].sample_right)
                ramp *= (f64)(ksr->voice[v].envelope_volume >> 23) / 127.0;
            else
                ramp *= vol_table[ksr->voice[v].envelope_volume >> 23];
        }

        // la = FSCALE(lamp, AMP_BITS);
        la = (long)(FSCALE(lamp, AMP_BITS) + 0.5);

        if(la > MAX_MIX_GAIN)
            la = MAX_MIX_GAIN;

        // ra = FSCALE(ramp, AMP_BITS);
        //  if(ra > MAX_AMP_VALUE)
        //      ra = MAX_AMP_VALUE;
        ra = (long)(FSCALE(ramp, AMP_BITS) + 0.5);
        if(ra > MAX_MIX_GAIN)
            ra = MAX_MIX_GAIN;


        ksr->voice[v].left_mix  = FINAL_VOLUME(la);
        ksr->voice[v].right_mix = FINAL_VOLUME(ra);
    }
    else
    {
        if(ksr->voice[v].tremolo_phase_increment)
            lamp *= ksr->voice[v].tremolo_volume;
        if(ksr->voice[v].sample->modes & MODES_ENVELOPE)
            lamp *= vol_table[ksr->voice[v].envelope_volume >> 23];
        // lamp *= (f64)(ksr->voice[v].envelope_volume >> 23) / 127.0;

        // la = FSCALE(lamp, AMP_BITS);
        la = (long)(FSCALE(lamp, AMP_BITS) + 0.5);

        // if(la > MAX_AMP_VALUE)
        //     la = MAX_AMP_VALUE;
        if(la > MAX_MIX_GAIN)
            la = MAX_MIX_GAIN;

        ksr->voice[v].left_mix = FINAL_VOLUME(la);
    }
}

static int update_envelope(Kasaria *ksr, int v)
{
    ksr->voice[v].envelope_volume += ksr->voice[v].envelope_increment;
    // Why is there no ^^ operator??
    if(((ksr->voice[v].envelope_increment < 0) && (ksr->voice[v].envelope_volume <= ksr->voice[v].envelope_target)) || ((ksr->voice[v].envelope_increment > 0) && (ksr->voice[v].envelope_volume >= ksr->voice[v].envelope_target)))
    {
        ksr->voice[v].envelope_volume = ksr->voice[v].envelope_target;
        if(recompute_envelope(ksr, v))
            return 1;
    }
    return 0;
}

static void update_tremolo(Kasaria *ksr, int v)
{
    long depth = ksr->voice[v].sample->tremolo_depth << 7;

    if(ksr->voice[v].tremolo_sweep)
    {
        // Update sweep position

        ksr->voice[v].tremolo_sweep_position += ksr->voice[v].tremolo_sweep;
        if(ksr->voice[v].tremolo_sweep_position >= (1 << SWEEP_SHIFT))
            ksr->voice[v].tremolo_sweep = 0; // Swept to max amplitude
        else
        {
            // Need to adjust depth
            depth  *= ksr->voice[v].tremolo_sweep_position;
            depth >>= SWEEP_SHIFT;
        }
    }

    ksr->voice[v].tremolo_phase  += ksr->voice[v].tremolo_phase_increment;

    // if(tm->voice[v].tremolo_phase >= (SINE_CYCLE_LENGTH<<RATE_SHIFT))
    //     tm->voice[v].tremolo_phase -= SINE_CYCLE_LENGTH<<RATE_SHIFT;

    ksr->voice[v].tremolo_volume  = 1.0 - FSCALENEG((sine(ksr->voice[v].tremolo_phase >> RATE_SHIFT) + 1.0) * depth * TREMOLO_AMPLITUDE_TUNING, 17);

    // I'm not sure about the +1.0 there -- it makes tremoloed voices' volumes on average the lower the higher the tremolo amplitude.
}

// Returns 1 if the note died
static int update_signal(Kasaria *ksr, int v)
{
    if(ksr->voice[v].envelope_increment && update_envelope(ksr, v))
        return 1;

    if(ksr->voice[v].tremolo_phase_increment)
        update_tremolo(ksr, v);

    apply_envelope_to_amp(ksr, v);
    return 0;
}

#ifdef LOOKUP_HACK
    #define MIXATION(a) *lp++ += ksr->mixup[(a << 8) | (u_char)s];
    #define MIXIONL(a)  *lp++ += ksr->mixup[(a << 8) | (u_char)s];
#else
    /* Every gain that is mixed in is a final_volume_t in [0, 255]
     * (left_mix / right_mix and the reverb / chorus send gains) and s is a
     * 16 bit sample, so the product always fits into 32 bits.
     *
     * Doing the multiply in 32 bit arithmetic matters a lot: with a 64 bit
     * product the vectoriser has to widen every single lane and convert it
     * on its own (one vcvtsi2ss plus one vinsertps per sample), while the
     * 32 bit version converts eight samples at a time with a single
     * vcvtdq2ps.  The result stays bit identical, only the instruction
     * count changes. */
    #define MIXATION(a) *lp++ += (f32)((int)(a) * (int)s);
    /* The reverb / chorus send buffers are 64 bit, so keep the product in
     * 64 bit here as well - the vectoriser handles the widening itself and
     * a 32 bit product would force it to fall back to a scalar loop. */
    #define MIXIONL(a)  *lp++ += (long)(a) * (long)s;
#endif

static void mix_mystery_signal(Kasaria *ksr, sample_t *sp, f32 *lp, int v, int count)
{
    Voice         *vp = ksr->voice + v;
    final_volume_t left, right;
    int            cc   = vp->control_counter;
    int            n    = count;
    sample_t      *sp_r = NULL;

    if(vp->sample_right)
    {
        sp_r = ksr->resample_buffer_right;
    }
    else
        sp_r = NULL;

    for(;;)
    {
        if(!cc)
        {
            cc = ksr->control_ratio;
            if(update_signal(ksr, v))
                return;
        }
        left  = vp->left_mix;
        right = vp->right_mix;

        if(cc >= n)
        {
            vp->control_counter = cc - n;
#if KSR_MIX_SIMD
            if(sp_r)
            {
                while(n >= MIX_BLOCK)
                {
                    mix_stereo_block_lr(lp, sp, sp_r, left, right);
                    sp   += MIX_BLOCK;
                    sp_r += MIX_BLOCK;
                    lp   += 2 * MIX_BLOCK;
                    n    -= MIX_BLOCK;
                }
            }
            else
            {
                while(n >= MIX_BLOCK)
                {
                    mix_stereo_block(lp, sp, left, right);
                    sp += MIX_BLOCK;
                    lp += 2 * MIX_BLOCK;
                    n  -= MIX_BLOCK;
                }
            }
#endif
            while(n--)
            {
                if(sp_r)
                {
                    sample_t sl  = *sp++;
                    sample_t sr  = *sp_r++;
                    *lp++       += (f32)((int)left * (int)sl);
                    *lp++       += (f32)((int)right * (int)sr);
                }
                else
                {
                    sample_t s = *sp++;
                    MIXATION(left);
                    MIXATION(right);
                }
            }
            return;
        }
        else
        {
#if KSR_MIX_SIMD
            if(sp_r)
            {
                while(cc >= MIX_BLOCK)
                {
                    mix_stereo_block_lr(lp, sp, sp_r, left, right);
                    sp   += MIX_BLOCK;
                    sp_r += MIX_BLOCK;
                    lp   += 2 * MIX_BLOCK;
                    cc   -= MIX_BLOCK;
                    n    -= MIX_BLOCK;
                }
            }
            else
            {
                while(cc >= MIX_BLOCK)
                {
                    mix_stereo_block(lp, sp, left, right);
                    sp += MIX_BLOCK;
                    lp += 2 * MIX_BLOCK;
                    cc -= MIX_BLOCK;
                    n  -= MIX_BLOCK;
                }
            }
#endif
            while(cc--)
            {
                if(sp_r)
                {
                    sample_t sl  = *sp++;
                    sample_t sr  = *sp_r++;
                    *lp++       += (f32)((int)left * (int)sl);
                    *lp++       += (f32)((int)right * (int)sr);
                }
                else
                {
                    sample_t s = *sp++;
                    MIXATION(left);
                    MIXATION(right);
                }
                n--;
            }

            cc = 0;
            if(sp_r && n == 0)
                n = count - (vp->control_counter >= 0 ? 0 : 0); // not used
        }
    }
}

static void mix_center_signal(Kasaria *ksr, sample_t *sp, f32 *lp, int v, int count)
{
    Voice         *vp = ksr->voice + v;
    final_volume_t left;
    int            cc = vp->control_counter;
    int            n  = count;

    for(;;)
    {
        if(!cc)
        {
            cc = ksr->control_ratio;
            if(update_signal(ksr, v))
                return;
        }
        left = vp->left_mix;

        if(cc >= n)
        {
            vp->control_counter = cc - n;
#if KSR_MIX_SIMD
            while(n >= MIX_BLOCK)
            {
                mix_stereo_block(lp, sp, left, left);
                sp += MIX_BLOCK;
                lp += 2 * MIX_BLOCK;
                n  -= MIX_BLOCK;
            }
#endif
            while(n--)
            {
                sample_t s = *sp++;
                MIXATION(left);
                MIXATION(left);
            }
            return;
        }
        else
        {
#if KSR_MIX_SIMD
            while(cc >= MIX_BLOCK)
            {
                mix_stereo_block(lp, sp, left, left);
                sp += MIX_BLOCK;
                lp += 2 * MIX_BLOCK;
                cc -= MIX_BLOCK;
                n  -= MIX_BLOCK;
            }
#endif
            while(cc--)
            {
                sample_t s = *sp++;
                MIXATION(left);
                MIXATION(left);
                n--;
            }
            cc = 0;
        }
    }
}

static void mix_single_signal(Kasaria *ksr, sample_t *sp, f32 *lp, int v, int count)
{
    Voice         *vp = ksr->voice + v;
    final_volume_t left;
    int            cc = vp->control_counter;
    int            n  = count;

    for(;;)
    {
        if(!cc)
        {
            cc = ksr->control_ratio;
            if(update_signal(ksr, v))
                return;
        }
        left = vp->left_mix;

        if(cc >= n)
        {
            vp->control_counter = cc - n;
#if KSR_MIX_SIMD
            while(n >= MIX_BLOCK && (ksr->common_buffer + AUDIO_BUFFER_SIZE * 2 - lp) >= 2 * MIX_BLOCK)
            {
                mix_single_block(lp, sp, left);
                sp += MIX_BLOCK;
                lp += 2 * MIX_BLOCK;
                n  -= MIX_BLOCK;
            }
#endif
            while(n--)
            {
                sample_t s = *sp++;
                MIXATION(left);
                lp++;
            }
            return;
        }
        else
        {
#if KSR_MIX_SIMD
            while(cc >= MIX_BLOCK && (ksr->common_buffer + AUDIO_BUFFER_SIZE * 2 - lp) >= 2 * MIX_BLOCK)
            {
                mix_single_block(lp, sp, left);
                sp += MIX_BLOCK;
                lp += 2 * MIX_BLOCK;
                cc -= MIX_BLOCK;
                n  -= MIX_BLOCK;
            }
#endif
            while(cc--)
            {
                sample_t s = *sp++;
                MIXATION(left);
                lp++;
                n--;
            }
            cc = 0;
        }
    }
}

static void mix_mono_signal(Kasaria *ksr, sample_t *sp, f32 *lp, int v, int count)
{
    Voice         *vp = ksr->voice + v;
    final_volume_t left;
    int            cc = vp->control_counter;
    int            n  = count;

    for(;;)
    {
        if(!cc)
        {
            cc = ksr->control_ratio;
            if(update_signal(ksr, v))
                return;
        }
        left = vp->left_mix;

        if(cc >= n)
        {
            vp->control_counter = cc - n;
#if KSR_MIX_SIMD
            while(n >= MIX_BLOCK)
            {
                mix_mono_block(lp, sp, left);
                sp += MIX_BLOCK;
                lp += MIX_BLOCK;
                n  -= MIX_BLOCK;
            }
#endif
            while(n--)
            {
                sample_t s = *sp++;
                MIXATION(left);
            }
            return;
        }
        else
        {
#if KSR_MIX_SIMD
            while(cc >= MIX_BLOCK)
            {
                mix_mono_block(lp, sp, left);
                sp += MIX_BLOCK;
                lp += MIX_BLOCK;
                cc -= MIX_BLOCK;
                n  -= MIX_BLOCK;
            }
#endif
            while(cc--)
            {
                sample_t s = *sp++;
                MIXATION(left);
                n--;
            }
            cc = 0;
        }
    }
}

static void mix_mystery(Kasaria *ksr, sample_t *sp, f32 *lp, int v, int count)
{
    Voice         *vp    = ksr->voice + v;
    final_volume_t left  = vp->left_mix;
    final_volume_t right = vp->right_mix;
    sample_t      *sp_r  = NULL;

    if(vp->sample_right)
        sp_r = ksr->resample_buffer_right;

#if KSR_MIX_SIMD
    if(sp_r)
    {
        while(count >= MIX_BLOCK)
        {
            mix_stereo_block_lr(lp, sp, sp_r, left, right);
            sp    += MIX_BLOCK;
            sp_r  += MIX_BLOCK;
            lp    += 2 * MIX_BLOCK;
            count -= MIX_BLOCK;
        }
    }
    else
    {
        while(count >= MIX_BLOCK)
        {
            mix_stereo_block(lp, sp, left, right);
            sp    += MIX_BLOCK;
            lp    += 2 * MIX_BLOCK;
            count -= MIX_BLOCK;
        }
    }
#endif
    while(count--)
    {
        if(sp_r)
        {
            sample_t sl  = *sp++;
            sample_t sr  = *sp_r++;
            *lp++       += (f32)((int)left * (int)sl);
            *lp++       += (f32)((int)right * (int)sr);
        }
        else
        {
            sample_t s = *sp++;
            MIXATION(left);
            MIXATION(right);
        }
    }
}

static void mix_center(Kasaria *ksr, sample_t *sp, f32 *lp, int v, int count)
{
    final_volume_t left = ksr->voice[v].left_mix;

#if KSR_MIX_SIMD
    while(count >= MIX_BLOCK)
    {
        mix_stereo_block(lp, sp, left, left);
        sp    += MIX_BLOCK;
        lp    += 2 * MIX_BLOCK;
        count -= MIX_BLOCK;
    }
#endif
    while(count--)
    {
        sample_t s = *sp++;
        MIXATION(left);
        MIXATION(left);
    }
}

static void mix_single(Kasaria *ksr, sample_t *sp, f32 *lp, int v, int count)
{
    final_volume_t left = ksr->voice[v].left_mix;

#if KSR_MIX_SIMD
    while(count >= MIX_BLOCK && (ksr->common_buffer + AUDIO_BUFFER_SIZE * 2 - lp) >= 2 * MIX_BLOCK)
    {
        mix_single_block(lp, sp, left);
        sp    += MIX_BLOCK;
        lp    += 2 * MIX_BLOCK;
        count -= MIX_BLOCK;
    }
#endif
    while(count--)
    {
        sample_t s = *sp++;
        MIXATION(left);
        lp++;
    }
}

static void mix_mono(Kasaria *ksr, sample_t *sp, f32 *lp, int v, int count)
{
    final_volume_t left = ksr->voice[v].left_mix;

#if KSR_MIX_SIMD
    while(count >= MIX_BLOCK)
    {
        mix_mono_block(lp, sp, left);
        sp    += MIX_BLOCK;
        lp    += MIX_BLOCK;
        count -= MIX_BLOCK;
    }
#endif
    while(count--)
    {
        sample_t s = *sp++;
        MIXATION(left);
    }
}

// Ramp a note out in c samples
static void ramp_out(Kasaria *ksr, sample_t *sp, f32 *lp, int v, long c)
{

    // should be final_volume_t, but uint8 gives trouble.
    long      left;
    long      right;
    long      li;
    long      ri;

    sample_t  s    = 0; // silly warning about uninitialized s
    Voice    *vp   = ksr->voice + v;
    sample_t *sp_r = NULL;

    left           = vp->left_mix;
    li             = -(left / c);

    if(!li)
        li = -1;

    if(!(ksr->play_mode.encoding & PE_MONO))
    {
        if(vp->panned == PANNED_MYSTERY || vp->sample_right)
        {
            if(vp->sample_right)
                sp_r = ksr->resample_buffer_right;

            right = vp->right_mix;
            ri    = -(right / c);

            while(c--)
            {
                left += li;
                if(left < 0)
                    left = 0;

                right += ri;
                if(right < 0)
                    right = 0;

                if(sp_r)
                {
                    sample_t sl  = *sp++;
                    sample_t sr  = *sp_r++;
                    *lp++       += (f32)((int)left * (int)sl);
                    *lp++       += (f32)((int)right * (int)sr);
                }
                else
                {
                    sample_t s = *sp++;
                    MIXATION(left);
                    MIXATION(right);
                }
            }
        }
        else if(ksr->voice[v].panned == PANNED_CENTER)
        {
            while(c--)
            {
                left += li;

                if(left < 0)
                    return;

                s = *sp++;

                MIXATION(left);
                MIXATION(left);
            }
        }
        else if(ksr->voice[v].panned == PANNED_LEFT)
        {
            while(c--)
            {
                left += li;

                if(left < 0)
                    return;
                s = *sp++;

                MIXATION(left);
                lp++;
            }
        }
        else if(ksr->voice[v].panned == PANNED_RIGHT)
        {
            while(c--)
            {
                left += li;

                if(left < 0)
                    return;

                s = *sp++;
                lp++;

                MIXATION(left);
            }
        }
    }
    else
    {
        // Mono output.
        while(c--)
        {
            left += li;

            if(left < 0)
                return;

            s = *sp++;

            MIXATION(left);
        }
    }
}

static void mix_reverb_send(Kasaria *ksr, sample_t *sp, long *lp, int v, int count)
{
    Voice         *vp             = ksr->voice + v;
    long           channel_reverb = ksr->channel[vp->channel].reverb;
    final_volume_t gain;
    sample_t       s;

    if(channel_reverb <= 0 || count <= 0)
        return;

    if(vp->panned == PANNED_MYSTERY)
        gain = (vp->left_mix + vp->right_mix) / 2;
    else
        gain = vp->left_mix;

    gain = (gain * channel_reverb) / 127;

    if(!gain)
        return;

    while(count--)
    {
        s = *sp++;
        MIXIONL(gain);
    }
}

static void mix_chorus_send(Kasaria *ksr, sample_t *sp, long *lp, int v, int count)
{
    Voice         *vp             = ksr->voice + v;
    long           channel_chorus = ksr->channel[vp->channel].chorus;
    long voice_chorus   = vp->chorus_send;
    long send = channel_chorus > 0 ? channel_chorus : voice_chorus;
    final_volume_t gain;
    sample_t       s;

    if(channel_chorus <= 0 || count <= 0)
        return;


    if(vp->panned == PANNED_MYSTERY)
        gain = (vp->left_mix + vp->right_mix) / 2;
    else
        gain = vp->left_mix;

    gain = (gain * channel_chorus) / 127;
    //gain = (gain * send) / 127;

    if(!gain)
        return;

    while(count--)
    {
        s = *sp++;
        MIXIONL(gain);
    }
}

/*
static inline void voice_filter_setup(Voice *vp, long sample_rate)
{
    double fc = (double)vp->sample->cutoff_freq;
    double q_db = (double)vp->sample->resonance / 10.0; // centibels -> dB
    double q;
    double w0, alpha, cosw, a0;

    vp->lp_active = 0;
    if(fc <= 0.0 || fc >= (double)sample_rate * 0.49)
        return;
    if(fc < 20.0)
        fc = 20.0;

    // SF2 initialFilterQ is resonance in cB; 0 cB = no resonance (flat).
    q = 0.7071067811865476 * pow(10.0, q_db / 20.0);
    if(q < 0.1)
        q = 0.1;
    if(q > 30.0)
        q = 30.0;

    w0 = 2.0 * PI * fc / (double)sample_rate;
    cosw = cos(w0);
    alpha = sin(w0) / (2.0 * q);
    a0 = 1.0 + alpha;

    vp->lp_b0 = (f32)((1.0 - cosw) * 0.5 / a0);
    vp->lp_b1 = (f32)((1.0 - cosw) / a0);
    vp->lp_b2 = (f32)((1.0 - cosw) * 0.5 / a0);
    vp->lp_a1 = (f32)((-2.0 * cosw) / a0);
    vp->lp_a2 = (f32)((1.0 - alpha) / a0);
    vp->lp_active = 1;
}
*/

static inline void voice_filter_setup(Voice *vp, long sample_rate)
{
    double fc = (double)vp->sample->cutoff_freq;
    double q_db = (double)vp->sample->resonance / 10.0; /* centibels -> dB */
    double q;
    double w0, alpha, cosw, a0;

    vp->lp_active = 0;
    /* SF2 "open" cutoff is 13500 cents (~19912 Hz); loader sentinel is 20005.
     * Treat open/default/nyquist as no-filter to avoid per-sample work. */
    if (fc <= 0.0 || fc >= 19000.0 || fc >= (double)sample_rate * 0.45)
        return;
    if (fc < 20.0)
        fc = 20.0;

    /* SF2 initialFilterQ is resonance in cB; 0 cB = no resonance (flat). */
    q = 0.7071067811865476 * pow(10.0, q_db / 20.0);
    if (q < 0.1) q = 0.1;
    if (q > 30.0) q = 30.0;

    w0 = 2.0 * PI * fc / (double)sample_rate;   /* use PI/M_PI consistently with your tree */
    cosw = cos(w0);
    alpha = sin(w0) / (2.0 * q);
    a0 = 1.0 + alpha;

    vp->lp_b0 = (f32)((1.0 - cosw) * 0.5 / a0);
    vp->lp_b1 = (f32)((1.0 - cosw) / a0);
    vp->lp_b2 = (f32)((1.0 - cosw) * 0.5 / a0);
    vp->lp_a1 = (f32)((-2.0 * cosw) / a0);
    vp->lp_a2 = (f32)((1.0 - alpha) / a0);
    vp->lp_active = 1;
}

static inline float voice_filter_apply_lr(Voice *vp, float x, int right)
{
    float y;
    if(right)
    {
        y = vp->lp_b0 * x + vp->lp_b1 * vp->lp_r_x1 + vp->lp_b2 * vp->lp_r_x2 - vp->lp_a1 * vp->lp_r_y1 - vp->lp_a2 * vp->lp_r_y2;
        vp->lp_r_x2 = vp->lp_r_x1; vp->lp_r_x1 = x;
        vp->lp_r_y2 = vp->lp_r_y1; vp->lp_r_y1 = y;
    }
    else
    {
        y = vp->lp_b0 * x + vp->lp_b1 * vp->lp_l_x1 + vp->lp_b2 * vp->lp_l_x2 - vp->lp_a1 * vp->lp_l_y1 - vp->lp_a2 * vp->lp_l_y2;
        vp->lp_l_x2 = vp->lp_l_x1; vp->lp_l_x1 = x;
        vp->lp_l_y2 = vp->lp_l_y1; vp->lp_l_y1 = y;
    }
    return y;
}

/*
static void apply_voice_filter(Voice *vp, sample_t *sp, long count)
{
    long i;
    if(!vp->lp_active || !sp || count <= 0)
        return;
    for(i = 0; i < count; i++)
        sp[i] = (sample_t)voice_filter_apply_lr(vp, (float)sp[i], 0);
}

static void apply_voice_filter_stereo(Voice *vp, sample_t *sp_l, sample_t *sp_r, long count)
{
    long i;
    if(!vp->lp_active || count <= 0)
        return;
    if(sp_l)
        for(i = 0; i < count; i++)
            sp_l[i] = (sample_t)voice_filter_apply_lr(vp, (float)sp_l[i], 0);
    if(sp_r)
        for(i = 0; i < count; i++)
            sp_r[i] = (sample_t)voice_filter_apply_lr(vp, (float)sp_r[i], 1);
}

void voice_filter_init(Kasaria *ksr, int v)
{
    Voice *vp = &ksr->voice[v];
    vp->lp_l_x1 = vp->lp_l_x2 = vp->lp_l_y1 = vp->lp_l_y2 = 0.0f;
    vp->lp_r_x1 = vp->lp_r_x2 = vp->lp_r_y1 = vp->lp_r_y2 = 0.0f;
    vp->lp_b0 = vp->lp_b1 = vp->lp_b2 = vp->lp_a1 = vp->lp_a2 = 0.0f;
    vp->lp_active = 0;
    if(vp->sample)
        voice_filter_setup(vp, ksr->play_mode.rate > 0 ? ksr->play_mode.rate : 44100);
}
*/

static inline float ksr_fdenorm(float x)
{
    union { float f; unsigned int i; } u;
    u.f = x;
    if((u.i & 0x7F800000u) == 0)
        return 0.0f; /* flush denormals/zeros-to-zero */
    return x;
}

void voice_filter_init(Kasaria *ksr, int v)
{
    #if defined(__SSE__)
        _mm_setcsr(_mm_getcsr() | 0x8040); /* FTZ | DAZ: prevent denormal stalls */
    #endif
        Voice *vp = &ksr->voice[v];
        vp->lp_l_x1 = vp->lp_l_x2 = vp->lp_l_y1 = vp->lp_l_y2 = 0.0f;
        vp->lp_r_x1 = vp->lp_r_x2 = vp->lp_r_y1 = vp->lp_r_y2 = 0.0f;
        vp->lp_b0 = vp->lp_b1 = vp->lp_b2 = vp->lp_a1 = vp->lp_a2 = 0.0f;
        vp->lp_active = 0;
        if(vp->sample)
            voice_filter_setup(vp, ksr->play_mode.rate > 0 ? ksr->play_mode.rate : 44100);
}

static void apply_voice_filter(Voice *vp, sample_t *sp, long count)
{
    long i;
    float b0,b1,b2,a1,a2,x1,x2,y1,y2;
    if(!vp->lp_active || !sp || count <= 0)
        return;
    b0=vp->lp_b0; b1=vp->lp_b1; b2=vp->lp_b2; a1=vp->lp_a1; a2=vp->lp_a2;
    x1=vp->lp_l_x1; x2=vp->lp_l_x2; y1=vp->lp_l_y1; y2=vp->lp_l_y2;
    for(i = 0; i < count; i++)
    {
        float x = (float)sp[i];
        float y = b0*x + b1*x1 + b2*x2 - a1*y1 - a2*y2;
        y = ksr_fdenorm(y);
        x2=x1; x1=x; y2=y1; y1=y;
        sp[i] = (sample_t)y;
    }
    vp->lp_l_x1=x1; vp->lp_l_x2=x2; vp->lp_l_y1=y1; vp->lp_l_y2=y2;
}

static void apply_voice_filter_copy(Voice *vp, sample_t *dst, const sample_t *src, long count)
{
    long i;
    float b0,b1,b2,a1,a2,x1,x2,y1,y2;
    if(!vp->lp_active || !src || !dst || count <= 0)
        return;
    b0=vp->lp_b0; b1=vp->lp_b1; b2=vp->lp_b2; a1=vp->lp_a1; a2=vp->lp_a2;
    x1=vp->lp_l_x1; x2=vp->lp_l_x2; y1=vp->lp_l_y1; y2=vp->lp_l_y2;
    for(i = 0; i < count; i++)
    {
        float x = (float)src[i];
        float y = b0*x + b1*x1 + b2*x2 - a1*y1 - a2*y2;
        y = ksr_fdenorm(y);
        x2=x1; x1=x; y2=y1; y1=y;
        dst[i] = (sample_t)y;
    }
    vp->lp_l_x1=x1; vp->lp_l_x2=x2; vp->lp_l_y1=y1; vp->lp_l_y2=y2;
}

static void apply_voice_filter_stereo(Voice *vp, sample_t *sp_l, sample_t *sp_r, long count)
{
    long i;
    float b0,b1,b2,a1,a2,x1,x2,y1,y2;
    if(!vp->lp_active || count <= 0)
        return;
    b0=vp->lp_b0; b1=vp->lp_b1; b2=vp->lp_b2; a1=vp->lp_a1; a2=vp->lp_a2;
    if(sp_l)
    {
        x1=vp->lp_l_x1; x2=vp->lp_l_x2; y1=vp->lp_l_y1; y2=vp->lp_l_y2;
        for(i = 0; i < count; i++)
        {
            float x = (float)sp_l[i];
            float y = b0*x + b1*x1 + b2*x2 - a1*y1 - a2*y2;
            y = ksr_fdenorm(y);
            x2=x1; x1=x; y2=y1; y1=y;
            sp_l[i] = (sample_t)y;
        }
        vp->lp_l_x1=x1; vp->lp_l_x2=x2; vp->lp_l_y1=y1; vp->lp_l_y2=y2;
    }
    if(sp_r)
    {
        x1=vp->lp_r_x1; x2=vp->lp_r_x2; y1=vp->lp_r_y1; y2=vp->lp_r_y2;
        for(i = 0; i < count; i++)
        {
            float x = (float)sp_r[i];
            float y = b0*x + b1*x1 + b2*x2 - a1*y1 - a2*y2;
            y = ksr_fdenorm(y);
            x2=x1; x1=x; y2=y1; y1=y;
            sp_r[i] = (sample_t)y;
        }
        vp->lp_r_x1=x1; vp->lp_r_x2=x2; vp->lp_r_y1=y1; vp->lp_r_y2=y2;
    }
}

/**************** interface function ******************/

void mix_voice(Kasaria *ksr, f32 *buf, int v, long c)
{
    Voice    *vp = ksr->voice + v;
    sample_t *sp;

    if(vp->status == VOICE_DIE)
    {
        if(c >= MAX_DIE_TIME)
            c = MAX_DIE_TIME;

        sp = resample_voice_stereo(ksr, v, &c);

        if(c > 0)
        {
            if(vp->lp_active)
            {
                /*
                if(sp != ksr->resample_buffer && sp != ksr->resample_buffer_right)
                {
                    long n = c < AUDIO_BUFFER_SIZE ? c : AUDIO_BUFFER_SIZE;
                    memcpy(ksr->resample_buffer, sp, (size_t)n * sizeof(sample_t));
                    sp = ksr->resample_buffer;
                }
                apply_voice_filter_stereo(vp, sp, vp->sample_right ? ksr->resample_buffer_right : NULL, c);
                */

                if(vp->sample_right)
                            {
                                if(sp != ksr->resample_buffer && sp != ksr->resample_buffer_right)
                                    memcpy(ksr->resample_buffer, sp, (size_t)(c < AUDIO_BUFFER_SIZE ? c : AUDIO_BUFFER_SIZE) * sizeof(sample_t));
                                apply_voice_filter_stereo(vp, ksr->resample_buffer, ksr->resample_buffer_right, c);
                                sp = ksr->resample_buffer;
                            }
                            else
                            {
                                if(sp != ksr->resample_buffer)
                                {
                                    apply_voice_filter_copy(vp, ksr->resample_buffer, sp, c);
                                    sp = ksr->resample_buffer;
                                }
                                else
                                {
                                    apply_voice_filter(vp, sp, c);
                                }
                            }
                
            }
            
            ramp_out(ksr, sp, buf, v, c);
        }
        vp->status = VOICE_FREE;
        free_voice_push(ksr, v);
    }
    else
    {
        if(vp->sample_right)
        {
            long cst = c;
            sp       = resample_voice_stereo(ksr, v, &cst);
            c        = cst;

            if(vp->lp_active)
                apply_voice_filter_stereo(vp, sp, ksr->resample_buffer_right, c);
        }
        else
        {
            sp = resample_voice(ksr, v, &c);
            if(vp->lp_active)
                        {
                            if(sp != ksr->resample_buffer)
                            {
                                apply_voice_filter_copy(vp, ksr->resample_buffer, sp, c);
                                sp = ksr->resample_buffer;
                            }
                            else
                            {
                                apply_voice_filter(vp, sp, c);
                            }
                        }
        }

        if(ksr->play_mode.encoding & PE_MONO)
        {
            if(vp->envelope_increment || vp->tremolo_phase_increment)
                mix_mono_signal(ksr, sp, buf, v, c);
            else
                mix_mono(ksr, sp, buf, v, c);
        }
        else
        {
            if(vp->panned == PANNED_MYSTERY || vp->sample_right)
            {
                if(vp->envelope_increment || vp->tremolo_phase_increment)
                    mix_mystery_signal(ksr, sp, buf, v, c);
                else
                    mix_mystery(ksr, sp, buf, v, c);
            }
            else if(vp->panned == PANNED_CENTER)
            {
                if(vp->envelope_increment || vp->tremolo_phase_increment)
                    mix_center_signal(ksr, sp, buf, v, c);
                else
                    mix_center(ksr, sp, buf, v, c);
            }
            else
            {
                if(vp->panned == PANNED_RIGHT)
                    buf++;

                if(vp->envelope_increment || vp->tremolo_phase_increment)
                    mix_single_signal(ksr, sp, buf, v, c);
                else
                    mix_single(ksr, sp, buf, v, c);
            }
        }

        if(ksr->reverb_enabled)
            mix_reverb_send(ksr, sp, ksr->reverb_send_buffer, v, c);

        if(ksr->chorus_enabled)
            mix_chorus_send(ksr, sp, ksr->chorus_send_buffer, v, c);
    }
}