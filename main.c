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
 *  - Overlay is optional, drawn only into a validated VRAM framebuffer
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

PSP_MODULE_INFO("Mp3PlayerStable", PSP_MODULE_KERNEL, 1, 0);
PSP_NO_CREATE_MAIN_THREAD();

#define CFG_PATH     "ms0:/seplugins/mp3play.ini"
#define LOG_PATH     "ms0:/seplugins/mp3play_log.txt"

#define MAX_TRACKS   4096            /* raise together with POOL_SIZE if needed */
#define POOL_SIZE    (160 * 1024)    /* bytes of relative file paths            */
#define PATH_LEN     256
#define REL_MAX      120             /* longest relative path we accept         */
#define MAX_DEPTH    6
#define IN_BUF       16384
#define REFILL_AT    8192
#define OUT_SAMPLES  1152            /* multiple of 64, as SRC channel needs    */

enum { MODE_NORMAL = 0, MODE_LOOP, MODE_RANDOM };
enum { ST_STOP = 0, ST_PLAY, ST_PAUSE };
enum { EV_PP = 1, EV_NEXT = 2, EV_PREV = 4 };

/* ------------------------------------------------------------------ config */
typedef struct {
    char dir[128];
    u32  b_play, b_next, b_prev, b_vup, b_vdown, b_mode, b_show, b_hold;
    int  volume, mode, autostart, prio, overlay_sec, log;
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
    cfg.prio = 0x28;
    cfg.overlay_sec = 3;
    cfg.log = 0;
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
        else if (!strcasecmp(v, "RANDOM")) cfg.mode = MODE_RANDOM;
        else cfg.mode = MODE_NORMAL;
    }
    else if (!strcasecmp(k, "AUTOSTART"))       cfg.autostart = atoi(v) ? 1 : 0;
    else if (!strcasecmp(k, "LOG"))             cfg.log = atoi(v) ? 1 : 0;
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
static volatile int g_state = ST_STOP, g_mode = MODE_NORMAL, g_vol = 60;
static volatile u32 g_show_until;
static SceUID g_ev = -1, g_music = -1, g_ctrl = -1, g_cbthr = -1;

static char g_pool[POOL_SIZE];
static u32  g_off[MAX_TRACKS];
static u16  g_perm[MAX_TRACKS];
static int  g_count, g_pool_used;
static volatile int g_pos, g_cur;
static char g_title[48];
static SceIoDirent g_de[MAX_DEPTH + 1];
static int  g_fails;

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
    char child[REL_MAX + 8];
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

static void scan_all(void)
{
    g_count = 0;
    g_pool_used = 0;
    rnd_state ^= sceKernelGetSystemTimeLow() | 1;
    scan_dir("", 0);
    if (g_count > 1) qsort(g_off, g_count, sizeof(g_off[0]), cmp_off);
    init_identity();
    g_pos = g_cur = 0;
    logmsg("scan: %d tracks, pool %d bytes", g_count, g_pool_used);
}

static void advance(int dir)
{
    if (g_count <= 0) return;
    g_pos += dir;
    if (g_pos >= g_count) {
        g_pos = 0;
        if (g_mode == MODE_RANDOM) shuffle_perm();
    }
    if (g_pos < 0) g_pos = g_count - 1;
    g_cur = (g_mode == MODE_RANDOM) ? g_perm[g_pos] : g_pos;
}

/* ------------------------------------------------------------ player */
static struct {
    SceUID fd;
    int open, have, pos, eof;
    mp3dec_t dec;
    unsigned char buf[IN_BUF];
    mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    int pend, pend_ch, pend_hz;
} P;

static short g_acc[OUT_SAMPLES * 2] __attribute__((aligned(64)));
static int g_accn, g_audio_on, g_audio_hz;

static void set_title(const char *rel)
{
    int l;
    const char *b = strrchr(rel, '/');
    b = b ? b + 1 : rel;
    strncpy(g_title, b, sizeof(g_title) - 1);
    g_title[sizeof(g_title) - 1] = 0;
    l = strlen(g_title);
    if (l > 4 && !strcasecmp(g_title + l - 4, ".mp3")) g_title[l - 4] = 0;
}

static void audio_release(void)
{
    if (g_audio_on) {
        sceAudioSRCChRelease();
        g_audio_on = 0;
    }
    g_accn = 0;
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
    if (g_audio_on && g_audio_hz == hz) return 1;
    audio_release();
    if (sceAudioSRCChReserve(OUT_SAMPLES, hz, 2) < 0) return 0;   /* busy: caller retries */
    g_audio_on = 1;
    g_audio_hz = hz;
    return 1;
}

static void flush_acc(void)
{
    int v = (g_vol * 0x8000) / 100;
    if (sceAudioSRCOutputBlocking(v, g_acc) < 0) {
        g_audio_on = 0;                 /* channel lost; re-reserve next time */
        sceKernelDelayThread(100000);
    }
    g_accn = 0;
}

static int push_pcm(void)
{
    int i, ch = P.pend_ch, n = P.pend;
    if (!audio_ensure(P.pend_hz)) return 0;
    for (i = 0; i < n; i++) {
        short l = P.pcm[i * ch];
        short r = (ch > 1) ? P.pcm[i * ch + 1] : l;
        g_acc[g_accn * 2]     = l;
        g_acc[g_accn * 2 + 1] = r;
        if (++g_accn == OUT_SAMPLES) flush_acc();
    }
    P.pend = 0;
    g_fails = 0;
    return 1;
}

static void finish_track(void)
{
    if (g_accn > 0 && g_audio_on) {
        memset(&g_acc[g_accn * 2], 0, (OUT_SAMPLES - g_accn) * 4);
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
    P.have = P.pos = P.eof = P.pend = 0;
    P.open = 1;
    mp3dec_init(&P.dec);
    set_title(rel);
    show_overlay();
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
    r = sceIoRead(P.fd, P.buf + P.have, IN_BUF - P.have);
    if (r <= 0) P.eof = 1;
    else P.have += r;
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

    while (!g_cfg_ready && !g_exit) sceKernelDelayThread(100000);

    while (!g_exit) {
        u32 res = 0;
        int m;

        if (g_suspend) {
            audio_release();
            g_idle = 1;
            while (g_suspend && !g_exit) sceKernelDelayThread(30000);
            g_idle = 0;
            continue;
        }

        if (sceKernelPollEventFlag(g_ev, EV_PP | EV_NEXT | EV_PREV,
                                   PSP_EVENT_WAITOR | PSP_EVENT_WAITCLEAR, &res) < 0)
            res = 0;

        if (res & EV_PP) {
            if (g_state == ST_PLAY) { g_state = ST_PAUSE; audio_release(); }
            else g_state = ST_PLAY;
        }
        if (g_state == ST_PLAY && !scanned) {
            scan_all();
            scanned = 1;
            last_mode = MODE_NORMAL;
            if (g_count == 0) g_state = ST_STOP;
        }
        if ((res & (EV_NEXT | EV_PREV)) && scanned && g_count > 0) {
            finish_track();
            close_track();
            advance((res & EV_NEXT) ? 1 : -1);
            g_state = ST_PLAY;
        }

        m = g_mode;
        if (scanned && m != last_mode) {
            if (m == MODE_RANDOM) enter_random();
            else if (last_mode == MODE_RANDOM) g_pos = g_cur;
            last_mode = m;
        }

        if (g_state != ST_PLAY || g_count == 0) {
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
                    if (g_mode != MODE_LOOP) advance(1);
                } else {
                    logmsg("bad track %d", g_cur);
                    if (++g_fails >= g_count) { g_state = ST_STOP; g_fails = 0; }
                    else advance(1);
                    sceKernelDelayThread(10000);
                }
            }
        }
    }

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

static void draw_char(u8 *base, int bw, int fmt, int x0, int y0, char c, u32 fg, u32 bg)
{
    const u8 *g = glyph(c);
    int r, cc, dx, dy;
    for (r = 0; r < 8; r++)
        for (cc = 0; cc < 6; cc++) {
            int on = (r < 7 && cc < 5) ? ((g[r] >> (4 - cc)) & 1) : 0;
            u32 col = on ? fg : bg;
            for (dy = 0; dy < 2; dy++)
                for (dx = 0; dx < 2; dx++)
                    put_px(base, bw, fmt, x0 + cc * 2 + dx, y0 + r * 2 + dy, col);
        }
}

static void draw_line(u8 *base, int bw, int fmt, int y, const char *s, u32 fg, u32 bg)
{
    int i, len = strlen(s);
    for (i = 0; i < 40; i++)
        draw_char(base, bw, fmt, i * 12, y, i < len ? s[i] : ' ', fg, bg);
}

static void draw_overlay(void)
{
    void *top = NULL;
    int bw = 0, fmt = 0, bpp;
    u32 ph, fg, bg;
    u8 *base;
    char l1[48], l2[48];
    const char *st, *mn;

    if (sceDisplayGetFrameBuf(&top, &bw, &fmt, PSP_DISPLAY_SETBUF_IMMEDIATE) < 0 || !top) return;
    if (bw < 480 || bw > 1024 || fmt < 0 || fmt > 3) return;
    bpp = (fmt == 3) ? 4 : 2;
    ph = (u32)top & 0x1FFFFFFF;
    if (ph < 0x04000000 || ph + (u32)(bw * 32 * bpp) > 0x04200000) return;   /* VRAM only */
    base = (u8 *)(0x40000000 | ph);                                          /* uncached  */

    switch (fmt) {
    case 3:  fg = 0xFFFFFFFF; bg = 0xFF000000; break;
    case 1:  fg = 0xFFFF;     bg = 0x8000;     break;
    case 2:  fg = 0xFFFF;     bg = 0xF000;     break;
    default: fg = 0xFFFF;     bg = 0x0000;     break;
    }

    st = g_locked ? "LOCKED" : (g_state == ST_PLAY ? "PLAY" : (g_state == ST_PAUSE ? "PAUSE" : "STOP"));
    mn = (g_mode == MODE_LOOP) ? "LOOP" : (g_mode == MODE_RANDOM ? "RANDOM" : "NORMAL");
    snprintf(l1, sizeof(l1), "%s %d/%d %s VOL %d", st, g_count ? g_cur + 1 : 0, g_count, mn, g_vol);
    strncpy(l2, g_title, sizeof(l2) - 1);
    l2[sizeof(l2) - 1] = 0;

    draw_line(base, bw, fmt, 0,  l1, fg, bg);
    draw_line(base, bw, fmt, 16, l2, fg, bg);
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

static int ctrl_thread(SceSize args, void *argp)
{
    SceCtrlData pad;
    u32 prev = 0, autostart_at = 0;
    int h_up = 0, h_dn = 0, h_dummy = 0, i, active = 0;
    (void)args; (void)argp;

    for (i = 0; i < 40 && !g_exit && !ms_ready(); i++) sceKernelDelayThread(250000);
    load_cfg();
    g_vol = cfg.volume;
    g_mode = cfg.mode;
    if (g_music >= 0) sceKernelChangeThreadPriority(g_music, cfg.prio);
    if (cfg.log) {
        SceUID f = sceIoOpen(LOG_PATH, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
        if (f >= 0) sceIoClose(f);
        logmsg("Mp3PlayerStable started, dir=%s", cfg.dir);
    }
    g_cfg_ready = 1;
    if (cfg.autostart) autostart_at = sceKernelGetSystemTimeLow() + 3000000u;

    while (!g_exit) {
        u32 now, b;

        if (active) sceDisplayWaitVblankStart();
        else        sceKernelDelayThread(20000);

        if (g_suspend) { sceKernelDelayThread(50000); continue; }

        now = sceKernelGetSystemTimeLow();
        if (autostart_at && (int)(now - autostart_at) >= 0) {
            autostart_at = 0;
            sceKernelSetEventFlag(g_ev, EV_PP);
        }

        memset(&pad, 0, sizeof(pad));
        if (sceCtrlPeekBufferPositive(&pad, 1) > 0) {
            b = pad.Buttons;
            if (g_locked) {
                if (fire(b, prev, cfg.b_hold, &h_dummy, 0)) { g_locked = 0; show_overlay(); }
            } else {
                if (fire(b, prev, cfg.b_play, &h_dummy, 0))  { sceKernelSetEventFlag(g_ev, EV_PP);   show_overlay(); }
                if (fire(b, prev, cfg.b_next, &h_dummy, 0))  { sceKernelSetEventFlag(g_ev, EV_NEXT); show_overlay(); }
                if (fire(b, prev, cfg.b_prev, &h_dummy, 0))  { sceKernelSetEventFlag(g_ev, EV_PREV); show_overlay(); }
                if (fire(b, prev, cfg.b_vup, &h_up, 1))      { if (g_vol < 100) g_vol += 5; if (g_vol > 100) g_vol = 100; show_overlay(); }
                if (fire(b, prev, cfg.b_vdown, &h_dn, 1))    { if (g_vol > 0) g_vol -= 5; if (g_vol < 0) g_vol = 0; show_overlay(); }
                if (fire(b, prev, cfg.b_mode, &h_dummy, 0))  { g_mode = (g_mode + 1) % 3; show_overlay(); }
                if (fire(b, prev, cfg.b_show, &h_dummy, 0))  { show_overlay(); }
                if (fire(b, prev, cfg.b_hold, &h_dummy, 0))  { g_locked = 1; show_overlay(); }
            }
            prev = b;
        }

        active = ((int)(g_show_until - now) > 0);
        if (active) draw_overlay();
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
    g_music = sceKernelCreateThread("m3music", music_thread, 0x28, 0xC000, 0, NULL);
    g_ctrl  = sceKernelCreateThread("m3ctrl",  ctrl_thread,  0x2C, 0x4000, 0, NULL);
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
