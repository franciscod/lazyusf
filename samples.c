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
 * For a silenced voice we (1) set INIT and clear LOOP on its ADPCM commands so
 * the decoder starts from a zero state rather than its history or the
 * sample's loop state, and (2) remember the RDRAM ranges its LOADBUFFs fetch
 * and hand the RSP zeros when it DMAs them. RDRAM itself is never modified,
 * so mute/unmute take effect on the next audio frame.
 */

#define SAMPLES_MAX      256
#define PREMUTE_MAX      SAMPLES_MAX
#define BUFFERS_MAX      128
#define VOICES_MAX       64
#define SILENT_MAX       256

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
/* a sample counts as playing if a voice decoded it within this window; voices
 * decode once per audio frame (~16-20ms) */
#define ACTIVE_WINDOW_MS 60.0

/* ADPCM command flags */
#define A_INIT 1
#define A_LOOP 2

typedef struct
{
    uint32_t key;          /* ROM offset of the sample start, or KEY_RDRAM | dram */
    bool     muted, soloed;
    unsigned notes;
    bool     bank_searched;
    sample_info_t bank;    /* the sound-bank fields of sample_info_t */
    /* hits[b % NBUCKETS] == b + 1 if a voice decoded the sample in bucket b */
    uint32_t hits[NBUCKETS];
} sample_t;

/* an RDRAM range that last received ROM bytes [rom, rom + len) */
typedef struct
{
    uint32_t dram, len, rom;
} buffer_t;

/* a voice, by decoder state address, and the sample (index) it plays */
typedef struct
{
    uint32_t state;
    int      sample;       /* -1 until we see a note start */
} voice_t;

/* an RDRAM range a silenced voice loads in the current audio frame */
typedef struct
{
    uint32_t dram, len;
} range_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static sample_t samples[SAMPLES_MAX];
static int nsamples = 0;
static buffer_t buffers[BUFFERS_MAX];
static int nbuffers = 0;
static voice_t voices[VOICES_MAX];
static int nvoices = 0;
static range_t silent[SILENT_MAX];
static int nsilent = 0;
static bool premute[PREMUTE_MAX];

void samples_reset(void)
{
    pthread_mutex_lock(&lock);
    nsamples = 0;
    nbuffers = 0;
    nvoices = 0;
    nsilent = 0;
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
    s->muted = nsamples < PREMUTE_MAX && premute[nsamples];
    return nsamples++;
}

static voice_t *voice_for_state(uint32_t state)
{
    for (int k = 0; k < nvoices; k++)
        if (voices[k].state == state)
            return &voices[k];
    if (nvoices == VOICES_MAX)
        return NULL;
    voices[nvoices] = (voice_t){ state, -1 };
    return &voices[nvoices++];
}

static bool any_soloed(void)
{
    for (int k = 0; k < nsamples; k++)
        if (samples[k].soloed)
            return true;
    return false;
}

static bool audible(const sample_t *s, bool solo_active)
{
    return !s->muted && (!solo_active || s->soloed);
}

static void mark_hit(sample_t *s)
{
    uint32_t b = (uint32_t)(play_time / BUCKET_MS);
    s->hits[b % NBUCKETS] = b + 1;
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
    nsilent = 0;
    if (abi == 0 || data_size > 0x10000 || data_ptr + data_size > RdramSize)
    {
        pthread_mutex_unlock(&lock);
        return;
    }

    const uint8_t op_loadbuff = (abi == 2) ? 0x14 : 0x04;
    const uint8_t op_adpcm = 0x01;
    const uint8_t op_setbuff = 0x08;   /* ABI 1 only: sets LOADBUFF's count */
    bool solo_active = any_soloed();

    uint32_t setbuff_count = 0;
    bool loaded = false;               /* a LOADBUFF since the last ADPCM */
    uint32_t load_dram = 0, load_len = 0;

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
            load_len = (abi == 1) ? setbuff_count : (*w0 >> 12) & 0xFFF;
        }
        else if (op == op_adpcm)
        {
            uint32_t state = (abi == 3 ? *w0 : *w1) & 0xFFFFFF;
            uint32_t flags = (abi == 3) ? (*w1 >> 28) : ((*w0 >> 16) & 0xFF);
            voice_t *v = voice_for_state(state);

            /* a note start names the sample this voice plays from now on */
            if (v && (flags & A_INIT) && loaded)
            {
                v->sample = sample_for_start(key_at_dram(load_dram));
                if (v->sample >= 0)
                    samples[v->sample].notes++;
            }

            if (v && v->sample >= 0)
            {
                sample_t *s = &samples[v->sample];
                mark_hit(s);
                if (!audible(s, solo_active))
                {
                    if (abi == 3)   /* flags in the top nibble of word 1 */
                        *w1 = (*w1 & ~((uint32_t)A_LOOP << 28)) | ((uint32_t)A_INIT << 28);
                    else            /* flags in bits 16-23 of word 0 */
                        *w0 = (*w0 & ~((uint32_t)A_LOOP << 16)) | ((uint32_t)A_INIT << 16);
                    if (loaded && load_len && nsilent < SILENT_MAX)
                        silent[nsilent++] = (range_t){ load_dram, load_len };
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
    for (int k = 0; k < nsilent; k++)
    {
        uint32_t lo = dram > silent[k].dram ? dram : silent[k].dram;
        uint32_t hi = dram + len < silent[k].dram + silent[k].len
                    ? dram + len : silent[k].dram + silent[k].len;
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

static uint32_t rd32(uint32_t a) { return *(uint32_t *)(N64MEM + (a & 0x7FFFFF)); }
static uint8_t  rd8(uint32_t a)  { return N64MEM[(a & 0x7FFFFF) ^ 3]; }

static bool is_ptr(uint32_t p)
{
    return (p >> 24) == 0x80 && (p & 0xFFFFFF) < RdramSize;
}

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

static sample_t *by_index(int idx)
{
    return (idx >= 0 && idx < nsamples) ? &samples[idx] : NULL;
}

int samples_count(void)
{
    pthread_mutex_lock(&lock);
    int n = nsamples;
    pthread_mutex_unlock(&lock);
    return n;
}

bool samples_is_muted(int idx)
{
    pthread_mutex_lock(&lock);
    sample_t *s = by_index(idx);
    bool r = s && s->muted;
    pthread_mutex_unlock(&lock);
    return r;
}

bool samples_is_soloed(int idx)
{
    pthread_mutex_lock(&lock);
    sample_t *s = by_index(idx);
    bool r = s && s->soloed;
    pthread_mutex_unlock(&lock);
    return r;
}

bool samples_is_audible(int idx)
{
    pthread_mutex_lock(&lock);
    sample_t *s = by_index(idx);
    bool r = s && audible(s, any_soloed());
    pthread_mutex_unlock(&lock);
    return r;
}

bool samples_was_active(int idx, double t)
{
    bool r = false;
    if (t < 0)
        return false;
    pthread_mutex_lock(&lock);
    sample_t *s = by_index(idx);
    if (s)
    {
        int64_t tb = (int64_t)(t / BUCKET_MS);
        int window = (int)(ACTIVE_WINDOW_MS / BUCKET_MS);
        for (int k = 0; k <= window && tb - k >= 0; k++)
        {
            uint32_t bb = (uint32_t)(tb - k);
            if (s->hits[bb % NBUCKETS] == bb + 1)
            {
                r = true;
                break;
            }
        }
    }
    pthread_mutex_unlock(&lock);
    return r;
}

void samples_toggle_mute(int idx)
{
    pthread_mutex_lock(&lock);
    sample_t *s = by_index(idx);
    if (s)
    {
        /* mute and solo are exclusive: a muted solo would be a green cell
         * that plays nothing */
        s->muted = !s->muted;
        if (s->muted)
            s->soloed = false;
    }
    pthread_mutex_unlock(&lock);
}

void samples_toggle_solo(int idx)
{
    pthread_mutex_lock(&lock);
    sample_t *s = by_index(idx);
    if (s)
    {
        s->soloed = !s->soloed;
        if (s->soloed)
            s->muted = false;
    }
    pthread_mutex_unlock(&lock);
}

bool samples_set_premute(const char *list)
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
        for (long n = lo; n <= hi && n <= PREMUTE_MAX; n++)
            premute[n - 1] = true;
        if (*p == ',')
            p++;
        else if (*p)
            return false;
    }
    return true;
}
