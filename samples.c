#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "samples.h"
#include "memory.h"
#include "usf.h"

/*
 * How it works
 *
 * Every audio frame the CPU builds a command list (alist) for the RSP. Each
 * playing voice appears in it as
 *
 *     LOADBUFF  dram, count     fetch compressed sample data into DMEM
 *     ADPCM     state, flags    decode it; state is the voice's decoder state
 *
 * (a decode may also reuse data already in DMEM, without a LOADBUFF). The
 * decoder state address is fixed per voice, so it identifies the voice. The
 * game sets the INIT flag on the first decode of a note, and a note always
 * starts at its sample's first byte, so the address loaded on an INIT frame
 * identifies the sample. From then on, everything that voice decodes
 * (including loops) belongs to that sample, until its next INIT.
 *
 * Sample data is usually copied from ROM into recycled RDRAM cache buffers, so
 * the same sample lands at different RDRAM addresses over time. PI DMAs
 * (ROM -> RDRAM) tell us which ROM bytes each buffer holds, and samples are
 * keyed by ROM address. Data already resident in RDRAM is keyed by its RDRAM
 * address instead.
 *
 * Channels come from libultra's sequence player (see find_channel()): at a
 * note start we follow the voice's decoder state to the synthesizer's
 * physical voice and from there to the player's voice state, which records
 * the MIDI channel. If that fails the voice simply has no channel, and when
 * no voice of a track resolves, channel mode is unavailable.
 *
 * A voice is heard only if both its sample and its channel are audible. For
 * a silenced voice we (1) set INIT and clear LOOP on its ADPCM commands so the
 * decoder starts from a zero state rather than its history or the sample's
 * loop state, and (2) mark its LOADBUFFs as silenced and hand the RSP zeros
 * when it performs them. Loads are matched to the RSP's DMAs by their order in
 * the command list, not just by address: two voices playing the same sample in
 * step load the very same bytes, and only the silenced one may get zeros.
 * RDRAM itself is never modified, so mute/unmute take effect on the next
 * audio frame.
 */

#define SAMPLES_MAX      256
#define PREMUTE_MAX      SAMPLES_MAX
#define BUFFERS_MAX      128
#define VOICES_MAX       64
#define LOADS_MAX        512

/* PI DMAs larger than this are bulk loads (sound banks, sequences, code)
 * rather than streamed sample chunks */
#define SAMPLE_DMA_MAX   0x1000

/* note starts of one sample may differ by a few bytes of alignment slop */
#define START_SLOP       16

/* keys of samples resident in RDRAM (not loaded through a cache buffer) */
#define KEY_RDRAM        SAMPLES_KEY_RDRAM

/* Activity history: one slot per BUCKET_MS of play_time, kept for
 * NBUCKETS * BUCKET_MS. That has to cover the audio queue latency (the display
 * looks this far into the past) plus the activity window. */
#define BUCKET_MS        10.0
#define NBUCKETS         128
/* something counts as playing if a voice decoded it within this window;
 * voices decode once per audio frame (~16-20ms) */
#define ACTIVE_WINDOW_MS 60.0

/* ADPCM command flags */
#define A_INIT 1
#define A_LOOP 2

/* what can be muted or soloed: a sample or a channel */
typedef struct
{
    bool     muted, soloed;
    /* hits[b % NBUCKETS] == b + 1 if a voice decoded it in bucket b */
    uint32_t hits[NBUCKETS];
} group_t;

typedef struct
{
    group_t  g;
    uint32_t key;          /* ROM offset of the sample start, or KEY_RDRAM | dram */
    unsigned notes;
    int      last_channel; /* channel of its latest note, -1 if unknown */
    bool     bank_searched;
    sample_info_t bank;    /* the sound-bank fields of sample_info_t */
} sample_t;

typedef struct
{
    group_t  g;
    unsigned notes;
    int      last_key;
    uint8_t  used[SAMPLES_MAX / 8];   /* bitmap of sample indices played */
} channel_t;

/* an RDRAM range that last received ROM bytes [rom, rom + len) */
typedef struct
{
    uint32_t dram, len, rom;
} buffer_t;

/* a voice, by decoder state address */
typedef struct
{
    uint32_t state;
    int      sample;       /* -1 until we see a note start */
    int      channel;      /* -1 if unknown */
    uint32_t pvoice_ref;   /* RDRAM address of the physical voice's pointer to
                            * this decoder state, 0 until found */
} voice_t;

/* a LOADBUFF of the current audio frame's command list, in order */
typedef struct
{
    uint32_t dram, len;
    bool     silent;       /* belongs to a silenced voice */
    bool     done;         /* the RSP has performed it */
} load_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static sample_t samples[SAMPLES_MAX];
static int nsamples = 0;
static channel_t channels[SAMPLES_CHANNELS];
static bool channels_found = false;
static uint32_t pool_lo = 0, pool_hi = 0;   /* where voice states were found */
static buffer_t buffers[BUFFERS_MAX];
static int nbuffers = 0;
static voice_t voices[VOICES_MAX];
static int nvoices = 0;
static load_t loads[LOADS_MAX];
static int nloads = 0;
static int load_next = 0;      /* first load the RSP may not have done yet */
static int load_last = -1;     /* the load the RSP performed most recently */
static bool premute[PREMUTE_MAX];
static bool premute_channel[SAMPLES_CHANNELS];

void samples_reset(void)
{
    pthread_mutex_lock(&lock);
    nsamples = 0;
    nbuffers = 0;
    nvoices = 0;
    nloads = 0;
    load_next = 0;
    load_last = -1;
    memset(channels, 0, sizeof(channels));
    for (int c = 0; c < SAMPLES_CHANNELS; c++)
        channels[c].g.muted = premute_channel[c];
    channels_found = false;
    pool_lo = pool_hi = 0;
    pthread_mutex_unlock(&lock);
}

/* ---- ROM -> RDRAM copies ---------------------------------------------- */

void samples_on_dma(uint32_t rom, uint32_t dram, uint32_t len)
{
    if (len == 0)
        return;

    pthread_mutex_lock(&lock);
    /* forget buffers this DMA overwrote */
    for (int k = 0; k < nbuffers; )
    {
        buffer_t *f = &buffers[k];
        if (f->dram < dram + len && dram < f->dram + f->len)
        {
            memmove(f, f + 1, (nbuffers - k - 1) * sizeof(*f));
            nbuffers--;
        }
        else
        {
            k++;
        }
    }
    if (len <= SAMPLE_DMA_MAX)
    {
        if (nbuffers == BUFFERS_MAX)
        {
            memmove(buffers, buffers + 1, (BUFFERS_MAX - 1) * sizeof(*buffers));
            nbuffers--;
        }
        buffers[nbuffers++] = (buffer_t){ dram, len, rom };
    }
    pthread_mutex_unlock(&lock);
}

/* stable key for the sample data at RDRAM offset dram */
static uint32_t key_at_dram(uint32_t dram)
{
    for (int k = nbuffers - 1; k >= 0; k--)
    {
        const buffer_t *f = &buffers[k];
        if (dram >= f->dram && dram < f->dram + f->len)
            return f->rom + (dram - f->dram);
    }
    return KEY_RDRAM | dram;
}

/* ---- mute groups ----------------------------------------------------------- */

static bool group_audible(const group_t *g, bool solo_active)
{
    return !g->muted && (!solo_active || g->soloed);
}

static void group_hit(group_t *g)
{
    uint32_t b = (uint32_t)(play_time / BUCKET_MS);
    g->hits[b % NBUCKETS] = b + 1;
}

static bool group_was_active(const group_t *g, double t)
{
    if (t < 0)
        return false;
    int64_t tb = (int64_t)(t / BUCKET_MS);
    int window = (int)(ACTIVE_WINDOW_MS / BUCKET_MS);
    for (int k = 0; k <= window && tb - k >= 0; k++)
    {
        uint32_t bb = (uint32_t)(tb - k);
        if (g->hits[bb % NBUCKETS] == bb + 1)
            return true;
    }
    return false;
}

/* mute and solo are exclusive: a muted solo would be a green cell that
 * plays nothing */
static void group_toggle_mute(group_t *g)
{
    g->muted = !g->muted;
    if (g->muted)
        g->soloed = false;
}

static void group_toggle_solo(group_t *g)
{
    g->soloed = !g->soloed;
    if (g->soloed)
        g->muted = false;
}

static bool samples_solo_active(void)
{
    for (int k = 0; k < nsamples; k++)
        if (samples[k].g.soloed)
            return true;
    return false;
}

static bool channels_solo_active(void)
{
    for (int c = 0; c < SAMPLES_CHANNELS; c++)
        if (channels[c].g.soloed)
            return true;
    return false;
}

/* ---- samples and voices ------------------------------------------------ */

/* the sample starting at key, numbering it on first sight */
static int sample_for_start(uint32_t key)
{
    for (int k = 0; k < nsamples; k++)
    {
        uint32_t d = key > samples[k].key ? key - samples[k].key : samples[k].key - key;
        if (d < START_SLOP && (key & KEY_RDRAM) == (samples[k].key & KEY_RDRAM))
            return k;
    }
    if (nsamples == SAMPLES_MAX)
        return -1;
    sample_t *s = &samples[nsamples];
    memset(s, 0, sizeof(*s));
    s->key = key;
    s->last_channel = -1;
    s->g.muted = nsamples < PREMUTE_MAX && premute[nsamples];
    return nsamples++;
}

static voice_t *voice_for_state(uint32_t state)
{
    for (int k = 0; k < nvoices; k++)
        if (voices[k].state == state)
            return &voices[k];
    if (nvoices == VOICES_MAX)
        return NULL;
    voices[nvoices] = (voice_t){ state, -1, -1, 0 };
    return &voices[nvoices++];
}

static uint32_t rd32(uint32_t a) { return *(uint32_t *)(N64MEM + (a & 0x7FFFFF)); }
static uint8_t  rd8(uint32_t a)  { return N64MEM[(a & 0x7FFFFF) ^ 3]; }

static bool is_ptr(uint32_t p)
{
    return (p >> 24) == 0x80 && (p & 0xFFFFFF) < RdramSize;
}

/* ---- channels (libultra sequence player) ---------------------------------- */

/*
 * libultra keeps, for every note the sequence player starts,
 *
 *   ALVoiceState { ALVoice voice; ALSound *sound; ALMicroTime envEndTime;
 *                  f32 pitch, vibrato; u8 envGain, channel, key, velocity; ... }
 *   ALVoice      { ALLink node; PVoice *pvoice; ... }      (pvoice at +8)
 *
 * so the channel byte sits 0x11 bytes after the sound pointer, which sits
 * 0x14 bytes after the pvoice pointer. The synthesizer's PVoice holds a
 * pointer to its ADPCM decoder state somewhere in its first 0x40 bytes; that
 * state address is what identifies voices in the command list.
 *
 * To check we found the right record, the sound's wavetable must start at
 * the sample the voice just started playing.
 */
#define VS_SOUND_AFTER_PVOICE  0x14
#define VS_CHANNEL_AFTER_SOUND 0x11
#define VS_KEY_AFTER_SOUND     0x12
#define PVOICE_REF_MAX         0x40
#define POOL_MARGIN            0x800

/* does the voice-state field at a (its pvoice pointer) describe sample key? */
static bool voice_state_matches(uint32_t a, uint32_t key)
{
    uint32_t sound = rd32(a + VS_SOUND_AFTER_PVOICE);
    if (!is_ptr(sound))
        return false;
    uint32_t wave = rd32((sound & 0x7FFFFF) + 8);
    if (!is_ptr(wave))
        return false;
    uint32_t base = rd32(wave & 0x7FFFFF);
    uint32_t b = (key & KEY_RDRAM) ? (base & 0x7FFFFF) : (base & 0x0FFFFFFF);
    uint32_t k = (key & KEY_RDRAM) ? (key & 0x7FFFFF) : key;
    /* the load address of a note start can be a few bytes off the
     * wavetable's base (alignment) */
    return (b > k ? b - k : k - b) < START_SLOP;
}

/* search [lo, hi) for a voice state whose pvoice pointer points just before
 * ref (within PVOICE_REF_MAX) and that plays sample key; returns its address */
static uint32_t scan_voice_states(uint32_t lo, uint32_t hi, uint32_t ref, uint32_t key)
{
    uint32_t top = 0x80000000u | ref;
    uint32_t bottom = top - PVOICE_REF_MAX;
    for (uint32_t a = lo; a + 0x20 <= hi; a += 4)
    {
        uint32_t w = rd32(a);
        if (w >= bottom && w <= top && !(w & 3) && voice_state_matches(a, key))
            return a;
    }
    return 0;
}

/* the MIDI channel (0-15) voice v plays sample key on, or -1 */
static int find_channel(voice_t *v, uint32_t key)
{
    uint32_t want = 0x80000000u | v->state;
    uint32_t vs = 0;

    /* known physical voice: look in the voice-state pool first */
    if (v->pvoice_ref)
    {
        if (pool_hi)
            vs = scan_voice_states(pool_lo, pool_hi, v->pvoice_ref, key);
        if (!vs)
            vs = scan_voice_states(0, RdramSize, v->pvoice_ref, key);
    }
    else
    {
        /* every RDRAM word pointing at the decoder state is a candidate for
         * the physical voice's reference to it */
        for (uint32_t r = 0; r + 4 <= RdramSize && !vs; r += 4)
        {
            if (rd32(r) != want)
                continue;
            vs = scan_voice_states(pool_hi ? pool_lo : 0, pool_hi ? pool_hi : RdramSize, r, key);
            if (!vs && pool_hi)
                vs = scan_voice_states(0, RdramSize, r, key);
            if (vs)
                v->pvoice_ref = r;
        }
    }
    if (!vs)
        return -1;

    if (!pool_hi)
    {
        pool_lo = vs > POOL_MARGIN ? vs - POOL_MARGIN : 0;
        pool_hi = vs + POOL_MARGIN;
    }
    else
    {
        if (vs < pool_lo + POOL_MARGIN / 2)
            pool_lo = vs > POOL_MARGIN ? vs - POOL_MARGIN : 0;
        if (vs + POOL_MARGIN / 2 > pool_hi)
            pool_hi = vs + POOL_MARGIN;
    }
    if (pool_hi > RdramSize)
        pool_hi = RdramSize;

    uint32_t sound = vs + VS_SOUND_AFTER_PVOICE;
    int ch = rd8(sound + VS_CHANNEL_AFTER_SOUND);
    if (ch >= SAMPLES_CHANNELS)
        return -1;
    channels[ch].last_key = rd8(sound + VS_KEY_AFTER_SOUND);
    return ch;
}

/* ---- the audio command list -------------------------------------------- */

/* OSTask fields (the task header libultra leaves at DMEM 0xFC0), as byte
 * offsets of 32-bit words */
#define TASK_HEADER      0xFC0
#define TASK_UCODE_DATA  0x18
#define TASK_DATA_PTR    0x30
#define TASK_DATA_SIZE   0x34

static uint32_t task_word(uint32_t off)
{
    return *(uint32_t *)(DMEM + TASK_HEADER + off);
}

/* Which audio command-list format the task's microcode uses: 1 (early
 * libultra, e.g. Mario 64), 2 (later libultra, e.g. Banjo-Kazooie), 3 (the
 * "n" library, e.g. Zelda, Smash Bros.) or 0 if unknown. Heuristic from
 * Mupen64's HLE audio plugin: it looks at the microcode's data section. */
static int audio_abi(void)
{
    uint32_t ucode_data = task_word(TASK_UCODE_DATA) & 0x7FFFFF;
    if (ucode_data + 0x34 > RdramSize)
        return 0;
    uint8_t first = *(uint8_t *)(N64MEM + ucode_data);
    if (first == 0xF)
        return 0;
    if (first != 0x1)
        return 3;
    return (*(uint32_t *)(N64MEM + ucode_data + 0x30) == 0xF0000F00) ? 1 : 2;
}

void samples_on_audio_task(void)
{
    int abi = audio_abi();
    uint32_t data_ptr = task_word(TASK_DATA_PTR) & 0x7FFFFF;
    uint32_t data_size = task_word(TASK_DATA_SIZE);

    pthread_mutex_lock(&lock);
    nloads = 0;
    load_next = 0;
    load_last = -1;
    if (abi == 0 || data_size > 0x10000 || data_ptr + data_size > RdramSize)
    {
        pthread_mutex_unlock(&lock);
        return;
    }

    const uint8_t op_loadbuff = (abi == 2) ? 0x14 : 0x04;
    const uint8_t op_adpcm = 0x01;
    const uint8_t op_setbuff = 0x08;   /* ABI 1 only: sets LOADBUFF's count */
    bool sample_solo = samples_solo_active();
    bool channel_solo = channels_solo_active();

    uint32_t setbuff_count = 0;
    bool loaded = false;               /* a LOADBUFF since the last ADPCM */
    uint32_t load_dram = 0;
    int load_idx = -1;                 /* that LOADBUFF in loads[], or -1 */

    for (uint32_t i = 0; i + 8 <= data_size; i += 8)
    {
        uint32_t *w0 = (uint32_t *)(N64MEM + data_ptr + i);
        uint32_t *w1 = w0 + 1;
        uint8_t op = *w0 >> 24;

        if (abi == 1 && op == op_setbuff && !((*w0 >> 16) & 0x8))
        {
            setbuff_count = *w1 & 0xFFFF;
        }
        else if (op == op_loadbuff)
        {
            loaded = true;
            load_dram = *w1 & 0xFFFFFF;
            uint32_t len = (abi == 1) ? setbuff_count : (*w0 >> 12) & 0xFFF;
            load_idx = -1;
            if (nloads < LOADS_MAX)
            {
                load_idx = nloads;
                loads[nloads++] = (load_t){ load_dram, len, false, false };
            }
        }
        else if (op == op_adpcm)
        {
            uint32_t state = (abi == 3 ? *w0 : *w1) & 0xFFFFFF;
            uint32_t flags = (abi == 3) ? (*w1 >> 28) : ((*w0 >> 16) & 0xFF);
            voice_t *v = voice_for_state(state);

            /* a note start names the sample (and channel) this voice plays
             * from now on */
            if (v && (flags & A_INIT) && loaded)
            {
                uint32_t key = key_at_dram(load_dram);
                v->sample = sample_for_start(key);
                v->channel = find_channel(v, key);
                if (v->sample >= 0)
                {
                    sample_t *s = &samples[v->sample];
                    s->notes++;
                    /* a sample is normally played by one channel, so if the
                     * lookup failed, guess the one it last played on rather
                     * than letting the note slip past channel mutes */
                    if (v->channel < 0)
                        v->channel = s->last_channel;
                    else
                        s->last_channel = v->channel;
                }
                if (v->channel >= 0)
                {
                    channel_t *c = &channels[v->channel];
                    channels_found = true;
                    c->notes++;
                    if (v->sample >= 0)
                        c->used[v->sample / 8] |= 1 << (v->sample % 8);
                }
            }

            if (v && v->sample >= 0)
            {
                sample_t *s = &samples[v->sample];
                channel_t *c = v->channel >= 0 ? &channels[v->channel] : NULL;
                group_hit(&s->g);
                if (c)
                    group_hit(&c->g);
                bool heard = group_audible(&s->g, sample_solo) &&
                             (c ? group_audible(&c->g, channel_solo) : !channel_solo);
                if (!heard)
                {
                    if (abi == 3)   /* flags in the top nibble of word 1 */
                        *w1 = (*w1 & ~((uint32_t)A_LOOP << 28)) | ((uint32_t)A_INIT << 28);
                    else            /* flags in bits 16-23 of word 0 */
                        *w0 = (*w0 & ~((uint32_t)A_LOOP << 16)) | ((uint32_t)A_INIT << 16);
                    if (loaded && load_idx >= 0)
                        loads[load_idx].silent = true;
                }
            }
            loaded = false;
        }
    }
    pthread_mutex_unlock(&lock);
}

/* ---- RSP reads ----------------------------------------------------------- */

void samples_on_rsp_read(uint32_t dram, uint8_t *dmem, uint32_t dmem_off, uint32_t len)
{
    pthread_mutex_lock(&lock);
    /* The RSP performs the LOADBUFFs in command-list order, each as a DMA
     * from the 8-byte aligned load address. Other DMAs (the command list
     * itself, decoder state, ...) match no load and are left alone. */
    const load_t *l = NULL;
    for (int k = load_next; k < nloads; k++)
    {
        if (!loads[k].done && (loads[k].dram & ~7u) == dram)
        {
            loads[k].done = true;
            load_next = k + 1;
            load_last = k;
            l = &loads[k];
            break;
        }
    }
    /* a load split over several DMAs: the later pieces continue the last one */
    if (!l && load_last >= 0 && dram > loads[load_last].dram &&
        dram < loads[load_last].dram + loads[load_last].len)
        l = &loads[load_last];

    if (l && l->silent)
    {
        uint32_t lo = dram > l->dram ? dram : l->dram;
        uint32_t hi = dram + len < l->dram + l->len ? dram + len : l->dram + l->len;
        /* DMEM is stored word-swapped like RDRAM, hence the ^ 3 */
        for (uint32_t r = lo; r < hi; r++)
            dmem[((dmem_off + (r - dram)) & 0xFFF) ^ 3] = 0;
    }
    pthread_mutex_unlock(&lock);
}

/* ---- sound-bank lookup (details view) ---------------------------------- */

/*
 * libultra sound banks, once loaded and patched in RDRAM, hold for each sample
 *
 *   ALSound     { ALEnvelope *env; ALKeyMap *keyMap; ALWaveTable *wave;
 *                 u8 pan, volume, flags; }
 *   ALWaveTable { u8 *base; s32 len; u8 type, flags; ...; loop *, book * }
 *   ALKeyMap    { u8 velMin, velMax, keyMin, keyMax, keyBase; s8 detune; }
 *   loop        { u32 start, end; s32 count; ... }
 *
 * with base patched to the sample's ROM address. We find the wavetable by its
 * base, then the sound that points to it. Games with their own sound driver
 * use other formats and simply show no bank details.
 */



/* a pointer to the ALSound whose wave field points at the wavetable wt */
static uint32_t find_sound(uint32_t wt)
{
    uint32_t want = 0x80000000u | wt;
    /* banks usually store the sound right before its wavetable */
    if (wt >= 8 && rd32(wt - 8) == want && is_ptr(rd32(wt - 16)) && is_ptr(rd32(wt - 12)))
        return wt - 16;
    for (uint32_t a = 8; a + 4 <= RdramSize; a += 4)
        if (rd32(a) == want && is_ptr(rd32(a - 8)) && is_ptr(rd32(a - 4)))
            return a - 8;
    return 0;
}

static void bank_lookup(uint32_t key, sample_info_t *out)
{
    memset(out, 0, sizeof(*out));
    if (key & KEY_RDRAM)
        return;
    for (uint32_t wt = 0; wt + 20 <= RdramSize; wt += 4)
    {
        if ((rd32(wt) & 0x0FFFFFFF) != key)
            continue;
        uint32_t len = rd32(wt + 4), loop = rd32(wt + 12), book = rd32(wt + 16);
        uint8_t type = rd8(wt + 8), flags = rd8(wt + 9);
        if (len == 0 || len >= 0x1000000 || type > 1 || flags != 1)
            continue;
        if ((loop && !is_ptr(loop)) || (type == 0 && !is_ptr(book)))
            continue;
        uint32_t snd = find_sound(wt);
        if (!snd)
            continue;
        uint32_t km = rd32(snd + 4) & 0x7FFFFF;

        out->has_bank = true;
        out->len = len;
        out->type = type;
        if (loop)
        {
            loop &= 0x7FFFFF;
            out->loops = true;
            out->loop_start = rd32(loop);
            out->loop_end = rd32(loop + 4);
            out->loop_count = (int32_t)rd32(loop + 8);
        }
        out->key_min = rd8(km + 2);
        out->key_max = rd8(km + 3);
        out->key_base = rd8(km + 4);
        out->detune = (int8_t)rd8(km + 5);
        return;
    }
}

bool samples_info(int idx, sample_info_t *out)
{
    pthread_mutex_lock(&lock);
    if (idx < 0 || idx >= nsamples)
    {
        pthread_mutex_unlock(&lock);
        return false;
    }
    uint32_t key = samples[idx].key;
    bool searched = samples[idx].bank_searched;
    pthread_mutex_unlock(&lock);

    if (!searched)
    {
        /* scan RDRAM without holding the lock so emulation is not stalled;
         * the bank is static once loaded, so one look is enough */
        sample_info_t bank;
        bank_lookup(key, &bank);
        pthread_mutex_lock(&lock);
        if (idx < nsamples && samples[idx].key == key)
        {
            samples[idx].bank = bank;
            samples[idx].bank_searched = true;
        }
        pthread_mutex_unlock(&lock);
    }

    pthread_mutex_lock(&lock);
    bool ok = idx < nsamples;
    if (ok)
    {
        *out = samples[idx].bank;
        out->key = samples[idx].key;
        out->notes = samples[idx].notes;
    }
    pthread_mutex_unlock(&lock);
    return ok;
}

/* ---- UI -------------------------------------------------------------------- */

/* the group for (kind, idx), or NULL; call with the lock held */
static group_t *group_at(int kind, int idx)
{
    if (kind == SAMPLES_KIND_CHANNEL)
        return (channels_found && idx >= 0 && idx < SAMPLES_CHANNELS) ? &channels[idx].g : NULL;
    return (idx >= 0 && idx < nsamples) ? &samples[idx].g : NULL;
}

int samples_count(void)
{
    pthread_mutex_lock(&lock);
    int n = nsamples;
    pthread_mutex_unlock(&lock);
    return n;
}

bool channels_available(void)
{
    pthread_mutex_lock(&lock);
    bool r = channels_found;
    pthread_mutex_unlock(&lock);
    return r;
}

bool group_is_muted(int kind, int idx)
{
    pthread_mutex_lock(&lock);
    group_t *g = group_at(kind, idx);
    bool r = g && g->muted;
    pthread_mutex_unlock(&lock);
    return r;
}

bool group_is_soloed(int kind, int idx)
{
    pthread_mutex_lock(&lock);
    group_t *g = group_at(kind, idx);
    bool r = g && g->soloed;
    pthread_mutex_unlock(&lock);
    return r;
}

bool group_is_audible(int kind, int idx)
{
    pthread_mutex_lock(&lock);
    group_t *g = group_at(kind, idx);
    bool solo = kind == SAMPLES_KIND_CHANNEL ? channels_solo_active() : samples_solo_active();
    bool r = g && group_audible(g, solo);
    pthread_mutex_unlock(&lock);
    return r;
}

bool group_was_active_at(int kind, int idx, double t)
{
    pthread_mutex_lock(&lock);
    group_t *g = group_at(kind, idx);
    bool r = g && group_was_active(g, t);
    pthread_mutex_unlock(&lock);
    return r;
}

void group_mute(int kind, int idx)
{
    pthread_mutex_lock(&lock);
    group_t *g = group_at(kind, idx);
    if (g)
        group_toggle_mute(g);
    pthread_mutex_unlock(&lock);
}

void group_solo(int kind, int idx)
{
    pthread_mutex_lock(&lock);
    group_t *g = group_at(kind, idx);
    if (g)
        group_toggle_solo(g);
    pthread_mutex_unlock(&lock);
}

bool channel_info(int ch, channel_info_t *out)
{
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&lock);
    bool ok = channels_found && ch >= 0 && ch < SAMPLES_CHANNELS;
    if (ok)
    {
        const channel_t *c = &channels[ch];
        out->notes = c->notes;
        out->last_key = c->notes ? c->last_key : -1;
        for (int k = 0; k < nsamples && out->nsamples < CHANNEL_INFO_SAMPLES; k++)
            if (c->used[k / 8] & (1 << (k % 8)))
                out->samples[out->nsamples++] = k;
    }
    pthread_mutex_unlock(&lock);
    return ok;
}

/* parse "1,3,5-7" into flags[0..max-1] (1-based numbers in the list) */
static bool parse_list(const char *list, bool *flags, int max)
{
    const char *p = list;
    while (*p)
    {
        char *e;
        long lo = strtol(p, &e, 10);
        if (e == p || lo < 1)
            return false;
        long hi = lo;
        p = e;
        if (*p == '-')
        {
            p++;
            hi = strtol(p, &e, 10);
            if (e == p || hi < lo)
                return false;
            p = e;
        }
        for (long n = lo; n <= hi && n <= max; n++)
            flags[n - 1] = true;
        if (*p == ',')
            p++;
        else if (*p)
            return false;
    }
    return true;
}

bool samples_set_premute(const char *list)
{
    return parse_list(list, premute, PREMUTE_MAX);
}

bool channels_set_premute(const char *list)
{
    return parse_list(list, premute_channel, SAMPLES_CHANNELS);
}
