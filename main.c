/*
 * Mp3PlayerStable - original MP3 background player plugin for PSP (kernel mode)
 *
 * Design goals: stability first, tiny memory footprint, 1000+ tracks.
 *  - No syscall hooks (no display/audio/ctrl patching) -> far fewer ways to crash games
 *  - All memory is static (inside the plugin's own kernel-partition image); nothing is
 *    taken from the game's user memory, no malloc at runtime
 *  - Software MP3 decoder (minimp3, CC0) -> no dependency on avcodec/audiocodec/EDRAM
 *  - Audio through the single SRC channel; released on pause/suspend and retried if busy
 *  - Track list kept as a compact string pool (up to MAX_TRACKS), scanned lazily
 *  - Overlay is optional, drawn only into a validated framebuffer
 */
#include <pspkernel.h>
#include <pspctrl.h>
#include <pspdisplay.h>
#include <pspaudio.h>
#include <psppower.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_STDIO
#include "minimp3.h"

/* ---- minimal libc replacements (kernel mode has no full libc) ---- */
#undef toupper
#define strcasecmp my_strcasecmp
#define atoi my_atoi
#define toupper my_toupper
#define vsnprintf my_vsnprintf
#define qsort my_qsort

static int my_strcasecmp(const char *a, const char *b)
{
    for (;;) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb) return (int)ca - (int)cb;
        if (ca == 0) return 0;
    }
}

static int my_atoi(const char *s)
{
    int v = 0, neg = 0;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (*s == '-') { neg = 1; s++; }
    else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); s++; }
    return neg ? -v : v;
}

static int my_toupper(int c)
{
    if (c >= 'a' && c <= 'z') return c - 32;
    return c;
}

static int my_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
    size_t pos = 0;
    if (size == 0) return 0;
    while (*fmt && pos + 1 < size) {
        if (*fmt != '%') {
            buf[pos++] = *fmt++;
            continue;
        }
        fmt++;
        int pad = 0, zero = 0;
        if (*fmt == '0') { zero = 1; fmt++; }
        while (*fmt >= '0' && *fmt <= '9') { pad = pad * 10 + (*fmt - '0'); fmt++; }
        if (*fmt == 's') {
            const char *str = va_arg(ap, const char *);
            if (!str) str = "(null)";
            while (*str && pos + 1 < size) buf[pos++] = *str++;
        } else if (*fmt == 'd' || *fmt == 'i') {
            int v = va_arg(ap, int);
            char tmp[16];
            int ti = 0, neg = 0;
            unsigned u;
            if (v < 0) { neg = 1; u = (unsigned)(-v); } else u = (unsigned)v;
            if (u == 0) tmp[ti++] = '0';
            while (u) { tmp[ti++] = '0' + (u % 10); u /= 10; }
            int len = ti + neg;
            int p = pad > len ? pad - len : 0;
            while (p-- > 0 && pos + 1 < size) buf[pos++] = zero ? '0' : ' ';
            if (neg && pos + 1 < size) buf[pos++] = '-';
            while (ti > 0 && pos + 1 < size) buf[pos++] = tmp[--ti];
        } else if (*fmt == 'u') {
            unsigned u = va_arg(ap, unsigned);
            char tmp[16];
            int ti = 0;
            if (u == 0) tmp[ti++] = '0';
            while (u) { tmp[ti++] = '0' + (u % 10); u /= 10; }
            int len = ti;
            int p = pad > len ? pad - len : 0;
            while (p-- > 0 && pos + 1 < size) buf[pos++] = zero ? '0' : ' ';
            while (ti > 0 && pos + 1 < size) buf[pos++] = tmp[--ti];
        } else if (*fmt == 'x' || *fmt == 'X') {
            unsigned u = va_arg(ap, unsigned);
            const char *hex = (*fmt == 'X') ? "0123456789ABCDEF" : "0123456789abcdef";
            char tmp[16];
            int ti = 0;
            if (u == 0) tmp[ti++] = '0';
            while (u) { tmp[ti++] = hex[u & 15]; u >>= 4; }
            int len = ti;
            int p = pad > len ? pad - len : 0;
            while (p-- > 0 && pos + 1 < size) buf[pos++] = zero ? '0' : ' ';
            while (ti > 0 && pos + 1 < size) buf[pos++] = tmp[--ti];
        } else if (*fmt == '%') {
            if (pos + 1 < size) buf[pos++] = '%';
        } else {
            if (pos + 1 < size) buf[pos++] = '%';
            if (*fmt && pos + 1 < size) buf[pos++] = *fmt;
        }
        fmt++;
    }
    buf[pos] = '\0';
    return (int)pos;
}

static void my_qsort_swap(char *a, char *b, size_t size, char *tmp)
{
    memcpy(tmp, a, size);
    memcpy(a, b, size);
    memcpy(b, tmp, size);
}

static void my_qsort_rec(char *b, size_t lo, size_t hi, size_t size,
                         int (*cmp)(const void*, const void*), char *tmp)
{
    size_t i, j, mid, pivot;
    if (lo >= hi) return;
    mid = lo + (hi - lo) / 2;
    my_qsort_swap(b + mid * size, b + hi * size, size, tmp);
    i = lo;
    for (j = lo; j < hi; j++) {
        if (cmp(b + j * size, b + hi * size) <= 0) {
            my_qsort_swap(b + i * size, b + j * size, size, tmp);
            i++;
        }
    }
    my_qsort_swap(b + i * size, b + hi * size, size, tmp);
    pivot = i;
    if (pivot > lo) my_qsort_rec(b, lo, pivot - 1, size, cmp, tmp);
    my_qsort_rec(b, pivot + 1, hi, size, cmp, tmp);
}

static void my_qsort(void *base, size_t nmemb, size_t size, int (*cmp)(const void*, const void*))
{
    char tmp[256];
    if (nmemb < 2 || size == 0 || size > sizeof(tmp)) return;
    my_qsort_rec((char *)base, 0, nmemb - 1, size, cmp, tmp);
}

PSP_MODULE_INFO("Mp3PlayerStable", PSP_MODULE_KERNEL, 1, 0);
PSP_NO_CREATE_MAIN_THREAD();

#define CFG_PATH     "ms0:/seplugins/mp3play.ini"
#define LOG_PATH     "ms0:/seplugins/mp3play_log.txt"
#define STATE_PATH   "ms0:/seplugins/mp3play_state.ini"

#define MAX_TRACKS   2048            /* raise together with POOL_SIZE if needed */
#define POOL_SIZE    (64 * 1024)     /* bytes of relative file paths            */
#define PATH_LEN     256
#define REL_MAX      120             /* longest relative path we accept         */
#define MAX_DEPTH    6
#define IN_BUF       32768
#define REFILL_AT    16384
/* SRC channel accepts 17..4111 samples, aligned to 64.  4096 gives ~93 ms at
 * 44.1 kHz, which is enough headroom to absorb a Memory Stick read without
 * underrunning the hardware buffer. */
#define OUT_SAMPLES  4096            /* multiple of 64, as SRC channel needs    */

/* -------- small on-screen caption -------- */
#define CAPT_CHARS   32              /* characters drawn in one line            */
#define CAPT_X       4               /* text origin                             */
#define CAPT_Y       2
#define CAPT_CW      6               /* cell width (5 px glyph + 1 px gap)      */
#define CAPT_FBS     2               /* framebuffers kept painted               */
#define CAPT_MAXAGE  4000            /* repaint a buffer at least this often    */
#define CAPT_SEEN    100000          /* forget a buffer not shown for this long */
#define CAPT_POLL_US 1000            /* caption verification interval (us)      */
#define CAPT_PROBES  3               /* pixels remembered for the check         */
#define FB_HEIGHT    272             /* PSP screen height                       */
#define STAT_MS      1500            /* how long a status message stays up (ms) */

enum { MODE_NORMAL = 0, MODE_LOOP, MODE_SHUFFLE };
enum { ST_STOP = 0, ST_PLAY, ST_PAUSE };
enum { EV_PP = 1, EV_NEXT = 2, EV_PREV = 4 };

/* ------------------------------------------------------------------ config */
typedef struct {
    char dir[128];
    u32  b_play, b_next, b_prev, b_vup, b_vdown, b_mode, b_show, b_hold;
    int  volume, mode, autostart, prio, overlay_sec, log;
    int  remember_mode, resume_last, stop_at_end;
} Cfg;

static Cfg cfg;

static const struct { const char *n; u32 m; } BTN[] = {
    {"SELECT", PSP_CTRL_SELECT}, {"START", PSP_CTRL_START},
    {"UP", PSP_CTRL_UP}, {"RIGHT", PSP_CTRL_RIGHT},
    {"DOWN", PSP_CTRL_DOWN}, {"LEFT", PSP_CTRL_LEFT},
    {"L_TRI", PSP_CTRL_LTRIGGER}, {"R_TRI", PSP_CTRL_RTRIGGER},
    {"TRIANGLE", PSP_CTRL_TRIANGLE}, {"CIRCLE", PSP_CTRL_CIRCLE},
    {"CROSS", PSP_CTRL_CROSS}, {"SQUARE", PSP_CTRL_SQUARE},
    {"HOME", PSP_CTRL_HOME}, {"HOLD", PSP_CTRL_HOLD},
    {"NOTE", PSP_CTRL_NOTE}, {"SCREEN", PSP_CTRL_SCREEN},
    {"VOLUP", PSP_CTRL_VOLUP}, {"VOLDOWN", PSP_CTRL_VOLDOWN},
};

static void cfg_defaults(void)
{
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.dir, "ms0:/MUSIC");
    cfg.b_play  = PSP_CTRL_NOTE | PSP_CTRL_CIRCLE;
    cfg.b_next  = PSP_CTRL_NOTE | PSP_CTRL_RTRIGGER;
    cfg.b_prev  = PSP_CTRL_NOTE | PSP_CTRL_LTRIGGER;
    cfg.b_vup   = PSP_CTRL_NOTE | PSP_CTRL_UP;
    cfg.b_vdown = PSP_CTRL_NOTE | PSP_CTRL_DOWN;
    cfg.b_mode  = PSP_CTRL_NOTE | PSP_CTRL_SQUARE;
    cfg.b_show  = PSP_CTRL_NOTE | PSP_CTRL_TRIANGLE;
    cfg.b_hold  = PSP_CTRL_NOTE | PSP_CTRL_SELECT;
    cfg.volume = 60;
    cfg.mode = MODE_NORMAL;
    cfg.autostart = 0;
    cfg.prio = 0x18;
    cfg.overlay_sec = 3;
    cfg.log = 0;
    cfg.remember_mode = 1;
    cfg.resume_last = 1;
    cfg.stop_at_end = 1;
}

static u32 parse_buttons(const char *s)
{
    u32 m = 0;
    char tok[16];
    int n = 0;
    for (;; s++) {
        char c = *s;
        if (c == '+' || c == ',' || c == ' ' || c == '\r' || c == '\n' || c == 0) {
            if (n) {
                u32 v = 0;
                unsigned i;
                tok[n] = 0;
                for (i = 0; i < sizeof(BTN) / sizeof(BTN[0]); i++)
                    if (!strcasecmp(tok, BTN[i].n)) v = BTN[i].m;
                if (!v) return 0;          /* unknown name -> invalid */
                m |= v;
                n = 0;
            }
            if (c == 0) break;
        } else if (n < 15) {
            tok[n++] = c;
        }
    }
    return m;
}

static char *trim(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t') s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    return s;
}

static void parse_line(char *line)
{
    char *eq, *k, *v;
    u32 b;
    line = trim(line);
    if (!*line || *line == '#' || *line == ';') return;
    eq = strchr(line, '=');
    if (!eq) return;
    *eq = 0;
    k = trim(line);
    v = trim(eq + 1);

    if (!strcasecmp(k, "MP3DIRPATH")) {
        int l;
        strncpy(cfg.dir, v, sizeof(cfg.dir) - 1);
        cfg.dir[sizeof(cfg.dir) - 1] = 0;
        l = strlen(cfg.dir);
        while (l > 0 && cfg.dir[l - 1] == '/') cfg.dir[--l] = 0;
    }
    else if (!strcasecmp(k, "PLAY_STOP_BUTTONS")) { if ((b = parse_buttons(v))) cfg.b_play = b; }
    else if (!strcasecmp(k, "NEXT_BUTTONS"))      { if ((b = parse_buttons(v))) cfg.b_next = b; }
    else if (!strcasecmp(k, "PREV_BUTTONS"))      { if ((b = parse_buttons(v))) cfg.b_prev = b; }
    else if (!strcasecmp(k, "UP_BUTTONS"))        { if ((b = parse_buttons(v))) cfg.b_vup = b; }
    else if (!strcasecmp(k, "DOWN_BUTTONS"))      { if ((b = parse_buttons(v))) cfg.b_vdown = b; }
    else if (!strcasecmp(k, "MODE_BUTTONS"))      { if ((b = parse_buttons(v))) cfg.b_mode = b; }
    else if (!strcasecmp(k, "SHOW_BUTTONS"))      { if ((b = parse_buttons(v))) cfg.b_show = b; }
    else if (!strcasecmp(k, "HOLD_BUTTONS"))      { if ((b = parse_buttons(v))) cfg.b_hold = b; }
    else if (!strcasecmp(k, "VOLUME")) {
        cfg.volume = atoi(v);
        if (cfg.volume < 0) cfg.volume = 0;
        if (cfg.volume > 100) cfg.volume = 100;
    }
    else if (!strcasecmp(k, "MODE")) {
        if (!strcasecmp(v, "LOOP")) cfg.mode = MODE_LOOP;
        /* SHUFFLE is the name shown on screen; RANDOM stays accepted so old
           ini files keep working after the rename. */
        else if (!strcasecmp(v, "SHUFFLE") || !strcasecmp(v, "RANDOM")) cfg.mode = MODE_SHUFFLE;
        else cfg.mode = MODE_NORMAL;
    }
    else if (!strcasecmp(k, "AUTOSTART"))       cfg.autostart = atoi(v) ? 1 : 0;
    else if (!strcasecmp(k, "LOG"))             cfg.log = atoi(v) ? 1 : 0;
    else if (!strcasecmp(k, "REMEMBER_MODE"))   cfg.remember_mode = atoi(v) ? 1 : 0;
    else if (!strcasecmp(k, "RESUME_LAST"))     cfg.resume_last = atoi(v) ? 1 : 0;
    else if (!strcasecmp(k, "STOP_AT_END"))     cfg.stop_at_end = atoi(v) ? 1 : 0;
    else if (!strcasecmp(k, "OVERLAY_SECONDS")) {
        cfg.overlay_sec = atoi(v);
        if (cfg.overlay_sec < 0) cfg.overlay_sec = 0;
        if (cfg.overlay_sec > 60) cfg.overlay_sec = 60;
    }
    else if (!strcasecmp(k, "PRIORITY")) {
        int p = (int)strtol(v, NULL, 0);
        if (p >= 0x10 && p <= 0x60) cfg.prio = p;
    }
}

static void load_cfg(void)
{
    static char buf[2048];
    SceUID fd;
    int n;
    char *p;
    cfg_defaults();
    fd = sceIoOpen(CFG_PATH, PSP_O_RDONLY, 0);
    if (fd < 0) return;
    n = sceIoRead(fd, buf, sizeof(buf) - 1);
    sceIoClose(fd);
    if (n <= 0) return;
    buf[n] = 0;
    p = buf;
    while (*p) {
        char *line = p;
        while (*p && *p != '\n') p++;
        if (*p) *p++ = 0;
        parse_line(line);
    }
}

/* ----------------------------------------------------------------- globals */
static volatile int g_cfg_ready, g_exit, g_suspend, g_idle, g_locked;
static int g_state_unread;              /* saved state could not be read    */
static volatile int g_state = ST_STOP, g_mode = MODE_NORMAL, g_vol = 60;
static int  g_end_stop;                 /* stopped at the end of the list  */
static volatile u32 g_show_until;
static u32  g_capt_fb[2];               /* framebuffers kept painted           */
static u32  g_capt_t[2];                /* time each of them was painted       */
static u32  g_capt_id[2];               /* text generation painted per buffer  */
static u32  g_capt_seen[2];             /* last time each was the visible one  */
static u8   g_px[2][3], g_py[2][3];     /* white pixels kept for the check     */
static int  g_pn[2];
static char g_stat[CAPT_CHARS + 1];     /* temporary status text (VOL/MODE...) */
static volatile u32 g_stat_until;       /* status shown until this time        */
static volatile u32 g_text_id;          /* bumped when the caption text changes*/
static char g_drawn[2][CAPT_CHARS + 1]; /* text currently on each framebuffer  */
static char g_resume_rel[REL_MAX + 1];  /* track to resume on the next play    */
static char g_last_rel[REL_MAX + 1];    /* track playing when state was saved  */
static u32  g_resume_pos;               /* byte offset inside that file        */
static int  g_resume_pending;           /* seek once when that track opens     */
static u32  g_playpos;                  /* current byte offset in the file     */
static volatile int g_save_req;         /* ask the music thread to save state  */
static SceUID g_ev = -1, g_music = -1, g_ctrl = -1, g_cbthr = -1;

static char g_pool[POOL_SIZE];
static u32  g_off[MAX_TRACKS];
static u16  g_perm[MAX_TRACKS];
static int  g_count, g_pool_used;
static volatile int g_pos, g_cur;
static char g_title[48];
static SceIoDirent g_de[MAX_DEPTH + 1];
static int  g_fails;

/* Tiny state file with the volume, the mode and the last track from the
   previous session.  It is read after mp3play.ini, so a saved value wins;
   delete the file to fall back to the ini.  Any I/O error is ignored: the
   plugin still runs with the ini values if the file cannot be read or
   written. */
static int load_state(void)
{
    static char buf[256];
    SceUID fd;
    int n;
    char *p;

    fd = sceIoOpen(STATE_PATH, PSP_O_RDONLY, 0);
    if (fd < 0) {
        /* No saved state yet is normal.  Any other error means the Memory
           Stick is not answering yet (right after a VSH reset it can still be
           mounting); report it so the caller retries instead of starting with
           the ini defaults and overwriting the file. */
        return ((u32)fd == 0x80010002u);    /* PSP ENOENT */
    }
    n = sceIoRead(fd, buf, sizeof(buf) - 1);
    sceIoClose(fd);
    if (n <= 0) return 1;
    buf[n] = 0;

    p = buf;
    while (*p) {
        char *line = p;
        while (*p && *p != '\n') p++;
        if (*p) *p++ = 0;
        if (line[0] && line[strlen(line) - 1] == '\r')
            line[strlen(line) - 1] = 0;

        if (!strncmp(line, "VOL=", 4)) {
            int v = atoi(line + 4);
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            cfg.volume = v;             /* last volume wins over VOLUME= */
        } else if (!strncmp(line, "MODE=", 5) && cfg.remember_mode) {
            const char *v = line + 5;
            if (!strcasecmp(v, "LOOP")) cfg.mode = MODE_LOOP;
            else if (!strcasecmp(v, "SHUFFLE") || !strcasecmp(v, "RANDOM")) cfg.mode = MODE_SHUFFLE;
            else if (!strcasecmp(v, "NORMAL")) cfg.mode = MODE_NORMAL;
        } else if (cfg.resume_last && !strncmp(line, "TRACK=", 6)) {
            strncpy(g_resume_rel, line + 6, REL_MAX);
            g_resume_rel[REL_MAX] = 0;
        } else if (cfg.resume_last && !strncmp(line, "POS=", 4)) {
            g_resume_pos = (u32)strtol(line + 4, NULL, 10);
        }
    }
    return 1;
}

static void logmsg(const char *fmt, ...)
{
    char b[128];
    va_list ap;
    SceUID fd;
    if (!cfg.log) return;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    fd = sceIoOpen(LOG_PATH, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, b, strlen(b));
        sceIoWrite(fd, "\n", 1);
        sceIoClose(fd);
    }
}

static void show_overlay(void)
{
    if (cfg.overlay_sec > 0)
        g_show_until = sceKernelGetSystemTimeLow() + (u32)cfg.overlay_sec * 1000000u;
}

/* Temporary one-line status (volume, mode, play/pause, lock).  It replaces
   the title for STAT_MS, then the title comes back on its own.  Static buffer,
   no allocation: a status must never cost RAM or make the plugin lag. */
static void set_status(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_stat, sizeof(g_stat), fmt, ap);
    va_end(ap);
    g_stat_until = sceKernelGetSystemTimeLow() + (u32)STAT_MS * 1000u;
    g_text_id++;
    show_overlay();
}

/* Drop any status text and go back to the song title immediately. */
static void show_title(void)
{
    g_stat_until = 0;
    g_text_id++;
    show_overlay();
}

/* ------------------------------------------------------------ track list */
static int has_mp3_ext(const char *n)
{
    int l = strlen(n);
    return l > 4 && !strcasecmp(n + l - 4, ".mp3");
}

static void add_track(const char *rel)
{
    int l = strlen(rel) + 1;
    if (g_count >= MAX_TRACKS || g_pool_used + l > POOL_SIZE || l > REL_MAX) return;
    memcpy(g_pool + g_pool_used, rel, l);
    g_off[g_count++] = g_pool_used;
    g_pool_used += l;
}

static void scan_dir(const char *rel, int depth)
{
    char path[PATH_LEN];
    char child[PATH_LEN];
    SceIoDirent *e = &g_de[depth];
    SceUID d;

    if (rel[0]) snprintf(path, sizeof(path), "%s/%s", cfg.dir, rel);
    else        snprintf(path, sizeof(path), "%s", cfg.dir);
    d = sceIoDopen(path);
    if (d < 0) return;

    while (g_count < MAX_TRACKS && !g_exit) {
        int nl, rl;
        memset(e, 0, sizeof(*e));
        if (sceIoDread(d, e) <= 0) break;
        if (e->d_name[0] == '.') continue;
        nl = strlen(e->d_name);
        rl = strlen(rel);
        if (nl + rl + 2 >= (int)sizeof(child) || nl + rl + 2 > REL_MAX) continue;
        if (rl) snprintf(child, sizeof(child), "%s/%s", rel, e->d_name);
        else    snprintf(child, sizeof(child), "%s", e->d_name);

        if (FIO_S_ISDIR(e->d_stat.st_mode)) {
            if (depth < MAX_DEPTH) scan_dir(child, depth + 1);
        } else if (has_mp3_ext(e->d_name)) {
            add_track(child);
        }
    }
    sceIoDclose(d);
}

static int cmp_off(const void *a, const void *b)
{
    return strcasecmp(g_pool + *(const u32 *)a, g_pool + *(const u32 *)b);
}

static u32 rnd_state = 2463534242u;
static u32 rnd(void)
{
    rnd_state ^= rnd_state << 13;
    rnd_state ^= rnd_state >> 17;
    rnd_state ^= rnd_state << 5;
    return rnd_state;
}

static void init_identity(void)
{
    int i;
    for (i = 0; i < g_count; i++) g_perm[i] = (u16)i;
}

static void shuffle_perm(void)
{
    int i;
    for (i = g_count - 1; i > 0; i--) {
        int j = rnd() % (i + 1);
        u16 t = g_perm[i]; g_perm[i] = g_perm[j]; g_perm[j] = t;
    }
}

static void enter_random(void)
{
    int j;
    if (g_count <= 0) return;
    shuffle_perm();
    for (j = 0; j < g_count; j++) if (g_perm[j] == g_cur) break;
    if (j < g_count) { u16 t = g_perm[0]; g_perm[0] = g_perm[j]; g_perm[j] = t; }
    g_pos = 0;
}

/* Start a shuffled session on a random track.  Right after a scan the current
   track is just the first file in the folder, so enter_random() would always
   open with that one.  The saved resume point belongs to a different file, so
   it is dropped here: seeking the random track to a foreign byte offset would
   make it start in the middle of the song. */
static void start_shuffle_random(void)
{
    if (g_count <= 0) return;
    shuffle_perm();
    g_pos = 0;
    g_cur = g_perm[0];
    g_resume_pending = 0;
    g_resume_rel[0] = 0;
}

static void scan_all(void)
{
    g_count = 0;
    g_pool_used = 0;
    rnd_state ^= sceKernelGetSystemTimeLow() | 1;
    scan_dir("", 0);
    if (g_count > 1) qsort(g_off, g_count, sizeof(g_off[0]), cmp_off);
    init_identity();
    g_pos = g_cur = 0;

    /* Start on the track saved in the state file, if it is still there. */
    if (g_resume_rel[0]) {
        int i;
        for (i = 0; i < g_count; i++)
            if (!strcmp(g_pool + g_off[i], g_resume_rel)) break;
        if (i < g_count) {
            g_pos = g_cur = i;
            g_resume_pending = (g_resume_pos > 0);
        } else {
            logmsg("resume track gone: %s", g_resume_rel);
        }
        g_resume_rel[0] = 0;
    }
    logmsg("scan: %d tracks, pool %d bytes", g_count, g_pool_used);
}

static void advance(int dir)
{
    if (g_count <= 0) return;
    g_pos += dir;
    if (g_pos >= g_count) {
        g_pos = 0;
        if (g_mode == MODE_SHUFFLE) shuffle_perm();
    }
    if (g_pos < 0) g_pos = g_count - 1;
    g_cur = (g_mode == MODE_SHUFFLE) ? g_perm[g_pos] : g_pos;
}

/* ------------------------------------------------------------ player */
static struct {
    SceUID fd;
    int open, have, pos, eof;
    mp3dec_t dec;
    unsigned char buf[IN_BUF] __attribute__((aligned(64)));
    mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    int pend, pend_ch, pend_hz;
} P;

/* The SRC hardware reads the submitted buffer asynchronously, so we must
   ping-pong between two buffers: while one is playing, the decoder fills the
   other.  Writing into a single shared buffer (the old code) corrupts the
   samples that are currently being played and sounds like constant crackle. */
static short g_acc[2][OUT_SAMPLES * 2] __attribute__((aligned(64)));
static int g_accn, g_accbuf, g_audio_on, g_audio_hz;
static int g_audio_src = 1, g_audio_ch = -1, g_audio_warn;

/* Persist the volume, the mode and, when enabled, the current track and byte
   position.  Only the music thread calls this, so it never seeks the file
   while a read is in flight.  g_playpos is maintained by the decoder loop,
   which keeps this free of any extra file I/O on the audio path. */
static void save_state(void)
{
    char b[192];
    int n = 0, fd;
    const char *m;

    /* Never write before mp3play.ini and the previous state were read, and
       never write when the state file exists but could not be read: an
       instance that is unloaded straight away, or one that started while the
       Memory Stick was still busy, would otherwise replace a good saved state
       (mode, volume, track) with these defaults. */
    if (!g_cfg_ready || g_state_unread) return;

    n += snprintf(b + n, sizeof(b) - n, "VOL=%d\n", g_vol);
    if (cfg.remember_mode) {
        m = (g_mode == MODE_LOOP) ? "LOOP" :
            (g_mode == MODE_SHUFFLE) ? "SHUFFLE" : "NORMAL";
        n += snprintf(b + n, sizeof(b) - n, "MODE=%s\n", m);
    }
    if (cfg.resume_last && g_last_rel[0]) {
        n += snprintf(b + n, sizeof(b) - n, "TRACK=%s\nPOS=%u\n",
                      g_last_rel, (unsigned)g_playpos);
    }
    if (n <= 0) return;
    fd = sceIoOpen(STATE_PATH, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd < 0) { logmsg("state save failed 0x%08X", (unsigned)fd); return; }
    sceIoWrite(fd, b, n);
    sceIoClose(fd);
    logmsg("state saved: mode=%d vol=%d", g_mode, g_vol);
}

/* The last track of the list finished while STOP_AT_END is on: park the
   player at the top of the list instead of wrapping straight into the first
   track.  Playback stops here (the music thread releases the audio channel on
   the next turn), the position is rewound already, so the next PLAY starts
   the list again from the first track without any other bookkeeping. */
static void stop_at_list_end(void)
{
    g_end_stop = 1;
    g_pos = 0;
    if (g_mode == MODE_SHUFFLE) shuffle_perm();   /* a fresh order next time */
    g_cur = (g_mode == MODE_SHUFFLE) ? g_perm[0] : 0;
    g_fails = 0;
    g_resume_pending = 0;
    g_state = ST_STOP;
    /* The next session resumes at the top of the list, not near the end of
       the file that has just finished. */
    strncpy(g_last_rel, g_pool + g_off[g_cur], REL_MAX);
    g_last_rel[REL_MAX] = 0;
    g_playpos = 0;
    save_state();
    set_status("END OF LIST");
    logmsg("end of list, stopped at track 0");
}

static void set_title(const char *rel)
{
    int l;
    const char *b = strrchr(rel, '/');
    b = b ? b + 1 : rel;
    strncpy(g_title, b, sizeof(g_title) - 1);
    g_title[sizeof(g_title) - 1] = 0;
    l = strlen(g_title);
    if (l > 4 && !strcasecmp(g_title + l - 4, ".mp3")) g_title[l - 4] = 0;
    g_text_id++;                        /* new title: repaint right away */
}

static void audio_release(void)
{
    if (g_audio_on) {
        if (g_audio_src) {
            int tries;
            /* Release can fail while a buffer is still armed; wait for it to
               finish so the channel is actually free for the next reserve. */
            for (tries = 0; tries < 50; tries++) {
                if (sceAudioSRCChRelease() >= 0) break;
                sceKernelDelayThread(10000);
            }
            if (tries >= 50) logmsg("audio release failed");
        } else if (g_audio_ch >= 0) {
            sceAudioChRelease(g_audio_ch);
            g_audio_ch = -1;
        }
        g_audio_on = 0;
    }
    g_accn = 0;
    g_accbuf = 0;
}

static int hz_ok(int hz)
{
    static const int t[] = {8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000};
    unsigned i;
    for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) if (t[i] == hz) return 1;
    return 0;
}

static int audio_ensure(int hz)
{
    int tries, rc = 0;
    if (g_audio_on && g_audio_hz == hz) return 1;
    audio_release();
    for (tries = 0; tries < 20; tries++) {
        rc = sceAudioSRCChReserve(OUT_SAMPLES, hz, 2);
        if (rc >= 0) {
            g_audio_on = 1;
            g_audio_src = 1;
            g_audio_hz = hz;
            if (g_audio_warn) { g_audio_warn = 0; logmsg("audio: SRC channel back"); }
            return 1;
        }
        sceKernelDelayThread(10000);
    }
    /* Only one SRC channel exists system wide.  Games that stream their own
       music (Midnight Club, The Warriors, ...) keep it for the whole session,
       so the reserve above never succeeds and the plugin stayed silent.
       A normal audio channel still plays the samples, fixed at 44.1 kHz. */
    for (tries = 0; tries < 8; tries++) {
        if (sceAudioChReserve(tries, OUT_SAMPLES, PSP_AUDIO_FORMAT_STEREO) < 0) continue;
        g_audio_ch  = tries;
        g_audio_src = 0;
        g_audio_on  = 1;
        g_audio_hz  = hz;
        if (!g_audio_warn) {
            g_audio_warn = 1;
            logmsg("audio: SRC busy 0x%08X, channel %d", (unsigned)rc, tries);
            set_status("AUDIO ALT");
        }
        return 1;
    }
    if (!g_audio_warn) {
        g_audio_warn = 1;
        logmsg("audio reserve failed 0x%08X hz=%d", (unsigned)rc, hz);
        set_status("AUDIO BUSY");
    }
    return 0;   /* busy: caller retries */
}

static void flush_acc(void)
{
    int v = (g_vol * 0x8000) / 100, rc;
    short *buf = g_acc[g_accbuf];
    if (g_accn == 0) return;
    sceKernelDcacheWritebackRange(buf, sizeof(g_acc[g_accbuf]));
    if (g_audio_src) rc = sceAudioSRCOutputBlocking(v, buf);
    else             rc = sceAudioOutputBlocking(g_audio_ch, v, buf);
    if (rc < 0) {
        logmsg("audio output failed 0x%08X", (unsigned)rc);
        audio_release();                /* make sure the channel is free */
        g_accbuf = 0;
        g_accn = 0;
        sceKernelDelayThread(100000);
        return;
    }
    g_accbuf ^= 1;                      /* fill the buffer not in use next */
    g_accn = 0;
}

static int push_pcm(void)
{
    int i, ch = P.pend_ch, n = P.pend;
    short *buf;
    if (!audio_ensure(P.pend_hz)) return 0;
    buf = g_acc[g_accbuf];
    for (i = 0; i < n; i++) {
        short l = P.pcm[i * ch];
        short r = (ch > 1) ? P.pcm[i * ch + 1] : l;
        buf[g_accn * 2]     = l;
        buf[g_accn * 2 + 1] = r;
        if (++g_accn == OUT_SAMPLES) flush_acc();
        buf = g_acc[g_accbuf];
    }
    /* Keep the leftover samples for the next decoded frame.  The SRC call
       always plays OUT_SAMPLES frames, so flushing a partial buffer would
       output stale samples after the real audio and sound like crackle. */
    P.pend = 0;
    g_fails = 0;
    return 1;
}

static void finish_track(void)
{
    if (g_accn > 0 && g_audio_on) {
        memset(&g_acc[g_accbuf][g_accn * 2], 0, (OUT_SAMPLES - g_accn) * 4);
        flush_acc();
    }
    g_accn = 0;
}

static void close_track(void)
{
    if (P.open) { sceIoClose(P.fd); P.open = 0; }
    P.pend = 0;
}

static int open_track(void)
{
    char path[PATH_LEN];
    unsigned char h[10];
    const char *rel = g_pool + g_off[g_cur];

    snprintf(path, sizeof(path), "%s/%s", cfg.dir, rel);
    P.fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (P.fd < 0) { logmsg("open fail 0x%08X: %s", (unsigned)P.fd, rel); return -1; }

    if (sceIoRead(P.fd, h, 10) == 10 && h[0] == 'I' && h[1] == 'D' && h[2] == '3') {
        u32 sz = ((h[6] & 0x7F) << 21) | ((h[7] & 0x7F) << 14) | ((h[8] & 0x7F) << 7) | (h[9] & 0x7F);
        sz += 10;
        if (h[5] & 0x10) sz += 10;
        sceIoLseek32(P.fd, sz, PSP_SEEK_SET);
    } else {
        sceIoLseek32(P.fd, 0, PSP_SEEK_SET);
    }

    /* Continue the track from where the previous session stopped.  Start a
       little before the remembered byte so minimp3 can find the next frame
       header even if the offset landed inside a frame. */
    if (g_resume_pending) {
        long start = (long)g_resume_pos - 4096;
        g_resume_pending = 0;
        if (start < 0) start = 0;
        sceIoLseek32(P.fd, start, PSP_SEEK_SET);
    }

    P.have = P.pos = P.eof = P.pend = 0;
    P.open = 1;
    mp3dec_init(&P.dec);
    g_playpos = (u32)sceIoLseek32(P.fd, 0, PSP_SEEK_CUR);
    strncpy(g_last_rel, rel, REL_MAX);
    g_last_rel[REL_MAX] = 0;
    set_title(rel);
    show_overlay();
    save_state();               /* remember this track for the next session */
    return 0;
}

static void refill(void)
{
    int r;
    if (P.pos > 0) {
        memmove(P.buf, P.buf + P.pos, P.have - P.pos);
        P.have -= P.pos;
        P.pos = 0;
    }
    /* make the memmove result visible to DMA before reading new data */
    sceKernelDcacheWritebackRange(P.buf, IN_BUF);
    r = sceIoRead(P.fd, P.buf + P.have, IN_BUF - P.have);
    if (r <= 0) P.eof = 1;
    else {
        /* sceIoRead may fill the buffer through DMA, so make sure the CPU
           sees the bytes it just read.  Writeback+invalidate is also safe
           if the kernel copied through the cache instead. */
        sceKernelDcacheWritebackInvalidateRange(P.buf, IN_BUF);
        P.have += r;
    }
}

/* 0 = keep going, 1 = track finished, -1 = unusable track */
static int step(void)
{
    mp3dec_frame_info_t info;
    int n, avail;

    if (P.pend) {
        if (!push_pcm()) sceKernelDelayThread(300000);   /* SRC busy -> wait, don't skip audio */
        return 0;
    }
    if (P.have - P.pos < REFILL_AT && !P.eof) refill();
    avail = P.have - P.pos;
    if (avail <= 0) return 1;

    n = mp3dec_decode_frame(&P.dec, P.buf + P.pos, avail, P.pcm, &info);
    if (info.frame_bytes <= 0) {
        if (P.eof) return 1;
        refill();
        return 0;
    }
    P.pos += info.frame_bytes;
    g_playpos += info.frame_bytes;
    if (n > 0) {
        if (!hz_ok(info.hz) || info.channels < 1 || info.channels > 2) return -1;
        P.pend = n;
        P.pend_ch = info.channels;
        P.pend_hz = info.hz;
        push_pcm();
    }
    return 0;
}

static int music_thread(SceSize args, void *argp)
{
    int last_mode = MODE_NORMAL, scanned = 0;
    (void)args; (void)argp;

    logmsg("music thread running");

    while (!g_cfg_ready && !g_exit) sceKernelDelayThread(100000);

    while (!g_exit) {
        u32 res = 0;
        int m;

        if (g_suspend) {
            save_state();                   /* stop point for the next boot */
            audio_release();
            g_idle = 1;
            while (g_suspend && !g_exit) sceKernelDelayThread(30000);
            g_idle = 0;
            continue;
        }

        /* Mode changes only raise a flag in the ctrl thread; the save itself
           is done here, where touching the file cannot race a read. */
        if (g_save_req) {
            g_save_req = 0;
            save_state();
        }

        if (sceKernelPollEventFlag(g_ev, EV_PP | EV_NEXT | EV_PREV,
                                   PSP_EVENT_WAITOR | PSP_EVENT_WAITCLEAR, &res) < 0)
            res = 0;

        /* Do not log on every loop turn: opening the Memory Stick log file
           hundreds of times per second starves the audio output thread and
           is a major source of crackling.  Only log real events. */
        if (res)
            logmsg("event=0x%02X st=%d", (unsigned)res, g_state);

        if (res & EV_PP) {
            if (g_state == ST_PLAY) {
                g_state = ST_PAUSE;
                audio_release();
                save_state();               /* remember where playback stopped */
            } else {
                g_state = ST_PLAY;
                g_end_stop = 0;         /* fresh play starts at the top */
                logmsg("state=PLAY from pause");
            }
        }
        if (g_state == ST_PLAY && !scanned) {
            scan_all();
            scanned = (g_count > 0);
            last_mode = MODE_NORMAL;
            /* Nothing found: scan again on the next PLAY (the stick may have
               been slow), instead of staying empty for the whole session. */
            if (g_count == 0) { g_state = ST_STOP; logmsg("no tracks in %s", cfg.dir); }
        }
        if ((res & (EV_NEXT | EV_PREV)) && scanned && g_count > 0) {
            int was_end = g_end_stop;
            g_end_stop = 0;
            finish_track();
            close_track();
            /* Stopped at the end of the list: the position is already at the
               top, so NEXT starts the first track (PREV goes to the last). */
            if (was_end && (res & EV_NEXT)) {
                g_pos = 0;
                g_cur = (g_mode == MODE_SHUFFLE) ? g_perm[0] : 0;
            } else {
                advance((res & EV_NEXT) ? 1 : -1);
            }
            g_state = ST_PLAY;
        }

        m = g_mode;
        if (scanned && m != last_mode) {
            if (m == MODE_SHUFFLE) {
                /* A track that is already loaded stays at the head of the new
                   order, so switching mode mid-song does not jump.  With
                   nothing open yet, SHUFFLE starts on a random track. */
                if (P.open) enter_random();
                else        start_shuffle_random();
            }
            else if (last_mode == MODE_SHUFFLE) g_pos = g_cur;
            last_mode = m;
        }

        if (g_state != ST_PLAY || g_count == 0) {
            /* Parked at the end of the list: give the SRC channel back, the
               same way a pause does, so the game can use it while we idle. */
            if (g_end_stop) audio_release();
            sceKernelDelayThread(40000);
            continue;
        }

        if (!P.open) {
            if (open_track() < 0) {
                if (++g_fails >= g_count) { g_state = ST_STOP; g_fails = 0; logmsg("all tracks failed"); }
                else advance(1);
                sceKernelDelayThread(10000);
                continue;
            }
        }

        {
            int r = step();
            if (r != 0) {
                finish_track();
                close_track();
                if (r > 0) {
                    if (g_mode == MODE_LOOP) {
                        /* repeat the same track */
                    } else if (cfg.stop_at_end && g_pos >= g_count - 1) {
                        stop_at_list_end();
                    } else {
                        advance(1);
                    }
                } else {
                    logmsg("bad track %d", g_cur);
                    if (++g_fails >= g_count) { g_state = ST_STOP; g_fails = 0; }
                    else advance(1);
                    sceKernelDelayThread(10000);
                }
            }
        }
    }

    save_state();
    close_track();
    audio_release();
    return 0;
}

/* ------------------------------------------------------------ overlay */
static const char CHARSET[] = " 0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ.-_/:%()+?,!";
static const u8 FONT[][7] = {
    {0,0,0,0,0,0,0},                                   /* space */
    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E},              /* 0 */
    {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},              /* 1 */
    {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F},              /* 2 */
    {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},              /* 3 */
    {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02},              /* 4 */
    {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},              /* 5 */
    {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E},              /* 6 */
    {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},              /* 7 */
    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E},              /* 8 */
    {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},              /* 9 */
    {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11},              /* A */
    {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E},              /* B */
    {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E},              /* C */
    {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E},              /* D */
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F},              /* E */
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10},              /* F */
    {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F},              /* G */
    {0x11,0x11,0x11,0x1F,0x11,0x11,0x11},              /* H */
    {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E},              /* I */
    {0x07,0x02,0x02,0x02,0x02,0x12,0x0C},              /* J */
    {0x11,0x12,0x14,0x18,0x14,0x12,0x11},              /* K */
    {0x10,0x10,0x10,0x10,0x10,0x10,0x1F},              /* L */
    {0x11,0x1B,0x15,0x15,0x11,0x11,0x11},              /* M */
    {0x11,0x11,0x19,0x15,0x13,0x11,0x11},              /* N */
    {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E},              /* O */
    {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10},              /* P */
    {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D},              /* Q */
    {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11},              /* R */
    {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E},              /* S */
    {0x1F,0x04,0x04,0x04,0x04,0x04,0x04},              /* T */
    {0x11,0x11,0x11,0x11,0x11,0x11,0x0E},              /* U */
    {0x11,0x11,0x11,0x11,0x11,0x0A,0x04},              /* V */
    {0x11,0x11,0x11,0x15,0x15,0x15,0x0A},              /* W */
    {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11},              /* X */
    {0x11,0x11,0x11,0x0A,0x04,0x04,0x04},              /* Y */
    {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F},              /* Z */
    {0,0,0,0,0,0x0C,0x0C},                             /* . */
    {0,0,0,0x1F,0,0,0},                                /* - */
    {0,0,0,0,0,0,0x1F},                                /* _ */
    {0x01,0x01,0x02,0x04,0x08,0x10,0x10},              /* / */
    {0,0x0C,0x0C,0,0x0C,0x0C,0},                       /* : */
    {0x18,0x19,0x02,0x04,0x08,0x13,0x03},              /* % */
    {0x02,0x04,0x08,0x08,0x08,0x04,0x02},              /* ( */
    {0x08,0x04,0x02,0x02,0x02,0x04,0x08},              /* ) */
    {0,0x04,0x04,0x1F,0x04,0x04,0},                    /* + */
    {0x0E,0x11,0x01,0x02,0x04,0,0x04},                 /* ? */
    {0,0,0,0,0x0C,0x04,0x08},                          /* , */
    {0x04,0x04,0x04,0x04,0x04,0,0x04},                 /* ! */
};

static const u8 *glyph(char c)
{
    const char *p = NULL;
    c = (char)toupper((unsigned char)c);
    if (c) p = strchr(CHARSET, c);
    if (!p) p = strchr(CHARSET, '?');
    return FONT[p - CHARSET];
}

static inline void put_px(u8 *base, int bw, int fmt, int x, int y, u32 c)
{
    if (fmt == 3) ((u32 *)base)[y * bw + x] = c;
    else          ((u16 *)base)[y * bw + x] = (u16)c;
}

/* One line of white text with a hard black shadow (right, down and diagonal).
   Only the glyph pixels are touched, so nothing on screen looks like a box
   appearing and disappearing over the game. */
static void draw_char_small(u8 *base, int bw, int fmt, int x0, int y0, char c, u32 fg, u32 bg)
{
    const u8 *g = glyph(c);
    int r, cc;
    for (r = 0; r < 7; r++)
        for (cc = 0; cc < 5; cc++)
            if ((g[r] >> (4 - cc)) & 1) {
                put_px(base, bw, fmt, x0 + cc + 1, y0 + r + 1, bg);
                put_px(base, bw, fmt, x0 + cc + 1, y0 + r,     bg);
                put_px(base, bw, fmt, x0 + cc,     y0 + r + 1, bg);
            }
    for (r = 0; r < 7; r++)
        for (cc = 0; cc < 5; cc++)
            if ((g[r] >> (4 - cc)) & 1)
                put_px(base, bw, fmt, x0 + cc, y0 + r, fg);
}

/* ---------- minimal top-left caption ----------
   Just one line of small white text with a black shadow, no background box.
   The caption has to be watched all the time: the game or the XMB repaints the
   framebuffer every frame and would erase it.  Writes go through the uncached
   VRAM alias (cached stores are not guaranteed to reach the display controller
   before the next scanout), and the caption is checked about once per
   millisecond: when the game has drawn over it, or switched to its other
   framebuffer, it is painted again immediately.  That is what stops the
   blinking.

   We only write when the framebuffer address is a plausible VRAM (or main RAM)
   buffer; otherwise the screen is skipped and checked again on the next poll. */

static int fb_is_writable(u32 ph, int bw, int bpp)
{
    u32 bytes;
    if (bw < 480 || bw > 1024) return 0;
    if (ph & 3) return 0;                          /* needs 32-bit alignment */
    bytes = (u32)bw * FB_HEIGHT * (u32)bpp;

    if (ph >= 0x04000000u && ph + bytes <= 0x04200000u)   /* VRAM 2 MB       */
        return 1;
    if (ph >= 0x08000000u && ph + bytes <= 0x0A000000u)   /* main RAM 32 MB  */
        return 1;
    if (ph >= 0x0A000000u && ph + bytes <= 0x0C000000u)   /* extra RAM 32 MB */
        return 1;
    return 0;
}

static u32 read_px(u8 *base, int bw, int fmt, int x, int y)
{
    if (fmt == 3) return ((volatile u32 *)base)[y * bw + x];
    return (u32)((volatile u16 *)base)[y * bw + x];
}

static int caption_intact(u8 *base, int bw, int fmt, u32 fg, int slot)
{
    int i;
    if (g_pn[slot] <= 0) return 0;
    for (i = 0; i < g_pn[slot]; i++)
        if (read_px(base, bw, fmt, g_px[slot][i], g_py[slot][i]) != fg) return 0;
    return 1;
}

/* Remove the white (foreground) pixels of a previously drawn line.  The shadow
   pixels are already the background colour, so they need no work.  Keeps a
   shorter status from leaving parts of the old title behind. */
static void erase_small(u8 *base, int bw, int fmt, const char *s, u32 bg)
{
    int i, r, cc;
    for (i = 0; i < CAPT_CHARS && s[i]; i++) {
        const u8 *g = glyph(s[i]);
        int x0 = CAPT_X + i * CAPT_CW;
        for (r = 0; r < 7; r++)
            for (cc = 0; cc < 5; cc++)
                if ((g[r] >> (4 - cc)) & 1)
                    put_px(base, bw, fmt, x0 + cc, CAPT_Y + r, bg);
    }
}

static void draw_caption(u8 *base, int bw, int fmt, u32 fg, u32 bg,
                         const char *src, int slot)
{
    int n, i, k, idx[CAPT_PROBES], same = 1;
    char title[CAPT_CHARS + 1];

    /* bounded snapshot, so a title change cannot be read half-written */
    for (n = 0; n < CAPT_CHARS && src[n]; n++) {
        title[n] = src[n];
        if (title[n] != g_drawn[slot][n]) same = 0;
    }
    title[n] = 0;
    if (g_drawn[slot][n]) same = 0;

    /* Erase the old line only when the text really changed and the old line is
       still there.  Repainting the same text over itself needs no erase, which
       also avoids any chance of a half-erased line being scanned out. */
    if (!same && g_drawn[slot][0] && caption_intact(base, bw, fmt, fg, slot))
        erase_small(base, bw, fmt, g_drawn[slot], bg);
    for (i = 0; i <= n; i++) g_drawn[slot][i] = title[i];
    g_pn[slot] = 0;
    if (n <= 0) return;

    for (i = 0; i < n; i++)
        draw_char_small(base, bw, fmt, CAPT_X + i * CAPT_CW, CAPT_Y, title[i], fg, bg);

    /* Remember one white pixel of a few characters so we can tell whether the
       text is still on screen, without keeping a copy of the framebuffer. */
    idx[0] = 0; idx[1] = n / 2; idx[2] = n - 1;
    for (k = 0; k < CAPT_PROBES; k++) {
        const u8 *g;
        int r, cc, done = 0;
        if (idx[k] < 0 || idx[k] >= n) continue;
        g = glyph(title[idx[k]]);
        for (r = 0; r < 7 && !done; r++)
            for (cc = 0; cc < 5 && !done; cc++)
                if ((g[r] >> (4 - cc)) & 1) {
                    g_px[slot][g_pn[slot]] = (u8)(CAPT_X + idx[k] * CAPT_CW + cc);
                    g_py[slot][g_pn[slot]] = (u8)(CAPT_Y + r);
                    g_pn[slot]++;
                    done = 1;
                }
    }
}

static void overlay_service(void)
{
    void *top = NULL;
    int bw = 0, fmt = 0, bpp, i;
    u32 ph, fg, bg, now, tid;
    const char *src;
    u8 *base;

    if (sceDisplayGetFrameBuf(&top, &bw, &fmt, PSP_DISPLAY_SETBUF_IMMEDIATE) < 0 || !top) return;
    if (fmt < 0 || fmt > 3) return;
    bpp = (fmt == 3) ? 4 : 2;
    ph = (u32)top & 0x1FFFFFFF;
    if (!fb_is_writable(ph, bw, bpp)) return;

    switch (fmt) {
    case 3:  fg = 0xFFFFFFFF; bg = 0xFF000000; break;   /* RGBA8888, opaque black */
    case 1:  fg = 0xFFFF;     bg = 0x8000;     break;   /* RGBA5551, alpha bit set */
    case 2:  fg = 0xFFFF;     bg = 0xF000;     break;   /* RGBA4444, opaque black */
    default: fg = 0xFFFF;     bg = 0x0000;     break;   /* RGB565 */
    }

    now = sceKernelGetSystemTimeLow();

    /* Status expired?  Fall back to the title and force one repaint. */
    if (g_stat_until && (int)(now - g_stat_until) >= 0) {
        g_stat_until = 0;
        g_text_id++;
    }
    src = g_stat_until ? g_stat : g_title;
    tid = g_text_id;

    if (g_capt_fb[0] != ph) {
        /* The visible buffer changed.  Keep the previous one around as well:
           a game that alternates between two buffers then always finds the
           caption already drawn, so the flip itself does not blink. */
        g_capt_fb[1]   = g_capt_fb[0];
        g_capt_t[1]    = g_capt_t[0];
        g_capt_seen[1] = g_capt_seen[0];
        g_capt_id[1]   = g_capt_id[0];
        g_pn[1]        = g_pn[0];
        memcpy(g_px[1], g_px[0], sizeof(g_px[0]));
        memcpy(g_py[1], g_py[0], sizeof(g_py[0]));
        memcpy(g_drawn[1], g_drawn[0], sizeof(g_drawn[0]));

        g_capt_fb[0]   = ph;
        g_capt_t[0]    = 0;                 /* force a repaint */
        g_capt_id[0]   = 0;                 /* unknown content  */
        g_pn[0]        = 0;
        g_drawn[0][0]  = 0;
    }
    g_capt_seen[0] = now;

    for (i = 0; i < CAPT_FBS; i++) {
        if (!g_capt_fb[i]) continue;
        if (i == 1) {
            /* Only touch the second buffer while it is really in use, so we
               never scribble over memory the game has since recycled. */
            if (g_capt_fb[1] == g_capt_fb[0]) continue;
            if ((u32)(now - g_capt_seen[1]) > CAPT_SEEN) continue;
            if (!fb_is_writable(g_capt_fb[1], bw, bpp)) continue;
        }
        base = (u8 *)(0x40000000u | g_capt_fb[i]);  /* uncached alias */
        if (g_capt_id[i] == tid &&
            g_capt_t[i] && (u32)(now - g_capt_t[i]) < CAPT_MAXAGE &&
            caption_intact(base, bw, fmt, fg, i))
            continue;                               /* still on screen */
        draw_caption(base, bw, fmt, fg, bg, src, i);
        g_capt_id[i] = tid;
        g_capt_t[i] = sceKernelGetSystemTimeLow();
    }
}

/* ------------------------------------------------------------ controls */
static int fire(u32 b, u32 prev, u32 mask, int *hold, int rep)
{
    if (!mask) return 0;
    if ((b & mask) == mask) {
        if ((prev & mask) != mask) { *hold = 0; return 1; }
        if (rep) {
            (*hold)++;
            if (*hold >= 25 && (*hold % 5) == 0) return 1;
        }
    } else {
        *hold = 0;
    }
    return 0;
}

static int ms_ready(void)
{
    SceUID d = sceIoDopen("ms0:/");
    if (d < 0) return 0;
    sceIoDclose(d);
    return 1;
}

static void boot_mark(const char *msg)
{
    SceUID fd = sceIoOpen("ms0:/seplugins/mp3_boot.txt", PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, msg, strlen(msg));
        sceIoClose(fd);
    }
}

static int ctrl_thread(SceSize args, void *argp)
{
    SceCtrlData pad;
    u32 prev = 0, autostart_at = 0, last_pad = 0;
    int h_up = 0, h_dn = 0, h_dummy = 0, i, ok, active = 0, pad_logged = 0;
    (void)args; (void)argp;

    boot_mark("A:ctrl_start\n");
    for (i = 0; i < 40 && !g_exit && !ms_ready(); i++) sceKernelDelayThread(250000);
    boot_mark("B:ms_ready\n");
    load_cfg();
    boot_mark(cfg.log ? "C:cfg_log1\n" : "C:cfg_log0\n");
    /* Volume, mode and the last track come from the state file.  Right after a
       VSH reset or a game start the Memory Stick can still be busy, so retry
       for a few seconds before falling back to the ini values. */
    ok = 0;
    for (i = 0; i < 20 && !g_exit; i++) {
        if ((ok = load_state())) break;
        sceKernelDelayThread(250000);
    }
    g_state_unread = !ok;       /* keep the old file instead of overwriting it */
    g_vol = cfg.volume;
    g_mode = cfg.mode;
    if (g_music >= 0) sceKernelChangeThreadPriority(g_music, cfg.prio);
    if (cfg.log) {
        SceIoStat st;
        int flags = PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND;
        if (sceIoGetstat(LOG_PATH, &st) >= 0 && st.st_size > 16384)
            flags = PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC;
        {
            SceUID f = sceIoOpen(LOG_PATH, flags, 0777);
            if (f >= 0) sceIoClose(f);
        }
        logmsg("--- Mp3PlayerStable started (build %s %s), dir=%s", __DATE__, __TIME__, cfg.dir);
        logmsg("objs: ev=0x%X music=0x%X ctrl=0x%X cb=0x%X",
               (unsigned)g_ev, (unsigned)g_music, (unsigned)g_ctrl, (unsigned)g_cbthr);
    }
    g_cfg_ready = 1;
    logmsg("cfg ready, dir=%s log=%d", cfg.dir, cfg.log);
    logmsg("state: mode=%d vol=%d resume=%d rm=%d rl=%d",
           g_mode, g_vol, g_resume_rel[0] ? 1 : 0, cfg.remember_mode, cfg.resume_last);
    if (cfg.autostart) autostart_at = sceKernelGetSystemTimeLow() + 3000000u;

    while (!g_exit) {
        u32 now, b;

        if (active) sceKernelDelayThread(CAPT_POLL_US);
        else        sceKernelDelayThread(20000);

        if (g_suspend) { sceKernelDelayThread(50000); continue; }

        now = sceKernelGetSystemTimeLow();
        if (autostart_at && (int)(now - autostart_at) >= 0) {
            autostart_at = 0;
            sceKernelSetEventFlag(g_ev, EV_PP);
        }

        /* Read the pad at the usual ~60 Hz even while the overlay polls faster,
           so key repeat timing does not change. */
        if ((int)(now - last_pad) >= 16000) {
            last_pad = now;
            memset(&pad, 0, sizeof(pad));
            if (sceCtrlPeekBufferPositive(&pad, 1) > 0) {
                if (!pad_logged) { pad_logged = 1; boot_mark("D:pad_ok\n"); }
                b = pad.Buttons;
                if (g_locked) {
                    if (fire(b, prev, cfg.b_hold, &h_dummy, 0)) { g_locked = 0; set_status("UNLOCKED"); }
                } else {
                    /* Each action shows a short status line, so the result of a
                       key press is visible without looking away from the game. */
                    if (fire(b, prev, cfg.b_play, &h_dummy, 0)) {
                        sceKernelSetEventFlag(g_ev, EV_PP);
                        set_status((g_state == ST_PLAY) ? "PAUSE" : "PLAY");
                    }
                    if (fire(b, prev, cfg.b_next, &h_dummy, 0))  { sceKernelSetEventFlag(g_ev, EV_NEXT); show_title(); }
                    if (fire(b, prev, cfg.b_prev, &h_dummy, 0))  { sceKernelSetEventFlag(g_ev, EV_PREV); show_title(); }
                    if (fire(b, prev, cfg.b_vup, &h_up, 1)) {
                        if (g_vol < 100) g_vol += 5;
                        if (g_vol > 100) g_vol = 100;
                        set_status("VOL %d", g_vol);
                        g_save_req = 1;     /* music thread persists it */
                    }
                    if (fire(b, prev, cfg.b_vdown, &h_dn, 1)) {
                        if (g_vol > 0) g_vol -= 5;
                        if (g_vol < 0) g_vol = 0;
                        set_status("VOL %d", g_vol);
                        g_save_req = 1;     /* music thread persists it */
                    }
                    if (fire(b, prev, cfg.b_mode, &h_dummy, 0)) {
                        static const char *const mn[3] = { "MODE NORMAL", "MODE LOOP", "MODE SHUFFLE" };
                        g_mode = (g_mode + 1) % 3;
                        g_save_req = 1;     /* music thread persists the mode */
                        set_status("%s", mn[g_mode]);
                    }
                    if (fire(b, prev, cfg.b_show, &h_dummy, 0))  { show_title(); }
                    if (fire(b, prev, cfg.b_hold, &h_dummy, 0))  { g_locked = 1; set_status("LOCKED"); }
                }
                prev = b;
            }
        }

        active = ((int)(g_show_until - now) > 0);
        if (active) overlay_service();
    }
    return 0;
}

/* ------------------------------------------------------------ power / sleep */
static int power_cb(int unknown, int pwr, void *arg)
{
    int i;
    (void)unknown; (void)arg;
    if (pwr & PSP_POWER_CB_SUSPENDING) {
        g_suspend = 1;
        for (i = 0; i < 30 && !g_idle; i++) sceKernelDelayThread(10000);   /* let audio release */
    } else if (pwr & (PSP_POWER_CB_RESUMING | PSP_POWER_CB_RESUME_COMPLETE)) {
        g_suspend = 0;
    }
    return 0;
}

static int cb_thread(SceSize args, void *argp)
{
    SceUID cb;
    (void)args; (void)argp;
    cb = sceKernelCreateCallback("m3pwr", power_cb, NULL);
    if (cb >= 0) scePowerRegisterCallback(-1, cb);
    sceKernelSleepThreadCB();
    return 0;
}

/* ------------------------------------------------------------ module */
int module_start(SceSize args, void *argp)
{
    (void)args; (void)argp;
    g_ev    = sceKernelCreateEventFlag("m3ev", 0, 0, NULL);
    g_music = sceKernelCreateThread("m3music", music_thread, 0x18, 0x10000, 0, NULL);
    g_ctrl  = sceKernelCreateThread("m3ctrl",  ctrl_thread,  0x1E, 0x4000, 0, NULL);
    g_cbthr = sceKernelCreateThread("m3cb",    cb_thread,    0x11, 0x1000, 0, NULL);
    if (g_music >= 0) sceKernelStartThread(g_music, 0, NULL);
    if (g_ctrl  >= 0) sceKernelStartThread(g_ctrl,  0, NULL);
    if (g_cbthr >= 0) sceKernelStartThread(g_cbthr, 0, NULL);
    return 0;
}

int module_stop(SceSize args, void *argp)
{
    SceUInt timeout = 1500000;
    (void)args; (void)argp;
    g_exit = 1;
    g_suspend = 0;
    if (g_music >= 0) { sceKernelWaitThreadEnd(g_music, &timeout); sceKernelTerminateDeleteThread(g_music); }
    if (g_ctrl  >= 0) { timeout = 500000; sceKernelWaitThreadEnd(g_ctrl, &timeout); sceKernelTerminateDeleteThread(g_ctrl); }
    if (g_cbthr >= 0) sceKernelTerminateDeleteThread(g_cbthr);
    if (g_ev >= 0) sceKernelDeleteEventFlag(g_ev);
    return 0;
}
