/*

Kasaria -- A powerful and High efficiency MIDI Synth based on TiMidity
Copyright (C) 1995 Tuukka Toivonen <toivonen@clinet.fi>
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

Previously named: instrum.c

It provided code to load and unload GUS-compatible instrument patches.
With the current changes the old GUS Patch code is replaced by the SF2 soundfont code.

*/







#include <math.h>
#include <stdio.h>

#ifndef _WIN32_WCE
    #include <string.h>
#endif

#if defined(__FreeBSD__) || defined(__WIN32__)
    #include <stdlib.h>
#else
    #include <malloc.h>
#endif

#include "ext_deps/log_c/log.h"

#include "ksr_internal.h"
#include "soundfont/sf2/ksr_sf2.h"



static ToneBank standard_tonebank, standard_drumset;
ToneBank       *tonebank[128 + MAP_BANK_COUNT] = { &standard_tonebank };
ToneBank       *drumset[128 + MAP_BANK_COUNT]  = { &standard_drumset };






#ifdef LOOKUP_HACK
// ! Squash the 16-bit data into 8 bits.
void squash_sample_16to8(Sample *sp)
{
    u8 *gulp, *ulp;

    int l = sp->data_length >> FRACTION_BITS;

    gulp = ulp = (u8 *)safe_malloc(l + 1);

    switch(sp->data_type)
    {
    case SAMPLE_TYPE_INT16:
    {
        i16 *swp;
        swp = (i16 *)sp->data;
        while(l--)
            *ulp++ = (*swp++ >> 8) & 0xff;
    }
    break;
    case SAMPLE_TYPE_INT32:
    {
        i32 *swp;
        swp = (i32 *)sp->data;
        while(l--)
            *ulp++ = (*swp++ >> 24) & 0xff;
    }
    break;
    case SAMPLE_TYPE_FLOAT:
    {
        f32 *swp = (f32 *)sp->data;
        while(l--)
            *ulp++ = *swp++ * 127.0;
    }
    break;
    case SAMPLE_TYPE_DOUBLE:
    {
        f64 *swp = (f64 *)sp->data;
        while(l--)
            *ulp++ = *swp++ * 127.0;
    }
    break;
    default:
        log_warn("invalid squash data_type %d", sp->data_type);
        break;
    }
    safe_free(sp->data);
    sp->data = (sample_t *)gulp;
}
#endif


static void init_tone_bank_element(ToneBankElement *tone)
{
    tone->note           = -1;
    tone->strip_loop     = -1;
    tone->strip_envelope = -1;
    tone->strip_tail     = -1;
    tone->amp            = -1;
    tone->amp_normalize  = 0;
    tone->lokey          = -1;
    tone->hikey          = -1;
    tone->lovel          = -1;
    tone->hivel          = -1;
    tone->rnddelay       = 0;
    tone->loop_timeout   = 0;
    tone->legato         = 0;
    tone->damper_mode    = 0;
    tone->key_to_fc      = 0;
    tone->vel_to_fc      = 0;
    tone->reverb_send    = DEFALT_REVERB_SEND; // def -1
    tone->chorus_send    = DEFALT_CHORUS_SEND; // def -1
    tone->delay_send     = DEFALT_DELAY_SEND;  // def -1
    tone->lpf_type       = -1;
    tone->rx_note_off    = 1;
    tone->keep_voice     = 0;
    tone->tva_level      = -1;
    tone->play_note      = -1;
    tone->element_num    = 0;
    tone->def_pan        = -1;
    tone->sample_pan     = -1;
    tone->sample_width   = -1;
    tone->vfxe_num       = 0;
    tone->seq_length     = 0;
    tone->seq_position   = 0;
    // tone->lorand = -1;
    // tone->hirand = -1;
}

int alloc_tone_bank_element(ToneBankElement *tone)
{
    tone = (ToneBankElement *)safe_malloc(sizeof(ToneBankElement));

    if(tone == NULL)
    {
        log_error("alloc_tone_bank_element: ToneBankElement malloc error.");
        return 1; // error
    }

    memset(tone, 0, sizeof(ToneBankElement));
    init_tone_bank_element(tone);
    return 0;
}

void alloc_instrument_bank(int dr, int bk)
{
    ToneBank *b;

    if(dr)
    {
        if((b = drumset[bk]) == NULL)
        {
            b = drumset[bk] = (ToneBank *)safe_malloc(sizeof(ToneBank));

            if(drumset[bk] == NULL)
            {
                log_error("alloc_instrument_bank: ToneBank malloc error. drumset");
                return;
            }

            memset(b, 0, sizeof(ToneBank));

            if(alloc_tone_bank_element(&b->tone[0]))
            {
                log_error("alloc_instrument_bank: ToneBankElement malloc error. drumset");
                return;
            }
        }
    }
    else
    {
        if((b = tonebank[bk]) == NULL)
        {
            b = tonebank[bk] = (ToneBank *)safe_malloc(sizeof(ToneBank));

            if(tonebank[bk] == NULL)
            {
                log_error("alloc_instrument_bank: ToneBank malloc error. tonebank");
                return;
            }

            memset(b, 0, sizeof(ToneBank));

            if(alloc_tone_bank_element(&b->tone[0]))
            {
                log_error("alloc_instrument_bank: ToneBankElement malloc error. tonebank");
                return;
            }
        }
    }
}

static int fill_bank(Kasaria *ksr, int dr, int b)
{
    int       i, errors = 0;
    ToneBank *bank = ((dr) ? ksr->drumset[b] : ksr->tonebank[b]);

    if(!bank)
        return 0;

    if(dr && ksr->sf_loaded)
    {
        Instrument *drum_instr = NULL;
        for(i = 0; i < 128; i++)
        {
            if(bank->tone[i].instrument == MAGIC_LOAD_INSTRUMENT)
            {
                // if(!drum_instr)
                //     drum_instr = load_soundfont_instrument(ksr, &ksr->sf_info, ksr->sf_filename, b + 128, 0);

                bank->tone[i].instrument = drum_instr;
                if(!drum_instr)
                    errors++;
            }
        }
        return errors;
    }

    for(i = 0; i < 128; i++)
    {
        if(bank->tone[i].instrument == MAGIC_LOAD_INSTRUMENT)
        {
            bank->tone[i].instrument = 0;
            errors++;
        }
    }
    return errors;
}

void free_instruments(Instrument *ip)
{
    Sample *sp;
    int     i;
    if(!ip)
        return;

    for(i = 0; i < ip->samples; i++)
    {
        sp = &(ip->sample[i]);
        if(sp->data && sp->data_alloced)
            free(sp->data);
    }

    free(ip->sample);
    free(ip);
}

static void pre_resample_instrument(Kasaria *ksr, Instrument *ip)
{
    if(!ksr || !ip || !ksr->pre_resampling_allowed)
            return;
    
    for(int s = 0; s < ip->samples; s++)
    {
        Sample *sp = &ip->sample[s];
        bool duplicate = false;

        if(!sp->data || sp->data_length <= 0 || sp->sample_rate <= 0 || sp->root_freq <= 0)
            continue;

        for(int prev = 0; prev < s; prev++)
        {
            if(ip->sample[prev].data == sp->data)
            {
                duplicate = true;
                break;
            }
        }

        if(!duplicate)
            pre_resample(ksr, sp);
    }
}

static void pre_resample_sf2_instrument(Kasaria *ksr, Instrument *inst, bool is_drum)
{
    int i, prev;

    if (!ksr || !inst || !ksr->pre_resampling_allowed)
        return;

    for (i = 0; i < inst->samples; i++)
    {
        Sample *sp = &inst->sample[i];
        bool duplicate = false;

        if (!sp->data || sp->data_length <= 0 || sp->sample_rate <= 0 || sp->root_freq <= 0)
            continue;

        for (prev = 0; prev < i; prev++)
        {
            if (inst->sample[prev].data == sp->data)
            {
                duplicate = true;
                break;
            }
        }

        if (duplicate)
            continue;

        if (is_drum)
            pre_resample_drum(ksr, sp);
        else
            pre_resample_melodic(ksr, sp);
    }
}

int load_soundfont_presets(Kasaria *ksr, int active_presets, bool perc_bank)
{
    int         i, bank, program;
    Instrument *inst;
    int         loaded = 0;

    if(!ksr || !ksr->sf_loaded || !ksr->sf_info)
        return 0;

    KSR_SET_LOG_CONTEXT(ksr);

    log_debug("SF2 Preset count: %d", ksr->sf_info->npresets);
    log_debug("Preloading soundfont instruments");

    for(i = 0; i < ksr->sf_info->npresets; i++)
    {
        bank    = ksr->sf_info->preset[i].bank;
        program = ksr->sf_info->preset[i].preset;

        if(program < 0 || program > 127) // percussion logins keep 0..127 too
            continue;

        if(bank == 128) // SF2 percussion bank - independent of the preset budget
        {
            if(!perc_bank)
                continue;

            inst = sndfont_load_instrument(ksr, bank, program);
            //log_trace("note_to_use: %d | root_key: %d | root_freq: %d | sample_rate: %d | low_key: %d | high_key: %d", inst->sample->note_to_use, inst->sample->root_key, inst->sample->root_freq, inst->sample->sample_rate, inst->sample->low_key, inst->sample->high_key);
            if (inst->samples > 0)
            {
                Sample *s0 = &inst->sample[0];
                log_trace("drum bank=%d prog=%d note=%d root=%d rfreq=%d rate=%d keys=%d..%d len=%ld",
                          bank, program, (int)(unsigned char)s0->note_to_use,
                          (int)(unsigned char)s0->root_key, s0->root_freq,
                          s0->sample_rate, s0->low_key, s0->high_key, s0->data_length);
            }
            pre_resample_sf2_instrument(ksr, inst, true);

            if(!inst)
            {
                log_error("SF2: drum load failed bank=%d program=%d", bank, program);
                continue;
            }

            if(!ksr->drumset[0])
            {
                ksr->drumset[0] = (ToneBank *)safe_malloc(sizeof(ToneBank));
                memset(ksr->drumset[0], 0, sizeof(ToneBank));
            }

            for(int k = 0; k < inst->samples; k++)
            {
                Sample *sp = &inst->sample[k];

                for(int key = sp->low_key; key <= sp->high_key && key < 128; key++)
                    if(key >= 0)
                        ksr->drumset[0]->tone[key].instrument = inst;
            }
            continue;
        }

        if(bank < 0 || bank > 127)
            continue;

        if(loaded >= active_presets) // Load as many presets as the user requests
            continue;

        if(!ksr->tonebank[bank])
        {
            ksr->tonebank[bank] = (ToneBank *)safe_malloc(sizeof(ToneBank));
            memset(ksr->tonebank[bank], 0, sizeof(ToneBank));
        }

        // After Fix 1, slots this font provides were cleared, so this guard
        // only preserves instruments from earlier fonts. Keep it.
        if(ksr->tonebank[bank]->tone[program].instrument)
            continue;

        inst = sndfont_load_instrument(ksr, bank, program);
        if (inst->samples > 0)
        {
            Sample *s0 = &inst->sample[0];
            log_trace("drum bank=%d prog=%d note=%d root=%d rfreq=%d rate=%d keys=%d..%d len=%ld",
                      bank, program, (int)(unsigned char)s0->note_to_use,
                      (int)(unsigned char)s0->root_key, s0->root_freq,
                      s0->sample_rate, s0->low_key, s0->high_key, s0->data_length);
        }
        //pre_resample_instrument(ksr, inst);
        pre_resample_sf2_instrument(ksr, inst, false);

        if(inst)
        {
            ksr->tonebank[bank]->tone[program].instrument = inst;
            // ksr->tonebank[bank]->tone[program].chorus_send = (i8)(inst->chorus_snd * 127 / 1000);
            if(inst->chorus_snd >= 0)
                ksr->tonebank[bank]->tone[program].chorus_send = (i8)(inst->chorus_snd * 120 / 1000);
            else
                ksr->tonebank[bank]->tone[program].chorus_send = 0; // Negative values are also avoided
            

            if(inst->reverb_snd >= 0)
                ksr->tonebank[bank]->tone[program].reverb_send = (i8)(inst->reverb_snd * 64 / 1000);
            
            loaded++;
        }
        else
            log_error("SF2: failed to load instrument bank=%d program=%d", bank, program);
    }

    return 1;
}
