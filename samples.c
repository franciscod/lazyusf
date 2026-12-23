#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "samples.h"
#include "memory.h"
#include "usf.h"

/*
 * How it works
 *
 * 1. PI DMAs (ROM -> RDRAM): the sound driver copies sample data from ROM into
 *    a small set of RDRAM cache buffers. We group the ROM ranges it reads into
 *    contiguous clusters (one per sample) and remember which ROM bytes each
 *    RDRAM buffer currently holds.
 *
 * 2. RSP DMAs (RDRAM -> DMEM): the audio microcode reads sample data out of
 *    those buffers to decode it. A read that hits a buffer tells us which
 *    sample is playing right now (even a short looping wave the driver keeps
 *    cached and never copies again), and for a silenced sample we hand the RSP
 *    zeros instead. RDRAM is never modified, so mute/unmute act on the very
 *    next read and muting something that is not audio (sequence data, which
 *    only the CPU reads) does nothing.
 *
 * Clusters get a user-visible number the first time the RSP reads them, so
 * non-audio loads never take up a key.
 */

/* PI DMAs larger than this are bulk loads (sound banks, sequences, code), not
 * streamed sample chunks; they are not attributed to samples. */
#define SAMPLE_DMA_MAX   0x1000

#define CLUSTERS_MAX     512
#define PREMUTE_MAX      256
#define BUFFERS_MAX      128

/* Activity history: one slot per BUCKET_MS of play_time, kept for
 * NBUCKETS * BUCKET_MS. That has to cover the audio queue latency (the display
 * looks this far into the past) plus the activity window. */
#define BUCKET_MS        10.0
#define NBUCKETS         128
/* a sample counts as playing if the RSP read it within this window. The RSP
 * reads every playing voice once per audio frame (~16-20ms), so this only has
 * to bridge a couple of frames. */
#define ACTIVE_WINDOW_MS 60.0

typedef struct
{
    uint32_t start, end;   /* ROM byte range [start, end) */
    int      num;          /* 1-based display number, 0 until the RSP reads it */
    bool     muted, soloed;
    /* hits[b % NBUCKETS] == b + 1 if the RSP read the sample in bucket b */
    uint32_t hits[NBUCKETS];
} cluster_t;

/* an RDRAM range that last received ROM bytes [rom, rom + len) */
typedef struct
{
    uint32_t dram, len, rom;
} buffer_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static cluster_t clusters[CLUSTERS_MAX];
static int nclusters = 0;
static int nnumbered = 0;
static buffer_t buffers[BUFFERS_MAX];
static int nbuffers = 0;
static bool premute[PREMUTE_MAX];

/* voice slots: the ADPCM state address of a voice and the ROM offset of the
 * sample it last decoded, for decodes that reuse data already in DMEM and so
 * have no LOADBUFF in front of them */
#define VOICES_MAX 64
typedef struct
{
    uint32_t state, rom;
} voice_t;
static voice_t voices[VOICES_MAX];
static int nvoices = 0;

void samples_reset(void)
{
    pthread_mutex_lock(&lock);
    nclusters = 0;
    nnumbered = 0;
    nbuffers = 0;
    nvoices = 0;
    pthread_mutex_unlock(&lock);
}

/* cluster with display index idx (0-based), or NULL */
static cluster_t *by_index(int idx)
{
    if (idx < 0 || idx >= nnumbered)
        return NULL;
    for (int k = 0; k < nclusters; k++)
        if (clusters[k].num == idx + 1)
            return &clusters[k];
    return NULL;
}

/* group the ROM range [a, b) into a cluster, creating or merging as needed */
static void observe(uint32_t a, uint32_t b)
{
    int first = -1;
    for (int k = 0; k < nclusters; )
    {
        cluster_t *s = &clusters[k];
        if (a <= s->end && s->start <= b)   /* overlaps or touches */
        {
            if (first < 0)
            {
                first = k;
                if (a < s->start) s->start = a;
                if (b > s->end)   s->end = b;
                k++;
                continue;
            }
            /* this DMA bridges two clusters: fold the later one in */
            cluster_t *f = &clusters[first];
            if (s->start < f->start) f->start = s->start;
            if (s->end > f->end)     f->end = s->end;
            f->muted = f->muted || s->muted;
            f->soloed = f->soloed || s->soloed;
            for (int i = 0; i < NBUCKETS; i++)
                if (s->hits[i] > f->hits[i]) f->hits[i] = s->hits[i];
            int gone = s->num;
            if (gone && (!f->num || gone < f->num))
            {
                gone = f->num;
                f->num = s->num;
            }
            if (gone)
            {
                /* close the gap in the numbering */
                for (int i = 0; i < nclusters; i++)
                    if (clusters[i].num > gone) clusters[i].num--;
                nnumbered--;
            }
            memmove(s, s + 1, (nclusters - k - 1) * sizeof(*s));
            nclusters--;
        }
        else
        {
            k++;
        }
    }

    if (first < 0 && nclusters < CLUSTERS_MAX)
    {
        cluster_t *s = &clusters[nclusters++];
        memset(s, 0, sizeof(*s));
        s->start = a;
        s->end = b;
    }
}

/* forget buffers that the DMA into [dram, dram + len) overwrote */
static void drop_buffers(uint32_t dram, uint32_t len)
{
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
}

void samples_on_dma(uint32_t rom, uint32_t dram, uint32_t len)
{
    if (len == 0)
        return;

    pthread_mutex_lock(&lock);
    drop_buffers(dram, len);
    if (len <= SAMPLE_DMA_MAX)
    {
        observe(rom, rom + len);
        if (nbuffers == BUFFERS_MAX)
        {
            memmove(buffers, buffers + 1, (BUFFERS_MAX - 1) * sizeof(*buffers));
            nbuffers--;
        }
        buffers[nbuffers++] = (buffer_t){ dram, len, rom };
    }
    pthread_mutex_unlock(&lock);
}

static bool any_soloed(void)
{
    for (int k = 0; k < nclusters; k++)
        if (clusters[k].soloed)
            return true;
    return false;
}

static bool audible(const cluster_t *s, bool solo_active)
{
    return !s->muted && (!solo_active || s->soloed);
}

static void mark_hit(cluster_t *s)
{
    uint32_t b = (uint32_t)(play_time / BUCKET_MS);
    s->hits[b % NBUCKETS] = b + 1;
}

void samples_on_rsp_read(uint32_t dram, uint8_t *dmem, uint32_t dmem_off, uint32_t len)
{
    pthread_mutex_lock(&lock);
    if (nbuffers == 0)
    {
        pthread_mutex_unlock(&lock);
        return;
    }
    bool solo_active = any_soloed();

    for (int k = 0; k < nbuffers; k++)
    {
        const buffer_t *f = &buffers[k];
        uint32_t lo = dram > f->dram ? dram : f->dram;
        uint32_t hi = dram + len < f->dram + f->len ? dram + len : f->dram + f->len;
        if (lo >= hi)
            continue;

        /* the ROM bytes the RSP is reading through this buffer */
        uint32_t rlo = f->rom + (lo - f->dram), rhi = f->rom + (hi - f->dram);
        for (int c = 0; c < nclusters; c++)
        {
            cluster_t *s = &clusters[c];
            uint32_t a = rlo > s->start ? rlo : s->start;
            uint32_t b = rhi < s->end ? rhi : s->end;
            if (a >= b)
                continue;

            if (!s->num)
            {
                s->num = ++nnumbered;
                s->muted = s->num <= PREMUTE_MAX && premute[s->num - 1];
            }
            mark_hit(s);

            if (!audible(s, solo_active))
            {
                /* DMEM is stored word-swapped like RDRAM, hence the ^ 3 */
                uint32_t d = dmem_off + (f->dram + (a - f->rom) - dram);
                for (uint32_t i = 0; i < b - a; i++)
                    dmem[((d + i) & 0xFFF) ^ 3] = 0;
            }
        }
    }
    pthread_mutex_unlock(&lock);
}

/* audio command list opcodes and ADPCM flags, per microcode ABI */
#define A_INIT 1
#define A_LOOP 2

/* the ROM offset whose bytes the cache buffer at RDRAM offset dram holds */
static bool rom_at_dram(uint32_t dram, uint32_t *rom)
{
    for (int k = nbuffers - 1; k >= 0; k--)
    {
        const buffer_t *f = &buffers[k];
        if (dram >= f->dram && dram < f->dram + f->len)
        {
            *rom = f->rom + (dram - f->dram);
            return true;
        }
    }
    return false;
}

static cluster_t *cluster_at_rom(uint32_t rom)
{
    for (int c = 0; c < nclusters; c++)
        if (rom >= clusters[c].start && rom < clusters[c].end)
            return &clusters[c];
    return NULL;
}

static voice_t *voice_slot(uint32_t state, bool create)
{
    for (int k = 0; k < nvoices; k++)
        if (voices[k].state == state)
            return &voices[k];
    if (!create || nvoices == VOICES_MAX)
        return NULL;
    voices[nvoices].state = state;
    return &voices[nvoices++];
}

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
    if (abi == 0)
        return;
    uint32_t data_ptr = task_word(TASK_DATA_PTR);
    uint32_t data_size = task_word(TASK_DATA_SIZE);
    uint8_t op_loadbuff = (abi == 2) ? 0x14 : 0x04;
    const uint8_t op_adpcm = 0x01;

    data_ptr &= 0x7FFFFF;
    if (data_size > 0x10000 || data_ptr + data_size > RdramSize)
        return;

    pthread_mutex_lock(&lock);
    if (nbuffers == 0)
    {
        pthread_mutex_unlock(&lock);
        return;
    }
    bool solo_active = any_soloed();

    /* A voice is LOADBUFF (fetch compressed sample data) then ADPCM (decode
     * it); the reverb's own LOADBUFFs read delay lines, which are not in any
     * cache buffer, so they never match a sample. An ADPCM with no sample
     * LOADBUFF in front decodes data left in DMEM: identify its voice by the
     * decoder state address instead. */
    bool have_rom = false;
    uint32_t rom = 0;
    for (uint32_t i = 0; i + 8 <= data_size; i += 8)
    {
        uint32_t *w0 = (uint32_t *)(N64MEM + data_ptr + i);
        uint32_t *w1 = w0 + 1;
        uint8_t op = *w0 >> 24;
        if (op == op_loadbuff)
        {
            have_rom = rom_at_dram(*w1 & 0xFFFFFF, &rom);
        }
        else if (op == op_adpcm)
        {
            uint32_t state = (abi == 3 ? *w0 : *w1) & 0xFFFFFF;
            voice_t *v = voice_slot(state, have_rom);
            if (have_rom && v)
                v->rom = rom;
            else if (!have_rom && v)
                rom = v->rom;
            const cluster_t *voice = (have_rom || v) ? cluster_at_rom(rom) : NULL;
            have_rom = false;
            if (voice && !audible(voice, solo_active))
            {
                if (abi == 3)   /* flags in the top nibble of word 1 */
                    *w1 = (*w1 & ~((uint32_t)A_LOOP << 28)) | ((uint32_t)A_INIT << 28);
                else            /* flags in bits 16-23 of word 0 */
                    *w0 = (*w0 & ~((uint32_t)A_LOOP << 16)) | ((uint32_t)A_INIT << 16);
            }
        }
    }
    pthread_mutex_unlock(&lock);
}

int samples_count(void)
{
    pthread_mutex_lock(&lock);
    int n = nnumbered;
    pthread_mutex_unlock(&lock);
    return n;
}

bool samples_is_muted(int idx)
{
    pthread_mutex_lock(&lock);
    cluster_t *s = by_index(idx);
    bool r = s && s->muted;
    pthread_mutex_unlock(&lock);
    return r;
}

bool samples_is_soloed(int idx)
{
    pthread_mutex_lock(&lock);
    cluster_t *s = by_index(idx);
    bool r = s && s->soloed;
    pthread_mutex_unlock(&lock);
    return r;
}

bool samples_is_audible(int idx)
{
    pthread_mutex_lock(&lock);
    cluster_t *s = by_index(idx);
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
    cluster_t *s = by_index(idx);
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
    cluster_t *s = by_index(idx);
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
    cluster_t *s = by_index(idx);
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
