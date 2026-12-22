/*
 * step_log.c -- what the player stepped and how each step was judged, per
 * song, for bug reports; and the same steps played back.
 *
 * recompose's own RECOMP_INPUT_RECORD writes controller presses timed in
 * milliseconds from the first pad read. Played back, those drift by however
 * long the loading took, which is fine for a menu path and useless for a
 * judgement a tick wide. So this logs DDR's own input, keyed by the song's
 * own clock (+0x4C of the play object, 1/150 s ticks):
 *
 *   - each frame the game's input block changes (built by sub_000A2C00, the
 *     wrap in recomp_manual.c calls step_log_frame after it): the arrows held
 *     and the arrows newly pressed, with the tick and the exact song time;
 *   - each note once its judgement can no longer change: its tick, arrows,
 *     the press stored for it and the grade (with exact_timing the press
 *     stored is the exact one, to the nearest tick);
 *   - each freeze arrow when it ends: OK or NG and when.
 *
 * Debug > "Save step logs" (step_logs, default on; RECOMP_STEP_LOGS=0/1 for
 * one run). One file per launch, step_logs/<date>-<time>.txt beside the
 * executable (else the per-user folder); the newest 30 are kept. A song is a
 * few tens of KB.
 *
 * RECOMP_STEP_REPLAY=<log file> plays a log back: when a chart starts whose
 * notes match one of the log's songs (a hash of every note), that player's
 * input block is set from the log instead of the pad, frame by frame at the
 * same ticks -- the press ticks and the held arrows the mask builder would
 * have made -- so the same steps are judged again, by this build and its
 * options. The replayed run is logged too, so two logs can be compared.
 *
 * RECOMP_STEP_TEST=<ticks,ticks,...> steps every chart by itself, for tests:
 * each note that many ticks after its time, taking the numbers in turn (x: do
 * not step it), freezes held to their end.
 *
 * The input block and the notes: recomp_manual.c, "The game's data".
 */
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define MKDIR(p) mkdir(p, 0755)
#endif

extern ptrdiff_t g_xbox_mem_offset;
#define XB32(va) (*(volatile uint32_t *)((uintptr_t)(uint32_t)(va) + g_xbox_mem_offset))
#define XB16(va) (*(volatile uint16_t *)((uintptr_t)(uint32_t)(va) + g_xbox_mem_offset))
#define XB8(va)  (*(volatile uint8_t *)((uintptr_t)(uint32_t)(va) + g_xbox_mem_offset))
#define XBF(va)  (*(volatile float *)((uintptr_t)(uint32_t)(va) + g_xbox_mem_offset))

extern const char *recomp_config_lookup(const char *env_name, const char *key);
extern void recomp_menu_add_title_debug_option(const char *key, const char *label,
                                               const char *help, volatile int *value);
extern int host_exe_path(char *out, size_t bytes);

/* recomp_manual.c */
int32_t ddr_grade_of(uint32_t rec);
void ddr_options(int *instant, int *exact, int *smooth);

#define PLAYERS   4
#define MAX_NOTES 16384
#define NOTE_SIZE 0x20u                       /* +0 arrows, +2 freezes that end here */
#define NOTE_FLAGS 8u
#define NOTE_TICK  0xCu
#define NOTE_BEAT  0x10u
#define NOTE_PRESS 0x14u
#define NOTE_END   0x18u                      /* the tick its freeze ended */
#define ARROWS    16
#define KEEP_LOGS 30

volatile int g_step_logs = 1;

static FILE *s_log;
static int s_log_failed;
static char s_dir[1024];
static unsigned s_songs;

typedef struct {
    int      active;
    uint32_t obj, notes, fp;
    int32_t  count, last_now, cursor;
    uint16_t held;
    uint8_t  done[MAX_NOTES];                /* its freeze has ended */
    int      grades[6];                      /* none, miss, boo, good, great, perfect */
    int      ok, ng;
    uint32_t scored[5];                      /* the game's own counts, miss to perfect */
    int      replay;                         /* index into s_rp + 1, or 0 */
    int      rp_next;                        /* next event */
    uint16_t rp_held;
} Player;
static Player s_pl[PLAYERS];

/* ---- the file ---- */

static void log_dir(void)
{
    char exe[1024];

    if (s_dir[0])
        return;
    if (host_exe_path(exe, sizeof exe)) {
        char *slash = strrchr(exe, '\\'), *fwd = strrchr(exe, '/');
        if (fwd > slash)
            slash = fwd;
        if (slash) {
            *slash = '\0';
#ifdef _WIN32
            snprintf(s_dir, sizeof s_dir, "%s\\step_logs", exe);
#else
            snprintf(s_dir, sizeof s_dir, "%s/step_logs", exe);
#endif
            MKDIR(s_dir);
            return;
        }
    }
    snprintf(s_dir, sizeof s_dir, "step_logs");
    MKDIR(s_dir);
}

#ifdef _WIN32
static int name_cmp(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

/* Keeps the newest KEEP_LOGS - 1, to make room for this one. Only names this
 * writes (YYYYMMDD-HHMMSS.txt) are touched. */
static void prune(void)
{
    static char names[512][32];
    WIN32_FIND_DATAA fd;
    char pat[1100], path[1100];
    HANDLE h;
    int n = 0, i;

    snprintf(pat, sizeof pat, "%s/????????-??????.txt", s_dir);
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        if (n < 512 && strlen(fd.cFileName) < sizeof names[0])
            snprintf(names[n++], sizeof names[0], "%s", fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    qsort(names, (size_t)n, sizeof names[0], name_cmp);
    for (i = 0; i < n - (KEEP_LOGS - 1); i++) {
        snprintf(path, sizeof path, "%s/%s", s_dir, names[i]);
        DeleteFileA(path);
    }
}
#else
static void prune(void) {}
#endif

static FILE *log_file(void)
{
    char path[1100], stamp[32];
    time_t t;
    struct tm *lt;

    if (s_log || s_log_failed)
        return s_log;
    log_dir();
    prune();
    t = time(NULL);
    lt = localtime(&t);
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", lt);
    snprintf(path, sizeof path, "%s%c%s.txt", s_dir, s_dir[0] && strchr(s_dir, 0x5C) ? 0x5C : 0x2F, stamp);
    s_log = fopen(path, "w");
    if (!s_log) {
        s_log_failed = 1;
        fprintf(stderr, "[STEPLOG] could not write %s\n", path);
        return NULL;
    }
    fprintf(stderr, "[STEPLOG] logging steps to %s\n", path);
    fprintf(s_log,
            "# DDR Ultramix 4 step log, version 1. Times are the song's ticks (1/150 s).\n"
            "# song <n> p<player> notes <count> fp <hash> instant_judge <0|1> exact_timing <0|1> smooth_scroll <0|1>\n"
            "# i <tick> <exact time> <held arrows> <new presses>       (arrow bits: 1 left, 2 down, 4 up, 8 right)\n"
            "# n <note#> <tick> <arrows> <press tick|-1> <press-note> <grade>\n"
            "# f <note#> <tick> <end tick> <OK|NG> <ended at>\n"
            "# end p<player> <tick> perfect <n> great <n> good <n> almost <n> miss <n> ok <n> ng <n> scored <the game's own five counts>\n");
    fflush(s_log);
    return s_log;
}

/* ---- the replay ---- */

typedef struct { int32_t tick; uint16_t held, press; } Ev;
typedef struct { uint32_t fp; int used; Ev *ev; int n; } RpSong;
static RpSong *s_rp;
static int s_rp_n;

static void replay_load(void)
{
    const char *path = getenv("RECOMP_STEP_REPLAY");
    char line[512];
    FILE *f;
    RpSong *cur = NULL;
    int cap = 0;

    if (!path || !*path)
        return;
    f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "[STEPLOG] RECOMP_STEP_REPLAY: cannot read %s\n", path);
        return;
    }
    while (fgets(line, sizeof line, f)) {
        unsigned fp, held, press;
        int tick;
        double ex;

        if (!strncmp(line, "song ", 5)) {
            char *p = strstr(line, " fp ");
            if (!p || sscanf(p + 4, "%x", &fp) != 1)
                continue;
            s_rp = (RpSong *)realloc(s_rp, (size_t)(s_rp_n + 1) * sizeof *s_rp);
            cur = &s_rp[s_rp_n++];
            memset(cur, 0, sizeof *cur);
            cur->fp = fp;
            cap = 0;
        } else if (cur && line[0] == 'i' && line[1] == ' ' &&
                   sscanf(line + 2, "%d %lf %x %x", &tick, &ex, &held, &press) == 4) {
            if (cur->n == cap) {
                cap = cap ? cap * 2 : 1024;
                cur->ev = (Ev *)realloc(cur->ev, (size_t)cap * sizeof *cur->ev);
            }
            cur->ev[cur->n].tick = tick;
            cur->ev[cur->n].held = (uint16_t)held;
            cur->ev[cur->n].press = (uint16_t)press;
            cur->n++;
        }
    }
    fclose(f);
    fprintf(stderr, "[STEPLOG] replay: %d song(s) in %s\n", s_rp_n, path);
}

/* This frame's input block for player p from the log, as the game would have
 * made it. Its times are seconds of the game's ms clock [0x003618B0]: a press
 * logged some ticks ago was made that long before now. */
static void replay_frame(Player *pl, uint32_t blk, int32_t now)
{
    RpSong *s = &s_rp[pl->replay - 1];
    uint16_t press = 0, live = 0, holdlive = 0;
    float clock = (float)((double)XB32(0x003618B0u) * 0.001);
    int b;

    while (pl->rp_next < s->n && s->ev[pl->rp_next].tick <= now) {
        Ev *e = &s->ev[pl->rp_next++];
        pl->rp_held = e->held;
        press |= e->press;
        for (b = 0; b < ARROWS; b++)
            if (e->press & (1 << b))
                XBF(blk + 0x50u + 4u * (uint32_t)b) = clock - (float)(now - e->tick) / 150.0f;
    }
    for (b = 0; b < ARROWS; b++) {
        if (pl->rp_held & (1 << b))
            XBF(blk + 0x10u + 4u * (uint32_t)b) = clock;
        if (clock - XBF(blk + 0x50u + 4u * (uint32_t)b) < 0.084f)
            live |= (uint16_t)(1 << b);
        if (clock - XBF(blk + 0x10u + 4u * (uint32_t)b) < 0.267333f)
            holdlive |= (uint16_t)(1 << b);
    }
    XB16(blk) = pl->rp_held;
    XB16(blk + 2u) = live;
    XB16(blk + 4u) = holdlive;
    XB16(blk + 6u) = press;
    if (pl->rp_next >= s->n && press == 0 && pl->rp_held == 0) {
        fprintf(stderr, "[STEPLOG] replay of song %d done\n", pl->replay);
        pl->replay = 0;
    }
}

/* ---- per frame ---- */

static uint32_t chart_fp(uint32_t nb, int32_t count)
{
    uint32_t h = 2166136261u;
    int32_t i;

    for (i = 0; i < count; i++) {
        uint32_t r = nb + (uint32_t)i * NOTE_SIZE, w[4];
        size_t k;
        w[0] = XB32(r);                      /* arrows, freeze ends */
        w[1] = XB8(r + NOTE_FLAGS) & 1u;             /* freeze; the versus modes set the rest */
        w[2] = XB32(r + NOTE_TICK);
        w[3] = XB32(r + NOTE_BEAT);
        for (k = 0; k < sizeof w; k++) {
            h ^= ((const uint8_t *)w)[k];
            h *= 16777619u;
        }
    }
    return h;
}

static int ev_cmp(const void *a, const void *b)
{
    const Ev *x = (const Ev *)a, *y = (const Ev *)b;

    return x->tick != y->tick ? (x->tick < y->tick ? -1 : 1) : 0;
}

/* RECOMP_STEP_TEST: the steps for a chart, as a song to replay; its index + 1. */
static int test_song(uint32_t nb, int32_t count)
{
    const char *list = getenv("RECOMP_STEP_TEST"), *s = list;
    RpSong *song;
    uint16_t held = 0;
    int32_t i, j;
    int k;

    if (!list || !*list)
        return 0;
    s_rp = (RpSong *)realloc(s_rp, (size_t)(s_rp_n + 1) * sizeof *s_rp);
    song = &s_rp[s_rp_n++];
    memset(song, 0, sizeof *song);
    song->used = 1;
    song->ev = (Ev *)calloc((size_t)count * 2u + 1u, sizeof *song->ev);
    for (i = 0; i < count; i++) {
        uint32_t r = nb + (uint32_t)i * NOTE_SIZE;
        uint16_t m = XB16(r);
        int32_t at, up;

        if (!m)
            continue;
        if (*s != 'x') {
            at = (int32_t)XB32(r + NOTE_TICK) + atoi(s);
            up = at + 8;
            if (XB8(r + NOTE_FLAGS) & 1)
                for (j = i + 1; j < count; j++)
                    if (XB16(nb + (uint32_t)j * NOTE_SIZE + 2u) & m)
                        up = (int32_t)XB32(nb + (uint32_t)j * NOTE_SIZE + NOTE_TICK) + 3;
                    else if (XB16(nb + (uint32_t)j * NOTE_SIZE) & m)
                        break;
            song->ev[song->n].tick = at;       /* press down, then */
            song->ev[song->n++].press = m;
            song->ev[song->n].tick = up;       /* let go (held: the arrows let go) */
            song->ev[song->n++].held = m;
        }
        while (*s && *s != ',')
            s++;
        s = *s ? s + 1 : list;
    }
    qsort(song->ev, (size_t)song->n, sizeof *song->ev, ev_cmp);
    for (k = 0; k < song->n; k++) {            /* now as a log has them: all held */
        held = song->ev[k].press ? (uint16_t)(held | song->ev[k].press)
                                 : (uint16_t)(held & ~song->ev[k].held);
        song->ev[k].held = held;
    }
    return s_rp_n;
}

static const char *const k_grades[] = {"none", "Miss", "Almost", "Good", "Great", "Perfect"};

static void song_end(int p, Player *pl, int32_t now)
{
    FILE *f = s_log;

    if (pl->active && f) {
        fprintf(f, "end p%d %d perfect %d great %d good %d almost %d miss %d ok %d ng %d scored %u %u %u %u %u\n",
                p + 1, now, pl->grades[5], pl->grades[4], pl->grades[3], pl->grades[2],
                pl->grades[1] + pl->grades[0], pl->ok, pl->ng, pl->scored[4], pl->scored[3],
                pl->scored[2], pl->scored[1], pl->scored[0]);
        fflush(f);
    }
    if (pl->active)
        fprintf(stderr, "[STEPLOG] p%d song over: perfect %d great %d good %d almost %d miss %d ok %d ng %d\n",
                p + 1, pl->grades[5], pl->grades[4], pl->grades[3], pl->grades[2],
                pl->grades[1] + pl->grades[0], pl->ok, pl->ng);
    pl->active = 0;
    pl->replay = 0;
}

static void song_start(int p, Player *pl, uint32_t obj, uint32_t notes, int32_t count,
                       uint32_t fp, int32_t now)
{
    int i, instant = 0, exact = 0, smooth = 0;

    memset(pl, 0, sizeof *pl);
    pl->active = 1;
    pl->obj = obj;
    pl->notes = notes;
    pl->count = count;
    pl->fp = fp;
    pl->last_now = now;
    ddr_options(&instant, &exact, &smooth);
    for (i = 0; i < s_rp_n; i++)
        if (!s_rp[i].used && s_rp[i].fp == fp) {
            s_rp[i].used = 1;
            pl->replay = i + 1;
            fprintf(stderr, "[STEPLOG] p%d: replaying song %d of the log (%d input changes)\n",
                    p + 1, i + 1, s_rp[i].n);
            break;
        }
    if (!pl->replay)
        pl->replay = test_song(notes, count);
    if (g_step_logs && log_file())
        fprintf(s_log, "song %u p%d notes %d fp %08x instant_judge %d exact_timing %d smooth_scroll %d%s\n",
                ++s_songs, p + 1, count, fp, instant, exact, smooth,
                pl->replay ? " (replayed)" : "");
}

static void judge_scan(Player *pl, uint32_t nb, int32_t now, FILE *f)
{
    int32_t i;

    /* Taps (and freeze heads) in order: logged once nothing can change them. */
    while (pl->cursor < pl->count) {
        uint32_t r = nb + (uint32_t)pl->cursor * NOTE_SIZE, press;
        uint16_t m = XB16(r);
        int32_t t = (int32_t)XB32(r + NOTE_TICK), g;

        if (!m) {
            pl->cursor++;
            continue;
        }
        if (now < t + 32)
            break;
        press = XB32(r + NOTE_PRESS);
        if (press == 0xFFFFFFFFu && now < t + 300)
            break;                           /* a long frame: not marked a miss yet */
        g = ddr_grade_of(r);
        pl->grades[g + 1]++;
        if (f) {
            if (press == 0xFFFFFFFFu)
                fprintf(f, "n %d %d %x -1 - %s\n", pl->cursor, t, m, k_grades[g + 1]);
            else
                fprintf(f, "n %d %d %x %d %+d %s\n", pl->cursor, t, m, (int32_t)press,
                        (int32_t)press - t, k_grades[g + 1]);
        }
        pl->cursor++;
    }
    /* Freezes: the game stores the tick they ended at; OK at or after the last
     * of its arrows' ends. */
    for (i = 0; i < pl->cursor; i++) {
        uint32_t r = nb + (uint32_t)i * NOTE_SIZE;
        uint16_t left = XB16(r);
        int32_t j, end = -1, at = (int32_t)XB32(r + NOTE_END);

        if (pl->done[i] || !left || !(XB8(r + NOTE_FLAGS) & 1) || at == -1)
            continue;
        pl->done[i] = 1;
        for (j = i + 1; j < pl->count && left; j++) {
            uint32_t q = nb + (uint32_t)j * NOTE_SIZE;
            if (XB16(q + 2u) & left) {
                end = (int32_t)XB32(q + NOTE_TICK);
                left &= (uint16_t)~XB16(q + 2u);
            }
        }
        if (end < 0)
            continue;
        if (at >= end) pl->ok++; else pl->ng++;
        if (f)
            fprintf(f, "f %d %d %d %s %d\n", i, (int32_t)XB32(r + NOTE_TICK), end,
                    at >= end ? "OK" : "NG", at);
    }
}

/* After sub_000A2C00 has built this frame's input blocks. */
void step_log_frame(uint32_t obj, double exact)
{
    uint32_t session = XB32(0x0034E908u);
    int p;

    if (!obj || !session)
        return;
    for (p = 0; p < PLAYERS; p++) {
        Player *pl = &s_pl[p];
        uint32_t nb, end, blk = obj + 0xDCu + (uint32_t)p * 0x90u;
        int32_t count, now;
        FILE *f;

        if (XB32(session + 0x2Cu + (uint32_t)p * 0x50u) != 1u) {
            if (pl->active)
                song_end(p, pl, pl->last_now);
            continue;
        }
        nb = XB32(obj + 0x320u + (uint32_t)p * 0xDCu);
        end = XB32(obj + 0x324u + (uint32_t)p * 0xDCu);
        if (!nb || end <= nb || (end - nb) / NOTE_SIZE > MAX_NOTES)
            continue;
        count = (int32_t)((end - nb) / NOTE_SIZE);
        now = (int32_t)XB32(obj + 0x7Cu + (uint32_t)p * 0x18u);
        if (!pl->active || pl->obj != obj || pl->notes != nb || pl->count != count ||
            now < pl->last_now) {
            if (pl->active)
                song_end(p, pl, pl->last_now);
            song_start(p, pl, obj, nb, count, chart_fp(nb, count), now);
        }
        pl->last_now = now;
        if (pl->replay)
            replay_frame(pl, blk, now);
        f = g_step_logs ? log_file() : NULL;
        if (f) {
            uint16_t held = XB16(blk), press = XB16(blk + 6u);
            if (press || held != pl->held)
                fprintf(f, "i %d %.3f %x %x\n", now, exact, held, press);
        }
        pl->held = XB16(blk);
        judge_scan(pl, nb, now, f);
        {
            int g;
            for (g = 0; g < 5; g++)
                pl->scored[g] = XB32(obj + 0x378u + (uint32_t)p * 0xDCu + 4u * (uint32_t)g);
        }
        if (f)
            fflush(f);
    }
}

void step_log_install(void)
{
    const char *v = recomp_config_lookup("RECOMP_STEP_LOGS", "step_logs");
    static char help[1400];

    g_step_logs = !(v && (!strcmp(v, "0") || !strcmp(v, "off")));
    log_dir();
    snprintf(help, sizeof help,
             "Writes what you step in each song, and how each note was judged, to a small text file "
             "per launch in %s (the newest %d are kept). Send the one from a run that went wrong "
             "with a bug report: it can be played back step for step.",
             s_dir, KEEP_LOGS);
    recomp_menu_add_title_debug_option("step_logs", "Save step logs", help, &g_step_logs);
    replay_load();
}
