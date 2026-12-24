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

/* forget all discovered samples, channels and keyboard mutes; called per
 * track (--mute and --mute-channels apply again) */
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

/* what the details view knows about a sample */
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

/* ---- channels: the 16 MIDI channels of libultra's sequence player ---- */

#define SAMPLES_CHANNELS 16

/* true once a voice of this track has been traced to its channel; until then
 * (or for games without libultra's sequence player) only samples can be
 * muted */
bool channels_available(void);

#define CHANNEL_INFO_SAMPLES 16
typedef struct
{
    unsigned notes;        /* notes started on the channel so far */
    int      last_key;     /* MIDI note of the latest, -1 if none */
    int      nsamples;     /* samples it has played, by index */
    int      samples[CHANNEL_INFO_SAMPLES];
} channel_info_t;
bool channel_info(int ch, channel_info_t *out);

/* ---- muting: kind is a sample (index) or a channel (0-15) ---- */

/* A voice is heard only if its sample and its channel are both audible. Each
 * kind has its own mutes and solos; when anything of a kind is soloed, only
 * soloed ones of that kind are heard. Muting un-solos and soloing un-mutes. */
#define SAMPLES_KIND_SAMPLE  0
#define SAMPLES_KIND_CHANNEL 1

bool group_is_muted(int kind, int idx);
bool group_is_soloed(int kind, int idx);
bool group_is_audible(int kind, int idx);
/* true if a voice played it shortly before play_time t (pass a t behind
 * play_time to line the display up with what is coming out of the speakers) */
bool group_was_active_at(int kind, int idx, double t);
void group_mute(int kind, int idx);
void group_solo(int kind, int idx);

/* parse a list like "1,3,5-7" (1-based) of samples (--mute) or channels
 * (--mute-channels) to mute from the start of every track; false on bad
 * input */
bool samples_set_premute(const char *list);
bool channels_set_premute(const char *list);

#endif
