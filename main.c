#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <libgen.h>

#include <getopt.h>
#include <limits.h>
#include <unistd.h>
#include <termios.h>
#include <pthread.h>

#include <signal.h>
#include <errno.h>

#include "main.h"
#include "usf.h"
#include "audio.h"
#include "memory.h"
#include "samples.h"

#define VERSION "0.260624.1"

static const struct
{
    char wildcard[12];
    char * replacement;
} wildcards[7] =
{
    {"%game%", game},
    {"%genre%", genre},
    {"%title%", title},
    {"%artist%", artist},
    {"%copyright%", copyright},
    {"%year%", year},
    {"", NULL} // terminal
};

char filename[PATH_MAX+1];

void StopEmulation(void)
{
    cpu_running = 0;
}

void DisplayError (char * Message, ...)
{
    char Msg[1000];
    va_list ap;

    va_start( ap, Message );
    vsprintf( Msg, Message, ap );
    va_end( ap );

    printf("Error: %s\n", Msg);
}

/* set by key thread to request going back to previous track */
static volatile bool go_prev = false;

/* set by key thread or second Ctrl-C to abort all playback */
static volatile bool quit_all = false;

/* set by -L flag */
static volatile bool loopPlaylist = false;

/* on by default when playing back (see main), set by --forever or toggled with
 * the 'f' key; persists across tracks */
static volatile bool playForever = false;

/* natural track_time saved when entering forever mode, for toggling back */
static uint32_t saved_track_time = 0;

static pthread_mutex_t term_mutex = PTHREAD_MUTEX_INITIALIZER;
static volatile bool display_ready = false;

/* set by the resume handler to reprint the whole track-info block, which the
 * terminal has scrolled away while we were suspended */
static volatile bool redraw_all = false;

/* set by suspend_thread around its own SIGSTOP so the SIGCONT handler knows the
 * resume is already being handled there and must not redraw a second time */
static volatile sig_atomic_t self_suspending = 0;

/* which page of samples the sample keys act on; changed with [ and ] */
static volatile int sample_page = 0;

#define SAMPLES_PER_PAGE 20

/* one key per sample on the page: the number row then the top letter row.
 * Shift + the key solos; for the number row that is what shift types on a US
 * layout, for letters it is the capital on any layout. */
static const char mute_keys[] = "1234567890qwertyuiop";
static const char solo_keys[] = "!@#$%^&*()QWERTYUIOP";

/* toggled with 'v': a table of details for the samples on the current page */
static volatile bool show_details = false;

/* what the mute keys act on, toggled with 'c'; channel mode falls back to
 * samples while channels are not available (see view_kind) */
static volatile int mute_kind = SAMPLES_KIND_SAMPLE;

/* the kind actually shown and controlled right now */
static int view_kind(void)
{
    return (mute_kind == SAMPLES_KIND_CHANNEL && channels_available())
           ? SAMPLES_KIND_CHANNEL : SAMPLES_KIND_SAMPLE;
}

/* how many cells the current kind has */
static int view_count(int kind)
{
    return kind == SAMPLES_KIND_CHANNEL ? SAMPLES_CHANNELS : samples_count();
}

/* SGR style of a key cell at audible time t: lit (reverse video) while
 * playing; red muted, green soloed, grey silenced by someone's solo */
static const char *group_style(int kind, int idx, double t)
{
    bool on = group_was_active_at(kind, idx, t);
    if (group_is_soloed(kind, idx))
        return on ? "1;7;32" : "32";
    if (group_is_muted(kind, idx))
        return on ? "1;7;31" : "31";
    if (!group_is_audible(kind, idx))
        return on ? "2;7" : "2";
    return on ? "1;7" : "2";
}

/* the emulation runs ahead of the speakers by the queued audio; looking that
 * far back makes the lights match what is heard */
static double audible_time(void)
{
    return play_time - AudioQueuedMs();
}

/* page shown, clamped to what the current kind has now */
static int current_page(int *pages_out)
{
    int n = view_count(view_kind());
    int pages = n ? (n + SAMPLES_PER_PAGE - 1) / SAMPLES_PER_PAGE : 1;
    int page = sample_page;
    if (page >= pages) page = pages - 1;
    if (pages_out) *pages_out = pages;
    return page;
}

/* the line above the status line: one cell per sample key for the current page.
 * A lit (reverse video) cell is playing right now; colour is the state: red
 * muted, green soloed, grey silenced because something else is soloed. */
static void print_samples_line(void)
{
    int kind = view_kind();
    int n = view_count(kind);
    int pages;
    int page = current_page(&pages);
    double t = audible_time();

    printf("\r\033[K%-12s", kind == SAMPLES_KIND_CHANNEL ? "Channels:" : "Samples:");
    for (int k = 0; k < SAMPLES_PER_PAGE; k++) {
        int idx = page * SAMPLES_PER_PAGE + k;
        char key = mute_keys[k];
        if (idx >= n) {
            printf("  ");
            continue;
        }
        printf("\033[%sm%c\033[0m ", group_style(kind, idx, t), key);
    }
    printf("  [ ] %d/%d  %s[v] details\033[0m  %s[c] channels\033[0m",
           page + 1, pages, show_details ? "\033[7m" : "",
           !channels_available() ? "\033[2m"
           : kind == SAMPLES_KIND_CHANNEL ? "\033[7m" : "");
}

/* lines in the live block (samples line, status line, details table) as last
 * drawn; the cursor rests at the end of its last line. 0 = draw it from the
 * current line, below the track info. */
static int block_lines = 0;

static const char *note_name(int n, char *buf)
{
    static const char *names[12] = { "C", "C#", "D", "D#", "E", "F",
                                     "F#", "G", "G#", "A", "A#", "B" };
    sprintf(buf, "%s%d", names[n % 12], n / 12 - 1);
    return buf;
}

/* one row per channel, under a header; returns lines */
static int print_channel_details(void)
{
    double t = audible_time();
    int lines = 1;
    char nb[8];

    printf("\n\r\033[K\033[2m%-5s%-9s%-8s%-7s%s\033[0m",
           "key", "channel", "notes", "last", "samples");
    for (int ch = 0; ch < SAMPLES_CHANNELS; ch++) {
        channel_info_t ci;
        if (!channel_info(ch, &ci))
            break;
        char used[96] = "";
        int len = 0;
        for (int k = 0; k < ci.nsamples && len < (int)sizeof(used) - 8; k++)
            len += sprintf(used + len, "%s%d", k ? "," : "", ci.samples[k] + 1);
        printf("\n\r\033[K  \033[%sm%c\033[0m  %-9d%-8u%-7s%s",
               group_style(SAMPLES_KIND_CHANNEL, ch, t), mute_keys[ch], ch + 1,
               ci.notes, ci.last_key >= 0 ? note_name(ci.last_key, nb) : "-", used);
        lines++;
    }
    return lines;
}

/* one row per sample on the current page, under a header; returns lines */
static int print_details(void)
{
    if (view_kind() == SAMPLES_KIND_CHANNEL)
        return print_channel_details();
    int n = samples_count();
    int page = current_page(NULL);
    double t = audible_time();
    int lines = 1;

    printf("\n\r\033[K\033[2m%-5s%-10s%-8s%-15s%-11s%-6s%s\033[0m",
           "key", "start", "bytes", "loop (frames)", "notes", "base", "played");
    for (int k = 0; k < SAMPLES_PER_PAGE; k++) {
        int idx = page * SAMPLES_PER_PAGE + k;
        sample_info_t si;
        if (idx >= n || !samples_info(idx, &si))
            break;
        char start[16], loop[24] = "-", range[16] = "-", base[8] = "-", a[8], b[8];
        if (si.key & SAMPLES_KEY_RDRAM)
            sprintf(start, "ram:%06x", si.key & 0xFFFFFF);
        else
            sprintf(start, "%06x", si.key);
        char bytes[12] = "-";
        if (si.has_bank) {
            sprintf(bytes, "%x", si.len);
            if (si.loops) {
                if (si.loop_count < 0)
                    sprintf(loop, "%u-%u", si.loop_start, si.loop_end);
                else
                    sprintf(loop, "%u-%u x%d", si.loop_start, si.loop_end, si.loop_count);
            }
            sprintf(range, "%s..%s", note_name(si.key_min, a), note_name(si.key_max, b));
            note_name(si.key_base, base);
        }
        printf("\n\r\033[K  \033[%sm%c\033[0m  %-10s%-8s%-15s%-11s%-6s%u",
               group_style(SAMPLES_KIND_SAMPLE, idx, t), mute_keys[k], start, bytes, loop, range,
               base, si.notes);
        lines++;
    }
    return lines;
}

/* repaint the live block: samples line, status line and, if shown, the
 * details table; the cursor rests at the end of the block */
static void print_status(void)
{
    if (!isatty(STDOUT_FILENO)) return;
    if (block_lines > 1)
        printf("\033[%dF", block_lines - 1);
    print_samples_line();
    printf("\n");
    uint32_t cur_ms = (uint32_t)play_time;
    const char *hint = "[space] pause  [n] next  [b] back  [f] forever  [x] exit";
    const char *mark = paused ? "  [PAUSED]" : "";
    if (track_time >> (sizeof(uint32_t)*8 - 1)) {
        printf("\r\033[K%s    %u:%02u / Forever%s",
            hint, cur_ms / 60000, (cur_ms / 1000) % 60, mark);
    } else {
        uint32_t tot_ms = track_time;
        printf("\r\033[K%s    %u:%02u / %u:%02u%s",
            hint, cur_ms / 60000, (cur_ms / 1000) % 60,
            tot_ms / 60000, (tot_ms / 1000) % 60, mark);
    }
    int lines = 2;
    if (show_details)
        lines += print_details();
    printf("\033[J");             /* clear what a taller block left below */
    block_lines = lines;
    fflush(stdout);
}

/* number of lines in the track-info block printed by print_track_info() */
#define TRACK_INFO_LINES 6

/* (re)print the full track-info block followed by the status line, at the
 * current cursor position. Used on first display and to restore the display
 * after the terminal scrolled (e.g. returning from Ctrl-Z). */
static void print_track_info(void)
{
    if (!isatty(STDOUT_FILENO)) return;
    /* clear the current line first: on resume a status-line repaint may have
     * raced ahead of us onto this line; start the block cleanly over it. */
    printf("\r\033[K");
    printf("%-12s%s\033[K\n", "Game:", game);
    printf("%-12s%s\033[K\n", "Title:", title);
    printf("%-12s%s\033[K\n", "Artist:", artist);
    printf("%-12s%s\033[K\n", "Genre:", genre);
    printf("%-12s%s\033[K\n", "Copyright:", copyright);
    printf("%-12s%s\033[K\n", "Year:", year);
    block_lines = 0;             /* the live block starts on this line */
    print_status();
}

static struct termios orig_termios;
static struct termios raw_termios;
static bool raw_mode_active = false;
static bool raw_mode_wanted = false;

/* re-apply the raw terminal settings captured by enable_raw_mode().
 * async-signal-safe: only calls tcsetattr. */
/* The cursor is hidden while we own the terminal (it would flicker through
 * the live block on every redraw) and shown again whenever raw mode is left:
 * on exit, Ctrl-Z and the emergency exit in sig(). Only write() is used, so
 * this is async-signal-safe. */
static volatile sig_atomic_t cursor_hidden = 0;

static void hide_cursor(void)
{
    if (!isatty(STDOUT_FILENO)) return;
    (void)write(STDOUT_FILENO, "\033[?25l", 6);
    cursor_hidden = 1;
}

static void show_cursor(void)
{
    if (!cursor_hidden) return;
    (void)write(STDOUT_FILENO, "\033[?25h", 6);
    cursor_hidden = 0;
}

static void apply_raw_mode(void)
{
    if (!raw_mode_wanted) return;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw_termios);
    raw_mode_active = true;
    hide_cursor();
}

static void disable_raw_mode(void)
{
    if (raw_mode_active) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios);
        raw_mode_active = false;
    }
    show_cursor();
}

static void enable_raw_mode(void)
{
    if (!isatty(STDIN_FILENO)) return;
    tcgetattr(STDIN_FILENO, &orig_termios);
    atexit(disable_raw_mode);
    raw_termios = orig_termios;
    raw_termios.c_lflag &= ~(ECHO | ICANON);
    raw_termios.c_cc[VMIN] = 1;
    raw_termios.c_cc[VTIME] = 0;
    raw_mode_wanted = true;
    apply_raw_mode();
}

static void *key_reader(void *arg)
{
    (void)arg;
    char c;
    for (;;) {
        ssize_t r = read(STDIN_FILENO, &c, 1);
        if (r != 1) {
            /* A blocking read() is interrupted (EINTR) when the process is
             * suspended (Ctrl-Z) and resumed; just retry instead of letting
             * the thread die, which would kill keyboard controls for good. */
            if (r < 0 && (errno == EINTR || errno == EAGAIN))
                continue;
            break; /* real EOF or error */
        }
        const char *m = c ? strchr(mute_keys, c) : NULL;
        const char *so = c ? strchr(solo_keys, c) : NULL;
        if (m || so) {
            int idx = current_page(NULL) * SAMPLES_PER_PAGE +
                      (int)(m ? m - mute_keys : so - solo_keys);
            if (m) group_mute(view_kind(), idx);
            else   group_solo(view_kind(), idx);
            pthread_mutex_lock(&term_mutex);
            if (display_ready) print_status();
            pthread_mutex_unlock(&term_mutex);
            continue;
        }
        switch (c) {
        case 'n': case 'N':
            paused = 0;          /* a skip resumes playback */
            StopEmulation();
            break;
        case 'b': case 'B':
            paused = 0;          /* a skip resumes playback */
            go_prev = true;
            StopEmulation();
            break;
        case 'f': case 'F':
            playForever = !playForever;
            if (playForever) {
                saved_track_time = track_time & 0x7FFFFFFF;
                track_time |= 1u << (sizeof(uint32_t)*8 - 1);
            } else {
                track_time = saved_track_time;
            }
            pthread_mutex_lock(&term_mutex);
            if (display_ready) print_status();
            pthread_mutex_unlock(&term_mutex);
            break;
        case 'c': case 'C':
            mute_kind = (mute_kind == SAMPLES_KIND_CHANNEL)
                        ? SAMPLES_KIND_SAMPLE : SAMPLES_KIND_CHANNEL;
            sample_page = 0;
            pthread_mutex_lock(&term_mutex);
            if (display_ready) print_status();
            pthread_mutex_unlock(&term_mutex);
            break;
        case 'v': case 'V':
            show_details = !show_details;
            pthread_mutex_lock(&term_mutex);
            if (display_ready) print_status();
            pthread_mutex_unlock(&term_mutex);
            break;
        case ' ':
            paused = !paused;
            pthread_mutex_lock(&term_mutex);
            if (display_ready) print_status();
            pthread_mutex_unlock(&term_mutex);
            break;
        case 'x': case 'X':
            quit_all = true;
            StopEmulation();
            break;
        case '[': case ']':
        {
            int pages;
            int page = current_page(&pages);
            page += (c == ']') ? 1 : -1;
            if (page >= 0 && page < pages) sample_page = page;
            pthread_mutex_lock(&term_mutex);
            if (display_ready) print_status();
            pthread_mutex_unlock(&term_mutex);
            break;
        }
        }
    }
    return NULL;
}

static void *status_thread(void *arg)
{
    (void)arg;
    while (!quit_all) {
        pthread_mutex_lock(&term_mutex);
        if (display_ready) {
            if (redraw_all) {
                redraw_all = false;
                print_track_info();
            } else {
                print_status();
            }
        }
        pthread_mutex_unlock(&term_mutex);
        usleep(50000);
    }
    return NULL;
}

/* the signal that asked us to quit; main() re-raises it after cleaning up so
 * the parent sees we were killed by it (a shell loop stops on Ctrl-C, `&&`
 * chains do not continue) rather than a normal exit */
static volatile sig_atomic_t exit_signal = 0;

void sig(int signo)
{
    switch(signo)
    {
    case SIGUSR1:
        play_time = track_time;
        break;
    case SIGINT:
    case SIGTERM:
    case SIGHUP:
    {
        /* First signal: request a clean shutdown. Stopping the CPU unwinds
         * usf_play() (AddBuffer's pause and queue waits both check
         * cpu_running) and quit_all ends the playlist loop, so main() closes
         * the audio device and restores the terminal in normal context.
         * A second signal means that is stuck: restore the terminal (tcsetattr
         * is async-signal-safe) and exit immediately. */
        static volatile sig_atomic_t quitting = 0;
        if (quitting) {
            if (raw_mode_active)
                tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios);
            show_cursor();
            _exit(128 + signo);
        }
        quitting = 1;
        exit_signal = signo;
        quit_all = true;
        StopEmulation();
        break;
    }
    }
}

/* Dedicated thread that handles Ctrl-Z (SIGTSTP) via sigwait so the work runs
 * in normal context, not a signal handler. That lets us safely close the audio
 * device before freezing: once the process is stopped the macOS audio HAL is
 * no longer serviced and loops its last ring buffer, so we must stop the device
 * (not merely drain it) to get clean silence. We then self-suspend with
 * SIGSTOP and, on resume, reopen the device and restore the terminal. */
static void *suspend_thread(void *arg)
{
    (void)arg;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGTSTP);

    for (;;)
    {
        int s;
        if (sigwait(&set, &s) != 0)
            continue;

        /* pause the emulation thread and wait for it to park outside ao_play
         * so closing the device can't race an in-flight write (bounded wait) */
        int prev_paused = paused;
        paused = 1;
        for (int i = 0; i < 200 && !audio_parked; i++)
            usleep(1000);

        StopPlaybackDevice();

        pthread_mutex_lock(&term_mutex);
        bool was_active = raw_mode_active;
        disable_raw_mode();
        if (was_active)
            (void)write(STDOUT_FILENO, "\r\n", 2);
        block_lines = 0;
        pthread_mutex_unlock(&term_mutex);

        self_suspending = 1;       /* tell cont_handler we own this resume */
        raise(SIGSTOP);            /* actually suspend until 'fg' */

        /* resumed */
        StartPlaybackDevice();
        pthread_mutex_lock(&term_mutex);
        if (was_active)
            apply_raw_mode();
        if (display_ready)
            print_track_info();    /* redraw now, don't wait for the status poll */
        pthread_mutex_unlock(&term_mutex);
        paused = prev_paused;      /* keep playing unless paused before suspend */
    }
    return NULL;
}

/* Resume from an external stop (e.g. kill -STOP): re-enter raw mode and redraw.
 * The Ctrl-Z path handles its own resume inside suspend_thread. */
void cont_handler(int signo)
{
    (void)signo;
    apply_raw_mode();
    if (self_suspending) {
        /* Ctrl-Z resume: suspend_thread redraws directly, don't double it */
        self_suspending = 0;
        return;
    }
    redraw_all = true;
}

void InitSigHandler(void)
{
    sigset_t blockset;
    sigemptyset(&blockset);
    sigaddset(&blockset, SIGUSR1);
    sigaddset(&blockset, SIGINT);
    sigaddset(&blockset, SIGTERM);
    sigaddset(&blockset, SIGHUP);
    sigprocmask(SIG_UNBLOCK, &blockset, NULL);

    sigset_t sset;
    sigemptyset(&sset);
    sigaddset(&sset, SIGUSR1);
    sigaddset(&sset, SIGINT);
    sigaddset(&sset, SIGTERM);
    sigaddset(&sset, SIGHUP);

    struct sigaction act;
    memset(&act, 0, sizeof(act));
    act.sa_mask = sset;
    act.sa_flags = 0;
    act.sa_handler = sig;

    if(sigaction(SIGUSR1, &act, NULL))
    {
        printf("error setting up exception handler\n");
    }
    if(sigaction(SIGINT, &act, NULL) ||
       sigaction(SIGTERM, &act, NULL) ||
       sigaction(SIGHUP, &act, NULL))
    {
        printf("error setting up exception handler\n");
    }

    /* Block SIGTSTP process-wide so Ctrl-Z does not stop us asynchronously;
     * suspend_thread consumes it via sigwait and suspends cleanly. Setting the
     * mask here (before the worker threads are created) means they inherit it. */
    sigset_t tstpset;
    sigemptyset(&tstpset);
    sigaddset(&tstpset, SIGTSTP);
    pthread_sigmask(SIG_BLOCK, &tstpset, NULL);

    /* Resume (fg) handling so raw mode is re-entered on resume from an external
     * stop. SA_RESTART keeps the blocked read() in key_reader alive instead of
     * returning EINTR. */
    struct sigaction job;
    sigemptyset(&job.sa_mask);
    job.sa_flags = SA_RESTART;

    job.sa_handler = cont_handler;
    if(sigaction(SIGCONT, &job, NULL))
    {
        printf("error setting up resume handler\n");
    }
}

void formatOutFileName(char* path, const char *const format)
{
    path = dirname(path);
    strcat(path, "/");
    size_t lendir = strlen(path);

    strcat(path, format);

    unsigned short i;
    for(i = 0; wildcards[i].replacement!=NULL; i++)
    {
        // find placeholder
        char * pch = strstr(path+lendir, wildcards[i].wildcard);
        if(pch)
        {
            size_t lenrepl = strlen(wildcards[i].replacement);
            size_t lenwildc= strlen(wildcards[i].wildcard);

            // backup of everything that follows the wildcard
            char buf[PATH_MAX];
            memset(buf, '\0', PATH_MAX);
            strcpy(buf, pch+lenwildc);

            // write the replacement for the current wildcard to the path
            strncpy(pch, wildcards[i].replacement, lenrepl);

            // clear everything after the replacement
            char * h=pch+lenrepl;
            h-=1;
            while(h++ < path + PATH_MAX+1)
            {
                *h='\0';
            }

            // append the backup the path
            strcat(pch,buf);
        }
    }
}

static const struct option long_options[] =
{
    /* These options set a flag. */
//#ifdef FLAC_SUPPORT
    {"flac",            no_argument, (int*)&useFlac, 1}, // set useFlac to 1 if flac specified
//#endif
    /* These options don’t set a flag.
       We distinguish them by their indices. */
    {"fade-type",       required_argument, NULL, 'f'},
    {"play-time",       required_argument, NULL, 0},
    {"fade-time",       required_argument, NULL, 0},

    {"round-frequency", no_argument,       NULL, 'r'},
    {"export-file",     no_argument,       NULL, 'x'},
    {"mute",            required_argument, NULL, 'm'},
    {"mute-channels",   required_argument, NULL, 'M'},
    {"interpreter",     no_argument,       NULL, 'i'},
    {"forever",         no_argument,       NULL, 'e'},
    {"double",          no_argument,       NULL, 'd'},
    {"loop",            no_argument,       NULL, 'L'},
    {"help",            no_argument,       NULL, 'h'},
    {0, 0, 0, 0}
};

void usage(char progName[])
{
    printf("Usage: %s [OPTIONS] filename...\n",progName);
    printf("\tfilename: one or more USF or miniUSF files\n");
#ifdef PLAYBACK_SUPPORT
    printf("\tBy default the files are played back; with --export-file they are written to filename.au instead\n\n");
#else
    printf("\tThe output is written to filename.au\n\n");
#endif

    printf("\tOptions:\n");
    printf("\t-x\t--export-file\t\t write to a file instead of playing back (as fast as possible)\n");
    printf("\t-o NAME\t\t\t\t output filename for --export-file; you may use placeholders (e.g. \"%%game%% - %%title%%\", available placeholders listed below)\n");
    printf("\t-m LIST\t--mute LIST\t\t mute samples by number, e.g. 1,3,5-7 (numbers as shown while playing)\n");
    printf("\t-M LIST\t--mute-channels LIST\t mute MIDI channels 1-16, e.g. 2-16 (games using libultra's sequence player)\n");
    printf("\t-r\t--round-frequency\t changes sampling rate to a more standard value, rather than the odd values that games use\n");
    printf("\t-f NUM\t--fade-type NUM\t\t NUM specifies the fade type: 1 - Linear; 2 - Logarithmic; 3 - half of sinewave; default: no fading\n");
#ifdef FLAC_SUPPORT
    printf("\t \t--flac\t\t\t output is written to FLAC file\n");
#endif // FLAC_SUPPORT
    printf("\t-e\t--forever\t\t play forever (the default when playing back; with --export-file it never ends)\n");
    printf("\t \t--play-time SEC\t\t set playing duration to SEC seconds\n");
    printf("\t \t--fade-time SEC\t\t set fading duration to SEC seconds\n");
    printf("\t-d\t--double\t\t double the playing length read from usf\n");
    printf("\t-L\t--loop\t\t\t loop the playlist\n");
    printf("\t-i\t--interpreter\t\t use interpreter, slows down emulation; use it if recompiler (default) fails\n\n");

#ifdef PLAYBACK_SUPPORT
    puts("Keys while playing: space pause, n/b next/back, f toggle forever, 1-0 and q-p mute samples, shift+key solo them, [ and ] previous/next page of samples, v details, c switch between muting samples and channels, x exit\n");
#endif

    puts("Available placeholders for output filename: (each placeholder should only appear once in your output filename)");

    unsigned short i;
    for(i=0; wildcards[i].replacement!=NULL; i++)
    {
        printf("\t%s\n",wildcards[i].wildcard);
    }
    puts("");
}

extern uint32_t CPU_Type;
extern int32_t RSP_Cpu;
int main(int argc, char** argv)
{
    if(argc<2)
    {
        usage(argv[0]);
        return 1;
    }

    InitSigHandler();

    /* getopt_long stores the option index here. */
    int option_index = 0;

    char* formatStr = NULL;
    bool doublePlayLength = false;

    int ch;
    while((ch = getopt_long(argc, argv, "o:f:m:M:rxiedLh", long_options, &option_index)) != -1)
    {
        switch (ch)
        {
        case 0:
            /* If this option set a flag, do nothing else now. */
            if (long_options[option_index].flag != 0)
            {
                break;
            }
            printf ("option %s", long_options[option_index].name);
            if (optarg)
            {
                printf (" with arg %s", optarg);
            }
            printf ("\n");
            break;

        case 'r':
            round_frequency=1;
            break;

        case 'x':
            playingback=0;
            break;

        case 'M':
            if(!channels_set_premute(optarg))
            {
                printf("Invalid --mute-channels list \"%s\" (expected e.g. 1,3,5-7)\n", optarg);
                return 1;
            }
            break;

        case 'm':
            if(!samples_set_premute(optarg))
            {
                printf("Invalid --mute list \"%s\" (expected e.g. 1,3,5-7)\n", optarg);
                return 1;
            }
            break;

        case 'i':
            CPU_Type = CPU_Interpreter;
            RSP_Cpu = CPU_Interpreter;
            break;

        case 'e': // play forever
            playForever = true; /* global */
            break;

        case 'd': // double length
            doublePlayLength = true;
            break;

        case 'L': // loop playlist
            loopPlaylist = true;
            break;

        case 'f':
            fade_type=atoi(optarg);
            break;

        case 'o':
            formatStr = malloc(strlen(optarg)+1);
            strcpy(formatStr, optarg);
            break;

        case 'h':
            usage(argv[0]);
            return 0;
            break;

        case '?':
            /* getopt_long already printed an error message. */
            break;

        default:
            abort();
        }
    }

    if(optind >= argc)
    {
        puts("No path was specified");
        return 1;
    }

    /* when listening, loop tracks until skipped; an export has to end */
    if(playingback)
        playForever = true;

    InitAudio();

    if(isatty(STDOUT_FILENO))
        printf("lazyusf v%s\n\n", VERSION);

    pthread_t key_tid;
    bool key_thread_running = false;
    pthread_t status_tid;
    bool status_thread_running = false;
    if(isatty(STDIN_FILENO))
    {
        enable_raw_mode();
        pthread_create(&key_tid, NULL, key_reader, NULL);
        key_thread_running = true;
        /* handles Ctrl-Z; SIGTSTP was blocked process-wide in InitSigHandler
         * so this thread can sigwait it and suspend cleanly */
        pthread_t suspend_tid;
        pthread_create(&suspend_tid, NULL, suspend_thread, NULL);
    }
    if(isatty(STDOUT_FILENO))
    {
        pthread_create(&status_tid, NULL, status_thread, NULL);
        status_thread_running = true;
    }

    int first_index = optind;
    int i = optind;
    bool first_track = true;
    while(i < argc && !quit_all)
    {
        go_prev = false;

        if(!realpath(argv[i], filename))
        {
            printf("Failed to get the full path of \"%s\". Does it exist?\n", argv[i]);
            i++;
            continue;
        }

        if(usf_init(filename))
        {
            sample_page = 0;
            saved_track_time = track_time;
            if(playForever)
                track_time |= 1u << (sizeof(uint32_t)*8 - 1);
            pthread_mutex_lock(&term_mutex);
            /* back up over the live block and track info to redraw them */
            if(!first_track && isatty(STDOUT_FILENO))
                printf("\033[%dF", block_lines - 1 + TRACK_INFO_LINES);
            first_track = false;

            display_ready = true;
            print_track_info();
            pthread_mutex_unlock(&term_mutex);

            if(doublePlayLength)
            {
                track_time *= 2;
            }

            if(formatStr)
            {
                formatOutFileName(filename, formatStr);
            }

            if(useFlac)
            {
                strcat(filename,".flac");
            }
            else
            {
                strcat(filename,".au");
            }

            if(!usf_play())
            {
                printf("An Error occured while play.\n");
            }
        }
        else
        {
            printf("An Error occured while init.\n");
        }

        if(go_prev && i > first_index)
            i--;
        else if(++i >= argc && loopPlaylist)
            i = first_index;
    }

    if(status_thread_running)
    {
        pthread_cancel(status_tid);
        pthread_join(status_tid, NULL);
        if(isatty(STDOUT_FILENO)) printf("\n");
    }

    if(key_thread_running)
    {
        pthread_cancel(key_tid);
        pthread_join(key_tid, NULL);
        disable_raw_mode();
    }

    DoneAudio();
    free(formatStr);

    if(exit_signal)
    {
        fflush(stdout);
        signal(exit_signal, SIG_DFL);
        raise(exit_signal);
    }

    return 0;
}
