#ifndef SAMPLES_H
#define SAMPLES_H

#include <stdbool.h>
#include <stdint.h>

/*
 * Per-sample muting that works with low-level RSP emulation.
 *
 * Every audio frame the game hands the RSP a command list in which each
 * playing voice loads compressed sample data (LOADBUFF) and decodes it
 * (ADPCM). We read that list before the RSP runs it: a voice is identified by
 * its decoder state address and a sample by the address a note starts at, so
 * we know which sample every voice is playing. Silenced voices get zeros for
 * their sample data and a decoder reset. Samples are numbered in the order
 * their first note starts. See samples.c for details.
 */

/* forget all discovered samples and keyboard mutes; called per track */
void samples_reset(void);

/* hook for PI_DMA_WRITE after it copied len bytes from ROM offset rom to
 * RDRAM offset dram (cart address already minus 0x10000000) */
void samples_on_dma(uint32_t rom, uint32_t dram, uint32_t len);

/* hook for RSP DMA reads after len bytes were copied from RDRAM offset dram to
 * DMEM offset dmem_off; zeroes what silenced voices load in this frame */
void samples_on_rsp_read(uint32_t dram, uint8_t *dmem, uint32_t dmem_off, uint32_t len);

/* hook for every audio task, before the RSP runs it: works out which sample
 * each voice plays, and for silenced voices rewrites the command list so the
 * ADPCM decoder restarts from a zero state instead of replaying the sample's
 * loop state */
void samples_on_audio_task(void);

int  samples_count(void);
bool samples_is_muted(int idx);    /* muted by the user */
bool samples_is_soloed(int idx);
/* what the listener gets: false if muted, or if something is soloed and this
 * sample is not */
bool samples_is_audible(int idx);
/* true if a voice decoded the sample shortly before play_time t (pass a t behind
 * play_time to line the display up with what is coming out of the speakers) */
bool samples_was_active(int idx, double t);
/* what we know about a sample, for the details view */
#define SAMPLES_KEY_RDRAM 0x80000000u
typedef struct
{
    uint32_t key;          /* ROM offset of the sample start, or
                            * SAMPLES_KEY_RDRAM | RDRAM offset if resident */
    unsigned notes;        /* notes started on it so far */

    /* from the game's libultra sound bank, if found in RDRAM */
    bool     has_bank;
    uint32_t len;          /* bytes */
    uint8_t  type;         /* 0 ADPCM, 1 raw 16-bit */
    bool     loops;
    uint32_t loop_start, loop_end;   /* in sample frames */
    int32_t  loop_count;   /* -1 = forever */
    uint8_t  key_min, key_max, key_base;   /* MIDI notes */
    int8_t   detune;       /* cents */
} sample_info_t;

/* fills *out for sample idx; the first call per sample searches RDRAM for its
 * sound-bank records */
bool samples_info(int idx, sample_info_t *out);

/* muting a sample un-solos it and soloing un-mutes it */
void samples_toggle_mute(int idx);
void samples_toggle_solo(int idx);

/* parse a --mute list like "1,3,5-7" (1-based sample numbers) to mute those
 * samples in every track as soon as they are discovered; false on bad input */
bool samples_set_premute(const char *list);

#endif
