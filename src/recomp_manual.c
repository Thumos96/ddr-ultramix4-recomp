/**
 * Manual function overrides and ICALL diagnostics
 *
 * This file provides:
 *   - recomp_lookup_manual()  : intercept specific Xbox VAs with hand-written code
 *   - recomp_icall_fail_log() : log when an indirect call target can't be resolved
 *   - ICALL trace ring buffer  : globals used by the RECOMP_ICALL macro
 *
 * The recomp pipeline generates an auto-dispatch table (recomp_lookup) that
 * resolves most function addresses. recomp_lookup_manual() is called FIRST,
 * giving you a chance to override any function with a custom implementation.
 *
 * Common reasons to add manual overrides:
 *   - Trace a function to understand call flow (wrap the generated version)
 *   - Fix a function the lifter translated incorrectly
 *   - Stub out a function that crashes (return early, set eax to a safe value)
 *   - Redirect a function to a native implementation (e.g., skip CRT init)
 *   - Intercept D3D/audio calls for custom rendering or sound
 */

#include <stdio.h>
#include <stdint.h>
#include <stddef.h>   /* ptrdiff_t: not in stdlib.h off MSVC */
#include <stdlib.h>   /* getenv, exit: the spin verdict below */
#include <string.h>   /* strcmp: RECOMP_ICALL_FATAL */
#include <math.h>     /* floor, pow */

/* One diagnostic report, one piece.
 *
 * Each report below is a dozen fprintf calls and the CRT takes its lock per
 * call, so with more than one guest thread running the lines interleave in
 * the middle of a report. Dino Crisis 3 runs six workers once it is past its
 * menus, and its log came out like this:
 *
 *   callers: 0x004DB424 <- 0x002705B4 <- 0x002705B4[ICALL] unresolved jump
 *   target 0x41B0B870 -- 1 time(s) (total calls: 6930990)
 *
 * -- two threads' reports spliced together, with a caller list that stops
 * mid-sentence and an address that belongs to neither line as read. These
 * diagnostics exist to be read during exactly the multi-threaded bring-up
 * that breaks them.
 *
 * The CRT exposes the lock these calls were already taking one at a time, so
 * hold it across the whole report instead. */
#if defined(_MSC_VER)
#  define RECOMP_DIAG_LOCK()   _lock_file(stderr)
#  define RECOMP_DIAG_UNLOCK() _unlock_file(stderr)
#elif defined(__unix__) || defined(__APPLE__)
#  define RECOMP_DIAG_LOCK()   flockfile(stderr)
#  define RECOMP_DIAG_UNLOCK() funlockfile(stderr)
#else
#  define RECOMP_DIAG_LOCK()   ((void)0)
#  define RECOMP_DIAG_UNLOCK() ((void)0)
#endif

/* ── ICALL trace ring buffer ───────────────────────────────── */

/*
 * These globals are written by the RECOMP_ICALL macro (defined in
 * recomp_types.h) every time an indirect call is dispatched. When a
 * crash occurs, the VEH handler or recomp_icall_fail_log() can dump
 * the last 16 call targets to help you trace what happened.
 *
 * The runtime owns them: xbox_kernel defines all three in
 * src/kernel/xbox_memory_layout.c, and recomp_types.h declares them extern.
 * Declare, do not define -- a definition here as well is a duplicate symbol,
 * and a project copied from this template failed to link on all three:
 *
 *   xbox_memory_layout.obj : error LNK2005: g_icall_count already defined
 *                            in recomp_manual.obj
 */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;

typedef void (*recomp_func_t)(void);

/* ── Register state (defined in xbox_memory_layout.c) ──────── */

/* The guest registers (g_eax, g_esp, g_icall_saved_esp, ...) are fields of
 * one thread-local struct, declared once in recomp_cpu.h, which the lifter
 * copies into gen/ beside the code it describes. Take them from there; never
 * redeclare one here. They used to be redeclared by hand, and a declaration
 * without the thread-local storage class linked and silently read other
 * storage, so every read got 0 -- which is why the log below once reported
 * no call site: not because the guest esp was stale, but because this file
 * was not reading the guest esp at all. The names are macros now, so a
 * redeclaration no longer compiles. */
#include "recomp/gen/recomp_cpu.h"

/* g_eax: recomp_cpu.h. */
/* The guest stack pointer. At the moment an indirect call is refused, the
 * caller has already pushed its guest return address, so the top of the
 * guest stack is the call site -- the one thing the old log did not say. */
/* g_esp: recomp_cpu.h. */
extern ptrdiff_t g_xbox_mem_offset;
/* The lifted code sections, so a value on the guest stack can be told
 * apart from data when naming the callers of a refused call. */
extern uint32_t g_xbox_code_lo;
extern uint32_t g_xbox_code_hi;
/* The esp the dispatch macro captured. Not g_esp, which is stale by the time
 * a refused call is reported. Zero when the title's generated header predates
 * this, and the log then says it has no callers rather than inventing them. */
/* g_icall_saved_esp: recomp_cpu.h. */
/* Which dispatch form was refused: 0 unknown, 1 call, 2 jump. Unknown
 * means this title was lifted before the macros published it. */
/* g_icall_dispatch_form: recomp_cpu.h. */

/* ── Manual function overrides ─────────────────────────────── */

/*
 * Return a function pointer to override the given Xbox VA, or NULL
 * to fall through to the auto-generated dispatch table.
 *
 * This is called on every indirect call (RECOMP_ICALL) and every
 * direct call through the dispatch table, so keep it fast. A chain
 * of if-statements on uint32_t compiles to a simple comparison
 * sequence; for large override tables, consider a sorted array
 * with binary search.
 *
 * Examples of common override patterns:
 *
 *   // Trace wrapper: log entry/exit around the generated function
 *   extern void sub_00012345(void);
 *   static void traced_sub_00012345(void) {
 *       fprintf(stderr, "[TRACE] sub_00012345 entered, eax=0x%08X\n", g_eax);
 *       sub_00012345();
 *       fprintf(stderr, "[TRACE] sub_00012345 returned, eax=0x%08X\n", g_eax);
 *   }
 *
 *   // Stub: skip a function entirely (return 0 in eax)
 *   static void stub_00067890(void) {
 *       g_eax = 0;
 *   }
 *
 *   // Fix: replace a broken lifted function with correct C
 *   static void fixed_sub_000ABCDE(void) {
 *       // Read arguments from stack/registers per calling convention
 *       uint32_t arg1 = g_ecx;
 *       uint32_t arg2 = MEM32(g_esp + 4);
 *       // ... correct implementation ...
 *       g_eax = result;
 *   }
 */
recomp_func_t recomp_lookup_manual(uint32_t xbox_va)
{
    /*
     * TODO: Add your overrides here. Examples:
     *
     * if (xbox_va == 0x00012345) return traced_sub_00012345;
     * if (xbox_va == 0x00067890) return stub_00067890;
     * if (xbox_va == 0x000ABCDE) return fixed_sub_000ABCDE;
     */

    (void)xbox_va;
    return (recomp_func_t)0;
}

/* ── ICALL failure logging ─────────────────────────────────── */

/*
 * Called when RECOMP_ICALL cannot resolve a target address.
 * This usually means one of:
 *   - A vtable dispatch to an address not in the dispatch table
 *   - A function pointer loaded from uninitialized or corrupt memory
 *   - A kernel thunk address that the bridge doesn't handle
 *
 * During early bring-up you will see many of these. Most are harmless
 * (the ICALL macro pops the dummy return address and continues).
 * Focus on the ones that cause crashes or incorrect behavior.
 */
void recomp_icall_fail_log(uint32_t va)
{
    /*
     * Rate-limited per target, reporting at 1, 10, 100 ...
     *
     * An unresolved target inside a loop is the normal case, not the rare
     * one: Mortal Kombat: Deadly Alliance produced 46843 of these for a
     * single address in one 30-second run, seventeen lines each. That buries
     * every other diagnostic in the log and says nothing the first report did
     * not. The progression is the useful part -- one line says a target was
     * never identified, a run of them says the title is stuck on it.
     */
    enum { SLOTS = 16 };
    static uint32_t seen[SLOTS];
    static uint64_t hits[SLOTS];
    static int count;
    int i;

    for (i = 0; i < count; i++)
        if (seen[i] == va)
            break;
    if (i == count) {
        if (count == SLOTS)
            return;
        seen[count] = va;
        hits[count] = 0;
        count++;
    }
    hits[i]++;
    {
        uint64_t n = hits[i];
        while (n >= 10 && n % 10 == 0)
            n /= 10;
        if (n != 1)
            return;
    }

    RECOMP_DIAG_LOCK();
    fprintf(stderr, "[ICALL] unresolved %starget 0x%08X -- %llu time(s) "
                    "(total calls: %llu)\n",
            g_icall_dispatch_form == 1 ? "call " :
            g_icall_dispatch_form == 2 ? "jump " : "",
            va, (unsigned long long)hits[i],
            (unsigned long long)g_icall_count);
    if (g_icall_dispatch_form == 2 && hits[i] == 1)
        fprintf(stderr, "  a jump, not a call: if this address is inside a "
                        "function rather than at its start, the guest is doing "
                        "its own control flow (a coroutine, a longjmp, or a "
                        "switch arm) and seeding it as a function will not "
                        "help\n");

    /*
     * Who called it. The lifted caller pushed its return address on the guest
     * stack, so code-range values above esp name the chain -- the same scan
     * the memory watchpoints use. It is a heuristic: stale return addresses
     * from earlier frames show up too, and the first entry is the reliable
     * one. It is still the difference between an address with no context and
     * a function to open, which is what an unresolved target needs.
     */
    {
        const uint8_t *stack = (const uint8_t *)g_xbox_mem_offset
                             + g_icall_saved_esp;
        int shown = 0;
        fprintf(stderr, "  callers:");
        for (i = 0; g_xbox_mem_offset && g_icall_saved_esp
                    && i < 160 && shown < 6; i++) {
            uint32_t v;
            memcpy(&v, stack + (size_t)i * 4, sizeof v);
            if (v >= g_xbox_code_lo && v < g_xbox_code_hi) {
                fprintf(stderr, "%s 0x%08X", shown ? " <-" : "", v);
                shown++;
            }
        }
        if (!shown)
            fprintf(stderr, " (none on the stack)");
        fprintf(stderr, "\n");
    }

    /* The recent-target ring buffer, once per address. What ran just before
     * an unresolved call is context for the first report and noise after. */
    if (hits[i] == 1) {
        fprintf(stderr, "  Recent ICALL targets:\n");
        for (i = 0; i < 16; i++) {
            int idx = (g_icall_trace_idx - 16 + i) & 15;
            if (g_icall_trace[idx])
                fprintf(stderr, "    [%2d] 0x%08X\n", i, g_icall_trace[idx]);
        }
    }
    RECOMP_DIAG_UNLOCK();
    fflush(stderr);
}
/* An indirect call whose target is not code: a null or wild function pointer.
 *
 * Skipping these is right -- calling a data address is worse -- but skipping
 * them *silently* is not. They almost always arrive inside a loop, so the
 * symptom is a hang with no output rather than a diagnosable null vtable call.
 *
 * Rate-limited per address: a spin can produce millions of these, and the
 * useful information is which addresses occur, not how often.
 */
void recomp_icall_not_code_log(uint32_t va, uint32_t saved_esp)
{
    /* A power of ten, because the rate limiter above only reaches this
     * function body at 1, 10, 100 ... and the verdict has to land on one of
     * those. A hundred thousand skips of one target is unambiguous: no title
     * makes progress through that. */
    enum { SLOTS = 16, SPIN_VERDICT = 100000 };
    static uint32_t seen[SLOTS];
    static uint64_t hits[SLOTS];
    static int count;
    static int said_it;   /* the verdict below is said once, not once per target */
    int i;

    for (i = 0; i < count; i++)
        if (seen[i] == va)
            break;
    if (i == count) {
        if (count == SLOTS)
            return;
        seen[count] = va;
        hits[count] = 0;
        count++;
    }
    hits[i]++;
    /* Report at 1, 10, 100, 1000 ... rather than once. A single line says a
     * wild pointer was skipped; the progression says it is being skipped in a
     * loop, which is the difference between a curiosity and the reason the
     * title is hung. */
    {
        uint64_t n = hits[i];
        while (n >= 10 && n % 10 == 0)
            n /= 10;
        if (n != 1)
            return;
    }
    {
        /* The call site, read off the guest stack. Without it the log
         * says a wild pointer was skipped but not by whom, and the
         * caller is the only thing that leads anywhere.
         *
         * It comes from the esp the dispatch macro captured, not from
         * g_esp. The lifted call site pushes its return address onto the
         * *local* esp and only syncs g_esp at certain points, so g_esp is
         * stale here -- it read 0 exactly when a null target most needed
         * explaining, which sent three rounds of Jet Set Radio Future
         * chasing inferences instead of a call site. saved_esp is the value
         * before that push, so the return address is the dword below it.
         *
         * Only for the call form. A tail jump pushes no return address, so
         * that dword is whatever the frame happened to leave there: Tony
         * Hawk's Pro Skater 2X reported "from 0x00000008" and then "from
         * 0x00000004" for the same million skipped calls, and both are
         * plainly not code. Printing a number that cannot be an address as
         * though it were the caller is worse than printing nothing, because
         * it is the one field a reader goes to next.
         *
         * So: name the form, and where the top of the stack cannot answer,
         * scan for code-range values the way the unresolved-target logger
         * above does. Stale return addresses from earlier frames come back
         * too and the first is the reliable one, but a list of real code
         * addresses is a place to start and 0x00000008 is not. */
        uint32_t caller = 0;
        if (g_icall_dispatch_form != 2 && saved_esp >= 4 && g_xbox_mem_offset)
            caller = *(const uint32_t *)((const uint8_t *)g_xbox_mem_offset
                                         + (saved_esp - 4));
        if (caller < g_xbox_code_lo || caller >= g_xbox_code_hi)
            caller = 0;
        RECOMP_DIAG_LOCK();
    fprintf(stderr, "[ICALL] target 0x%08X is not code -- skipped "
                        "%llu time(s) via a %s",
                va, (unsigned long long)hits[i],
                g_icall_dispatch_form == 2 ? "jump" : "call");
        if (caller)
            fprintf(stderr, " from 0x%08X", caller);
        fprintf(stderr, " (null or wild function pointer, at call #%llu)\n",
                (unsigned long long)g_icall_count);

        /* The stack scan, once per address: the same heuristic the
         * unresolved-target logger uses, and the only thing that names a
         * caller when the return address is not where it should be. */
        if (hits[i] == 1) {
            const uint8_t *stack = (const uint8_t *)g_xbox_mem_offset
                                 + saved_esp;
            int shown = 0, k;
            fprintf(stderr, "  callers:");
            for (k = 0; g_xbox_mem_offset && saved_esp
                        && k < 160 && shown < 6; k++) {
                uint32_t v;
                memcpy(&v, stack + (size_t)k * 4, sizeof v);
                if (v >= g_xbox_code_lo && v < g_xbox_code_hi) {
                    fprintf(stderr, "%s 0x%08X", shown ? " <-" : "", v);
                    shown++;
                }
            }
            if (!shown)
                fprintf(stderr, " (none on the stack)");
            fprintf(stderr, "\n");
        }

        /* RECOMP_ICALL_FATAL=1: fault here instead of skipping, so the crash
         * handler prints the guest call stack that reached this call.
         *
         * The caller printed above is read from the top of the guest stack,
         * which is right only when the lifted call site pushed a return
         * address there and nothing has since moved esp. When it reads 0 --
         * exactly the case where a null target most needs explaining -- the
         * line says a wild pointer was skipped and nothing about by whom. A
         * deliberate fault costs the run and buys the backtrace. */
        {
            static int fatal = -1;
            if (fatal < 0) {
                const char *v = getenv("RECOMP_ICALL_FATAL");
                fatal = v && *v && strcmp(v, "0") != 0;
            }
            if (fatal) {
                fprintf(stderr, "[ICALL] RECOMP_ICALL_FATAL: faulting here for "
                                "a backtrace\n");
                fflush(stderr);
                *(volatile int *)0 = 1;
            }
        }
    }

    /* Past a certain count this stops being a warning and becomes a verdict.
     *
     * A skipped call sets eax to 0 and returns. Zero is a fine answer for a
     * null function pointer in most code -- it reads as NULL, false, or
     * nothing -- but it is also S_OK, so in COM-shaped code a loop that
     * repeats while the result is non-negative can never leave. Panzer
     * Dragoon Orta hung exactly there, three billion skips in forty seconds,
     * with no frame ever presented.
     *
     * The value is deliberately left alone: there is no return value that is
     * right for both conventions, and guessing failure would break the
     * callers for which zero is correct. What can be fixed is the silence.
     * Say plainly that the title is hung, once, and say what to do about it.
     */
    if (hits[i] == SPIN_VERDICT && !said_it) {
        said_it = 1;
        fprintf(stderr,
            "[ICALL] ^^ this is a hang, not slow progress. One target has been\n"
            "        skipped %d times. The skip returns eax = 0, which is also\n"
            "        S_OK, so a loop testing for a non-negative result will\n"
            "        never exit. Try `py -3 -m tools.seed_from_log <log>` to\n"
            "        recover the target as a function, and read\n"
            "        docs/technical/memory-watchpoints.md for who wrote the\n"
            "        pointer. Set RECOMP_ICALL_SPIN_FATAL=1 to stop here\n"
            "        instead of spinning.\n", SPIN_VERDICT);
        fflush(stderr);
        if (getenv("RECOMP_ICALL_SPIN_FATAL")) {
            fprintf(stderr, "[ICALL] RECOMP_ICALL_SPIN_FATAL is set; exiting.\n");
            fflush(stderr);
            exit(3);
        }
    }
    RECOMP_DIAG_UNLOCK();
    fflush(stderr);
}

#define XB32(va) (*(volatile uint32_t *)((uintptr_t)(uint32_t)(va) + g_xbox_mem_offset))
#define XB16(va) (*(volatile uint16_t *)((uintptr_t)(uint32_t)(va) + g_xbox_mem_offset))
#define XB8(va)  (*(volatile int8_t *)((uintptr_t)(uint32_t)(va) + g_xbox_mem_offset))
#define XBF(va)  (*(volatile float *)((uintptr_t)(uint32_t)(va) + g_xbox_mem_offset))

/* ── The game's data, as the hooks below use it ──────────────────────────
 *
 * Carried over from DDR Ultramix 3's hooks; every address and offset here was
 * read again in this game's own code.
 *
 * Play object (ecx of every play function here):
 *   +0x04            tempo table: +0 count, +8 -> beats, +0x18 -> ticks
 *   +0x4C            song clock: +0 tick (1/150 s), +4 last frame's tick,
 *                    +8 beat position (1,024 a beat), +0xC last frame's
 *   +0x64            the same for all players together
 *   +0x7C + 0x18*p   the same for player p
 *   +0xDC + 0x90*p   input: u16 held, pressed < 84 ms ago, held < 267 ms ago,
 *                    newly pressed, released; +0x10 and +0x50: per arrow, when
 *                    it was last held and last pressed (float, s)
 *   +0x320 + 0xDC*p  the player's notes, begin and end, 32 bytes each (28 in
 *                    Ultramix 3): the NOTE_ offsets below, the early and late
 *                    limits being s8 ticks, the press -1 for none
 * Session object at [0x0034E908]: +4 game mode, +0x2C + 0x50*p player type
 * (0 none, 1 a player here, 2 the demo's), +0x50 + 0x50*p their controller,
 * +0x154 arrow layout (4, 8, 12, 16 arrows), +0x214 the versus mode's kind,
 * +0x21C the challenge's rules, one bit each.
 * The clock (sub_001A2BD0, once a frame): ms, frame ms, frame count; the
 * game's own readers get the frame ms as 0 while the clock is paused.
 * A list of states is +4 + 4*index of the object passed (sub_001A3230). */
enum { SESSION_PTR = 0x0034E908, CLOCK_MS = 0x003618B0, FRAME_MS = 0x003618A4,
       FRAME_COUNT = 0x003618AC, PLAY_FRAMES = 0x003618B4, PLAY_MS = 0x003618A0,
       CLOCK_PAUSED = 0x003618A9, TIMING_OFFSET = 0x00336255, PLAYERS = 4 };
enum { NOTE_SIZE = 0x20, NOTE_FLAGS = 8, NOTE_EARLY = 9, NOTE_LATE = 0xA, NOTE_TICK = 0xC,
       NOTE_BEAT = 0x10, NOTE_PRESS = 0x14 };

extern const char *recomp_config_lookup(const char *env_name, const char *key);

volatile int g_smooth_scroll = 1, g_instant_judge, g_exact_timing, g_fast_loading;
volatile int g_both_buttons = 1;            /* both_buttons: second_button() below */

static uint32_t player_type(uint32_t p)
{
    return XB32(XB32(SESSION_PTR) + 0x2Cu + 0x50u * p);
}

/* ── 60 Hz frames of the guest clock ─────────────────────────────────────
 *
 * Most of this game runs on its clock. What counts frames instead would run
 * faster above 60 fps; the hooks that use this run it on the frames where a
 * 60 Hz frame falls due. f60_update() is 1 on those, at most once each, and
 * g_f60 counts them. At 60 fps and below every frame is one. */
static uint32_t g_f60, g_f60_frame;
static int g_f60_tick = 1;
static double g_f60_due;

static int f60_update(void)
{
    uint32_t now = XB32(FRAME_COUNT), ms = XB32(FRAME_MS);

    if (now == g_f60_frame)
        return g_f60_tick;
    g_f60_due = now == g_f60_frame + 1u ? g_f60_due + ms * 0.06 : 1.0;
    g_f60_frame = now;
    g_f60_tick = g_f60_due >= 0.5;
    g_f60_due -= g_f60_tick;
    if (g_f60_due > 0.49)                     /* a long frame is still one */
        g_f60_due = 0.49;
    g_f60 += (uint32_t)g_f60_tick;
    return g_f60_tick;
}

/* The frame count, by whose question it is (sub_001A2D80, its return
 * address). These take it as a speed, and get the 60 Hz count:
 *   00031C22, 0004E80C, 0006BAED, 0006BC65  text too long for its box scrolls
 *                                           2 or 3 pixels a frame
 *   0009E396, 000A209E  song screen: parts that flash on odd frames
 * The others ask whether a frame has passed since they last ran, and get the
 * real one. */
extern void sub_001A2D80_gen(void);

void sub_001A2D80(void)
{
    uint32_t ret = XB32(g_esp);

    sub_001A2D80_gen();
    switch (ret) {
    case 0x00031C22u: case 0x0004E80Cu: case 0x0006BAEDu: case 0x0006BC65u:
    case 0x0009E396u: case 0x000A209Eu:
        f60_update();
        g_eax = g_f60;
        break;
    }
}

/* sub_000A36C0 (each frame of play, and after the song) moves each player's
 * shown score and life toward the real ones: by gap * frame ms / 100 in whole
 * numbers, so in frames under 10 ms a gap of 10 to 99 rounded to 0 and stood
 * still, and in the challenge mode by a tenth of the gap a frame. It draws
 * nothing. It runs on the 60 Hz frames only, with the ms since its last run. */
extern void sub_000A36C0_gen(void);

void sub_000A36C0(void)
{
    static uint32_t ms_since;
    uint32_t ms = XB32(FRAME_MS);

    ms_since += ms;
    if (!f60_update()) {
        g_esp += 4;                           /* not called: pop its return address */
        return;
    }
    XB32(FRAME_MS) = ms_since < 1000u ? ms_since : ms;
    ms_since = 0;
    sub_000A36C0_gen();
    XB32(FRAME_MS) = ms;
}

/* sub_00071140 (results) draws a panel each frame and moves
 * a whole number (+0x2E04 toward +0x2E08) by gap * frame ms / 200 rounded
 * toward 0, so it stops short by up to 200 / ms (12 at 60 fps, 199 at 1 ms
 * frames). It is drawn every frame, but sees the ms of the 60 Hz frames only:
 * those since the last one on the frames where one falls due, 0 on the
 * others. */
extern void sub_00071140_gen(void);

void sub_00071140(void)
{
    static uint32_t ms_since;
    uint32_t ms = XB32(FRAME_MS);

    ms_since += ms;
    if (f60_update()) {
        XB32(FRAME_MS) = ms_since < 1000u ? ms_since : ms;
        ms_since = 0;
    } else {
        XB32(FRAME_MS) = 0u;
    }
    sub_00071140_gen();
    XB32(FRAME_MS) = ms;
}

static int slide_log(void)
{
    static int log = -1;

    if (log < 0) {
        const char *v = getenv("RECOMP_SLIDE_LOG");
        log = v && *v && strcmp(v, "0");
    }
    return log;
}

/* ── Challenge Mode slides at any frame rate ─────────────────────────────
 *
 * Challenge Mode's two screens, the groups (sub_000223E0, offset at
 * 0x00334F38) and a group's challenges (sub_00022E00, 0x00334F3C), slide in
 * and out. Each frame the game multiplies the offset by max(frame ms, 10) /
 * 100 on the way in and by max(frame ms, 10) / 10 on the way out. At 60 Hz
 * that is 1/6 and 5/3 a frame. Above it the slide in takes as many frames, so
 * less time, and from 100 fps the slide out stands still until the screen
 * goes.
 *
 * In frames shorter than 60 Hz's the offset is given the factor for the time
 * that passed instead: (1/6 or 5/3) ^ (ms * 60 / 1000). At 60 fps and below
 * the game's own steps are kept. The states are the list in the first argument,
 * from the index in the second. RECOMP_SLIDE_LOG=1 prints the offsets. */
extern void sub_000223E0_gen(void);
extern void sub_00022E00_gen(void);

static void slide(void (*body)(void), uint32_t at, uint32_t state_in, int steps_last)
{
    uint32_t list = XB32(g_esp + 4u) + 4u + 4u * XB32(g_esp + 8u);
    uint32_t ms = XB8(CLOCK_PAUSED) ? 0u : XB32(FRAME_MS);
    int in = XB32(list) == state_in;
    int out = XB32(list) == state_in + 1u && XB32(list + 4u) == 1u;
    float was = XBF(at);

    if ((in || out) && ms < 16u) {
        float now = was * (float)pow(in ? 1.0 / 6.0 : 5.0 / 3.0, ms * 0.06);

        if (out && steps_last) {              /* drawn, then multiplied */
            body();
            XBF(at) = now;
        } else {                              /* multiplied, then drawn */
            XBF(at) = now * (in ? 100.0f : 10.0f) / (float)(ms > 10u ? ms : 10u);
            body();
        }
    } else {
        body();
    }
    if (slide_log() && (in || out) && (out || XBF(at) > 0.5f))
        fprintf(stderr, "[SLIDE] %08X %s %.3f at %u ms, frame %u ms\n",
                at, in ? "in" : "out", XBF(at), XB32(CLOCK_MS), ms);
}

void sub_000223E0(void) { slide(sub_000223E0_gen, 0x00334F38u, 2u, 0); }
void sub_00022E00(void) { slide(sub_00022E00_gen, 0x00334F3Cu, 1u, 1); }

/* ── Quest Mode at 60 fps ────────────────────────────────────────────────
 *
 * Quest Mode (sub_000DB420, once a frame) never asks the clock. Its city, its
 * talks and its characters move by a fixed step a frame in about a hundred
 * places: the camera, the lights, the glow, blinking, fades and waits. At
 * 655 fps all of it ran 11 times too fast (the user's recording, 2026-12-22).
 *
 * So those screens are shown at 60 fps, as on the console, whatever the frame
 * rate is set to. The wait is where the main loop starts a frame, before the
 * clock and the controllers are read, so it adds no input latency.
 *
 * The state is the list in the first argument, from the index in the second.
 * Left at the frame rate chosen: loading (1, 2) and what other modes use too
 * and keeps time (5 and 16 to 21: menus, song choice, the song at 19, its
 * results). There only the two counters the function itself steps every frame
 * are held to 60 Hz. RECOMP_SLIDE_LOG=1 prints the state and frames. */
typedef struct host_timer host_timer;
extern host_timer *host_timer_create(int kind);
extern int64_t host_time_ns(void);
extern int  host_timer_wait_until(host_timer *t, int64_t deadline_ns, uint32_t cap_ms);
extern int  xbox_GuestLockDrop(void);
extern void xbox_GuestLockRestore(int held);
extern int  xbox_Nv2aFlipGateRate(void);      /* the menu's frame rate, 0 for no limit */
extern void sub_000DB420_gen(void);
extern void sub_001A2BD0_gen(void);

static int g_quest_60;                        /* the last frame was one of those screens */

void sub_000DB420(void)
{
    enum { FREE = 1 << 1 | 1 << 2 | 1 << 5 | 0x3F << 16 };
    static uint32_t frames, since;
    uint32_t obj = g_ecx, state = XB32(XB32(g_esp + 4u) + 4u + 4u * XB32(g_esp + 8u));
    uint32_t a = XB32(obj + 0x120Cu), b = XB32(obj + 0x1214u);
    int free_rate = state < 32u && (FREE >> state & 1);

    sub_000DB420_gen();
    g_quest_60 = !free_rate;
    if (free_rate && state != 1u && !f60_update()) {
        XB32(obj + 0x120Cu) = a;
        XB32(obj + 0x1214u) = b;
    }
    frames++;
    if (slide_log() && XB32(CLOCK_MS) - since >= 1000u) {
        fprintf(stderr, "[SLIDE] quest state %u: %u frames in %u ms, counter %.3f\n",
                state, frames, XB32(CLOCK_MS) - since, XBF(obj + 0x120Cu));
        frames = 0;
        since = XB32(CLOCK_MS);
    }
}

/* The clock's update, the first thing in each of the main loop's frames. */
void sub_001A2BD0(void)
{
    static host_timer *timer;
    static int64_t next;
    const int64_t period = 1000000000LL / 60;
    int rate = xbox_Nv2aFlipGateRate();

    if (g_quest_60 && (rate == 0 || rate > 60)) {
        int64_t now = host_time_ns();

        if (!timer)
            timer = host_timer_create(1);     /* HOST_TIMER_ANY */
        if (timer && now < next) {
            int held = xbox_GuestLockDrop();

            host_timer_wait_until(timer, next, 250);
            xbox_GuestLockRestore(held);
            now = host_time_ns();
        }
        next = now - next < period ? next + period : now + period;
    }
    g_quest_60 = 0;
    sub_001A2BD0_gen();
}

/* The song choice's background (sub_0006F8D0) scrolls half a pixel a frame, 0
 * to 43 and round again. The step is taken back between 60 Hz frames. */
extern void sub_0006F8D0_gen(void);

void sub_0006F8D0(void)
{
    if (!f60_update())
        XBF(0x00347F20u) -= 0.5f;
    sub_0006F8D0_gen();
}

/* ── Edit Mode at any frame rate ─────────────────────────────────────────
 *
 * The game has two chart editors, the same code over two objects (the second
 * is new in this game): sub_000C9B50 ([0x0035F30C]) and sub_001541A0
 * ([0x00360A0C]), ecx the editor. Each updates its chart once a frame and
 * counts frames throughout. Moving the cursor sets a 16-bit pixel offset and a
 * step; the scroll function then takes step * zoom off the offset a frame.
 * Also counted in frames: the held thumbstick, the zoom, a held arrow becoming
 * a freeze arrow, a held clear button and a pause in input.
 *
 * In frames shorter than 60 Hz's the scroll takes the part of its step that is
 * due, and the rest moves only on frames where a 60 Hz one falls due. Presses
 * are read every frame. At 60 fps and below all of it runs as it was.
 * RECOMP_SLIDE_LOG=1 prints the offsets and the held-arrow count. */
extern void sub_000C9B50_gen(void);           /* editor 1: update (ret 8) */
extern void sub_000C6850_gen(void);           /* scroll */
extern void sub_000C2B00_gen(void);           /* scroll, the other zoom */
extern void sub_000C27A0_gen(void);           /* zoom */
extern void sub_001541A0_gen(void);           /* editor 2: update (ret 0x10) */
extern void sub_0014EC60_gen(void);           /* scroll */
extern void sub_0014EA70_gen(void);           /* zoom */
extern void sub_001B19C0_gen(void);

typedef struct {
    uint32_t ptr, clear;                      /* the editor; the clear button's count */
    uint32_t offset, step, held, held_on, pause, row;
    double   rem;
} Editor;
static Editor g_editor[2] = {
    { 0x0035F30Cu, 0x0035F358u, 0xED93Cu, 0xED93Eu, 0xED928u, 0xED92Fu, 0xED86Cu, 0xED89Cu, 0.0 },
    { 0x00360A0Cu, 0x00360A58u, 0xF1EC8u, 0xF1ECAu, 0xF1EB4u, 0xF1EBBu, 0xF1DF8u, 0xF1E28u, 0.0 },
};

static int g_stick_off;                       /* the editor reads a centred stick */

static void edit_scroll(Editor *e, void (*body)(void), int to_zero)
{
    uint32_t ed = XB32(e->ptr), ms = XB32(FRAME_MS);
    uint8_t step = (uint8_t)XB8(ed + e->step);
    int16_t was = (int16_t)XB16(ed + e->offset), now;
    double px = step * (ms * 0.06) + e->rem;
    int k = (int)floor(px + 0.5);

    g_stick_off = 0;
    if (ms >= 16u) {
        e->rem = 0.0;
        body();
    } else {
        e->rem = px - k;
        if (k <= 0) {
            g_esp += 4;                       /* not called: pop its return address */
            return;
        }
        XB8(ed + e->step) = (int8_t)k;
        body();
        XB8(ed + e->step) = (int8_t)step;
        now = (int16_t)XB16(ed + e->offset);
        if (to_zero && ((was > 0 && now < 0) || (was < 0 && now > 0)))
            XB16(ed + e->offset) = 0;
        if (now == was)
            e->rem = 0.0;                     /* at rest */
    }
    if (slide_log() && (int16_t)XB16(ed + e->offset) != was)
        fprintf(stderr, "[SLIDE] edit %d -> %d row %u at %u ms, frame %u ms\n", was,
                (int16_t)XB16(ed + e->offset), XB16(ed + e->row), XB32(CLOCK_MS), ms);
}

void sub_000C6850(void) { edit_scroll(&g_editor[0], sub_000C6850_gen, 1); }
void sub_000C2B00(void) { edit_scroll(&g_editor[0], sub_000C2B00_gen, 0); }
void sub_0014EC60(void) { edit_scroll(&g_editor[1], sub_0014EC60_gen, 1); }

static void edit_zoom(void (*body)(void))
{
    if (f60_update())
        body();
    else
        g_esp += 4;
}

void sub_000C27A0(void) { edit_zoom(sub_000C27A0_gen); }
void sub_0014EA70(void) { edit_zoom(sub_0014EA70_gen); }

/* A thumbstick's axis (port, stick, axis, mode; ret 0x10). */
void sub_001B19C0(void)
{
    if (g_stick_off) { g_eax = 0; g_esp += 4u + 0x10u; }
    else sub_001B19C0_gen();
}

static void edit_update(Editor *e, void (*body)(void))
{
    uint32_t ed = g_ecx, pause = XB32(ed + e->pause);
    uint16_t clear = XB16(e->clear);
    int tick = f60_update();

    g_stick_off = !tick;
    body();
    g_stick_off = 0;
    if (!tick) {                              /* take this frame's counts back */
        XB32(ed + e->held) -= 1u;
        if ((int32_t)pause > 0 && XB32(ed + e->pause) == pause - 1u)
            XB32(ed + e->pause) = pause;
        if (clear && XB16(e->clear) == (uint16_t)(clear + 1u))
            XB16(e->clear) = clear;           /* from 0 it acts once, then counts */
    }
    if (slide_log() && XB8(ed + e->held_on))
        fprintf(stderr, "[SLIDE] arrow held %u at %u ms\n", XB32(ed + e->held), XB32(CLOCK_MS));
}

void sub_000C9B50(void) { edit_update(&g_editor[0], sub_000C9B50_gen); }
void sub_001541A0(void) { edit_update(&g_editor[1], sub_001541A0_gen); }

/* ── Smooth note scrolling (smooth_scroll; RECOMP_SMOOTH_SCROLL) ──────────
 *
 * sub_00095D90 runs once a frame in play: the song's sample position
 * (sub_00028200) becomes a whole tick (samples * 150 / 44100, less twice the
 * timing offset), and sub_00095BA0 turns that into the beat position the
 * notes are drawn from. So the arrows move in steps of 1/150 s, unevenly at
 * 60 Hz: two steps on some frames and three on others.
 *
 * The original runs first and its tick is kept. Then the beat position alone
 * is worked out again from the exact sample position, without the rounding,
 * in the segment sub_00095BA0 picks. It never goes back (the original's own
 * rule), so the song's events, which act on what it passed since last frame,
 * each happen once.
 *
 * While no music plays, the original adds frame ms * 3 / 20 ticks and one
 * more on every other frame: right on average at 60 Hz (2.5 a frame), too
 * fast above it (at 1,000 fps, 500 a second instead of 150). There it is
 * given the whole ticks due, the remainder kept. */
extern void sub_00095D90_gen(void);
extern void sub_00028200_gen(void);

static int32_t g_samples;
static int g_samples_read;
static double g_song_exact;                   /* this frame's song time, ticks */

void sub_00028200(void)
{
    uint32_t ret = XB32(g_esp);

    sub_00028200_gen();                       /* the music's sample position */
    if (ret == 0x00095DC0u) {                 /* asked by sub_00095D90 */
        g_samples = (int32_t)g_eax;
        g_samples_read = 1;
    }
}

/* The beat position at a song time, unrounded. 0: leave the game's. */
static int beat_exact(uint32_t obj, double at, double *pos)
{
    uint32_t tab = obj + 4u, beats = XB32(tab + 8u), ticks = XB32(tab + 0x18u);
    int32_t n = (int32_t)XB32(tab), t = (int32_t)floor(at), k, last = 0, t0, t1, b0, b1;

    if (n < 2 || !beats || !ticks)
        return 0;
    if (t < (int32_t)XB32(ticks))
        k = 0;
    else {
        for (k = 0; k < n - 1; k++) {
            t0 = (int32_t)XB32(ticks + 4u * (uint32_t)k);
            t1 = (int32_t)XB32(ticks + 4u * (uint32_t)k + 4u);
            if (t1 != t0)
                last = k;
            if (t0 <= t && t < t1)
                break;
        }
        if (k >= n - 1)
            k = last;
    }
    t0 = (int32_t)XB32(ticks + 4u * (uint32_t)k);
    t1 = (int32_t)XB32(ticks + 4u * (uint32_t)k + 4u);
    b0 = (int32_t)XB32(beats + 4u * (uint32_t)k);
    b1 = (int32_t)XB32(beats + 4u * (uint32_t)k + 4u);
    if (t1 == t0)
        return 0;
    *pos = (double)b0 + (double)(b1 - b0) * (at - (double)t0) / (double)(t1 - t0);
    return 1;
}

void sub_00095D90(void)
{
    static uint32_t owed;                     /* 1/20 ticks, while no music plays */
    uint32_t obj = g_ecx, ms = XB32(FRAME_MS), count = XB32(PLAY_FRAMES), p, whole = 0;
    int32_t before = (int32_t)XB32(obj + 0x4Cu), tick, now, prev;
    int timed = !XB8(CLOCK_PAUSED) && ms < 1000u && (ms < 14u || g_smooth_scroll);
    double pos;

    if (timed) {
        owed += ms * 3u;
        whole = owed / 20u;
        owed %= 20u;
        XB32(FRAME_MS) = (whole * 20u + 2u) / 3u;       /* * 3 / 20 is whole again */
        XB32(PLAY_FRAMES) = 0;
    }
    g_samples_read = 0;
    sub_00095D90_gen();
    XB32(FRAME_MS) = ms;
    XB32(PLAY_FRAMES) = count;

    tick = (int32_t)XB32(obj + 0x4Cu);
    if (g_samples_read)
        g_song_exact = (double)g_samples * 150.0 / 44100.0 - 2.0 * (double)XB8(TIMING_OFFSET);
    else if (timed && tick == before + (int32_t)whole)
        g_song_exact = (double)tick + (double)owed / 20.0;
    else
        g_song_exact = (double)tick;
    /* The tick is held when the music's cursor is behind it. */
    if (g_song_exact < (double)tick)
        g_song_exact = (double)tick;
    else if (g_song_exact >= (double)tick + 1.0)
        g_song_exact = (double)tick + 0.999;

    if (!g_smooth_scroll || !beat_exact(obj, g_song_exact, &pos))
        return;
    prev = (int32_t)XB32(obj + 0x58u);
    now = (int32_t)floor(pos + 0.5);
    if (now < prev)
        now = prev;
    XB32(obj + 0x54u) = (uint32_t)now;
    for (p = 0; p < PLAYERS; p++)
        if (player_type(p) == 3u)
            return;                           /* a remote player: their own clock */
    for (p = 0; p < PLAYERS; p++)
        XB32(obj + 0x84u + 0x18u * p) = (uint32_t)now;
    if (now > (int32_t)XB32(obj + 0x6Cu))
        XB32(obj + 0x6Cu) = (uint32_t)now;
}

/* ── Judging at the press, exact step timing ─────────────────────────────
 * (instant_judge, RECOMP_INSTANT_JUDGE; exact_timing, RECOMP_EXACT_TIMING)
 *
 * The game's judging, sub_000A69F0, in ticks. A press is graded by press -
 * note (sub_000A3070): Perfect (4) -5..+6, Great (3) -14..+13, Good (2)
 * -20..+19, Almost (1) -24..+29, else 0. Its first loop stores the tick as the
 * press of the earliest note on those arrows that is not final, on the frame
 * it is made; a later press replaces it while the note is not final. Its
 * second loop scores and shows the note once (sub_000A4DD0) when the result is
 * final: the frame after a Perfect or a late press, else 7, 14 or 20 ticks
 * after the note for an early Great, Good or Almost.
 *
 * Unlike Ultramix 2, a press is stored where it was made. So the original's
 * first loop is kept as it is, and with either option on, for players here
 * only, the hook takes over the scoring call:
 *
 *  - exact_timing: the press stored becomes the note's tick plus the exact
 *    difference rounded to the nearest tick. The note's exact time is from
 *    its beat, the press's from the sample position. The whole-tick windows
 *    then end where they do on average on the console on every note, at any
 *    tempo.
 *  - instant_judge: the first press in a note's window is final, and the note
 *    is scored and shown on that frame. The next note on the arrow can then be
 *    hit in its whole window (open_next_notes).
 *
 * Challenge Mode (mode 4) scores every note at the end of its window, then
 * counts its combo (sub_000A4BF0) and shows both (sub_000A0FC0, sub_000A1000).
 * sub_000A4DD0 asks the challenge's rules about the grades, which go by totals
 * or the note alone, so it can run at the press; the three rules that keep the
 * life bar low (48, 71, 72) also go by the order, and with one of them a hit
 * waits while an earlier note can still be hit. sub_000A4BF0 asks the rules
 * about the combo: the hook calls it with the score, but always in the order
 * of the notes. Without instant_judge the original's calls there are kept.
 *
 * The hook calls sub_000A4DD0 after the original and drops the original's own
 * call for those notes. Misses, freezes and other players stay the original's.
 * Left to the console's judging whatever the options: the versus kind 5, where
 * the original counts hits right after its own call. */
extern void sub_000A69F0_gen(void);
extern void sub_000A4DD0_gen(void);
extern void sub_000A4BF0_gen(void);
extern void sub_000A0FC0_gen(void);
extern void sub_000A1000_gen(void);

enum { MAX_NOTES = 16384, NEAR = 256 };
typedef struct {
    int      on;
    uint32_t notes, count, lo;                /* lo: notes before it are done with */
    int32_t  last_now;
    float    pressed[16];
    uint32_t first;                           /* was[]: the presses from this note */
    uint32_t was[NEAR];                       /* on, before the original ran */
    uint8_t  fired[MAX_NOTES];                /* scored by the hook */
    uint8_t  waited[MAX_NOTES];               /* held back for an earlier note */
    int      opened;                          /* notes open_next_notes has open */
    uint32_t open_rec[8];
    int8_t   open_was[8];
    uint8_t  combo[MAX_NOTES];                /* Challenge Mode: combo counted, 2 by the original */
    int      combo_shown;                     /* the original's next is dropped */
} Judge;
static Judge g_judge[PLAYERS];
static int g_judge_own;                       /* the original runs under the hook */

static int grade_diff(int32_t d)
{
    return d < -24 ? -1 : (d >= -5 && d <= 6) ? 4 : (d >= -14 && d <= 13) ? 3
         : (d >= -20 && d <= 19) ? 2 : d <= 29 ? 1 : 0;
}

/* sub_000A3070: the note's own limits come first. */
static int note_grade(uint32_t rec)
{
    uint32_t press = XB32(rec + NOTE_PRESS);
    int32_t d = (int32_t)(press - XB32(rec + NOTE_TICK));

    if (press == 0xFFFFFFFFu || d < (int32_t)XB8(rec + NOTE_EARLY))
        return -1;
    return d > (int32_t)XB8(rec + NOTE_LATE) ? 0 : grade_diff(d);
}

static int challenge_mode(void)
{
    return XB32(XB32(SESSION_PTR) + 4u) == 4u;
}

/* Whether the hook scores the hits, and not the original. */
static int hook_scores(void)
{
    return g_instant_judge || !challenge_mode();
}

/* The original scores a stored press on the first frame after this tick. */
static int32_t final_after(uint32_t rec, int grade)
{
    int32_t note = (int32_t)XB32(rec + NOTE_TICK), press = (int32_t)XB32(rec + NOTE_PRESS);
    int32_t last = note + (int32_t)XB8(rec + NOTE_LATE), at;

    if (challenge_mode())
        return last;
    at = grade == 4 || press >= note ? press
       : note + (grade == 3 ? 6 : grade == 2 ? 13 : 19);
    return at < last ? at : last;
}

/* A note's exact time from its beat; its own tick where that does not round
 * down to it. */
static double note_exact(uint32_t obj, uint32_t rec)
{
    uint32_t tab = obj + 4u, beats = XB32(tab + 8u), ticks = XB32(tab + 0x18u);
    int32_t n = (int32_t)XB32(tab), k;
    int32_t beat = (int32_t)XB32(rec + NOTE_BEAT), tick = (int32_t)XB32(rec + NOTE_TICK);

    for (k = 0; k < n - 1; k++) {
        int32_t b0 = (int32_t)XB32(beats + 4u * (uint32_t)k);
        int32_t b1 = (int32_t)XB32(beats + 4u * (uint32_t)k + 4u);
        int32_t t0 = (int32_t)XB32(ticks + 4u * (uint32_t)k);
        int32_t t1 = (int32_t)XB32(ticks + 4u * (uint32_t)k + 4u);

        if (b1 > b0 && beat >= b0 && (beat < b1 || k + 2 == n)) {
            double x = (double)t0 + (double)(beat - b0) * (double)(t1 - t0) / (double)(b1 - b0);
            return x >= (double)tick && x < (double)tick + 1.0 ? x : (double)tick;
        }
    }
    return (double)tick;
}

/* An arrow has two buttons on a controller, the D-pad and a face button (X
 * left, A down, Y up, B right), and the game reads the two as one arrow. So
 * with one of them already down (a D-pad held into a diagonal by the thumb
 * on a freeze arrow), pressing the other was no press at all, and the note
 * could not be hit. Here the second button down counts as a new press, as
 * StepMania counts each button, for every player on this machine. Option
 * both_buttons (RECOMP_BOTH_BUTTONS, default on; off in the Original Game
 * preset).
 *
 * The buttons are the game's own record of each controller, as it read them
 * this frame: 0xBC bytes a port from [[0x00363394] + 4] + 4 (+0 u16 buttons,
 * +2 the analog ones, down above 30, +0x84 type, 2 a dance pad). The ports are
 * those sub_000A2C00 makes the arrows from: the player's (session +0x50 +
 * 0x50*p) with 4 arrows; with 8 the two at 0x00320850 + 16*p, four arrows
 * each, or by the game's double setting [0x0033624A] 2 the player's own, its
 * thumbsticks the other four; with 12 the first three there, with 16 all four.
 * In the other double settings the D-pad and the face buttons are different
 * arrows, so nothing is added; nor on a dance pad, or with the game's face
 * buttons off ([0x0033624C]), where the game reads the D-pad alone. */
enum { PAD_MANAGER_PTR = 0x00363394, PAD_SIZE = 0xBC, PORT_TABLE = 0x00320850 };

static uint16_t second_button(uint32_t p)
{
    static const uint16_t dpad[4] = { 0x0004u, 0x0002u, 0x0001u, 0x0008u };
    static const uint8_t face[4] = { 2u, 0u, 3u, 1u };   /* X A Y B */
    static uint8_t prev[PLAYERS][4];
    uint32_t ses = XB32(SESSION_PTR), layout = XB32(ses + 0x154u), k, n, pads;
    uint32_t own = XB32(ses + 0x50u + 0x50u * p), style = (uint8_t)XB8(0x0033624Au);
    uint16_t extra = 0;

    pads = layout == 0u ? 1u : layout == 1u ? (style == 0u ? 2u : style == 2u ? 1u : 0u)
         : layout == 2u ? 3u : 4u;
    for (n = 0; n < pads; n++) {
        uint32_t port = pads == 1u ? own : XB32(PORT_TABLE + 16u * p + 4u * n);
        uint32_t pad = XB32(XB32(PAD_MANAGER_PTR) + 4u) + 4u + PAD_SIZE * port;
        uint8_t cur = 0, now;

        if (port >= 4u || XB32(pad + 0x84u) == 2u || !XB8(0x0033624Cu)) {
            prev[p][n] = 0;
            continue;
        }
        for (k = 0; k < 4u; k++) {
            if (XB16(pad) & dpad[k]) cur |= (uint8_t)(1u << k);
            if ((uint8_t)XB8(pad + 2u + face[k]) > 30u) cur |= (uint8_t)(0x10u << k);
        }
        now = (uint8_t)(cur & ~prev[p][n]);
        for (k = 0; k < 4u; k++) {
            uint8_t d = (uint8_t)(1u << k), f = (uint8_t)(0x10u << k);
            if (((now & d) && (prev[p][n] & f)) || ((now & f) && (prev[p][n] & d)))
                extra |= (uint16_t)(1u << (4u * n + k));
        }
        prev[p][n] = cur;
    }
    return g_both_buttons ? extra : 0u;
}

/* Two notes on an arrow whose windows overlap: when the chart is loaded
 * (sub_000A4750) the game ends the first one's window and starts the second's
 * halfway through the overlap, so a press between them has one owner. It holds
 * after the first note is hit too: with notes 42 ticks apart the second opens
 * 18 ticks early, not 24, and a press before that was no press at all, a Boo
 * (the user's Challenge Mode, 2026-12-21). Judging at the press, the first note
 * is done with once it is hit, so the second gets its whole early window, as
 * ITGMania gives a press to the nearest note not judged yet. While the first
 * is still open the game's halves stand.
 *
 * Opened for the original's run only, and kept if a press was stored. A jump
 * waits until the first note's press is no longer live (84 ms), or that
 * press would count as one of its arrows. */
static void open_next_notes(Judge *j, int32_t now)
{
    uint32_t i, k;

    j->opened = 0;
    if (!g_instant_judge)
        return;
    for (i = j->lo; i < j->count && j->opened < 8; i++) {
        uint32_t rec = j->notes + NOTE_SIZE * i;
        int32_t note = (int32_t)XB32(rec + NOTE_TICK);
        uint16_t m = XB16(rec);
        int open = 1;

        if (now < note - 24)
            break;
        if (!m || XB32(rec + NOTE_PRESS) != 0xFFFFFFFFu || now >= note + (int32_t)XB8(rec + NOTE_EARLY))
            continue;
        for (k = i; open && k-- > j->lo;) {
            uint32_t was = j->notes + NOTE_SIZE * k;

            if (note - (int32_t)XB32(was + NOTE_TICK) > 24 + 29)
                break;
            if (XB16(was) & m)
                open = (j->fired[k] || j->waited[k]) &&
                       (!(m & (m - 1)) || now - (int32_t)XB32(was + NOTE_PRESS) > 14);
        }
        if (open) {
            j->open_rec[j->opened] = rec;
            j->open_was[j->opened++] = XB8(rec + NOTE_EARLY);
            XB8(rec + NOTE_EARLY) = -24;
        }
    }
}

static void close_next_notes(Judge *j)
{
    while (j->opened > 0) {
        uint32_t rec = j->open_rec[--j->opened];

        if (XB32(rec + NOTE_PRESS) == 0xFFFFFFFFu)
            XB8(rec + NOTE_EARLY) = j->open_was[j->opened];
    }
}

static void judge_before(uint32_t obj, uint32_t p)
{
    Judge *j = &g_judge[p];
    uint32_t blk = obj + 0xDCu + 0x90u * p, clock = obj + 0x7Cu + 0x18u * p, i;
    uint32_t notes = XB32(obj + 0x320u + 0xDCu * p), end = XB32(obj + 0x324u + 0xDCu * p);
    uint32_t count = notes && end > notes ? (end - notes) / NOTE_SIZE : 0u;
    int32_t now = (int32_t)XB32(clock), prev = (int32_t)XB32(clock + 4u);

    if (!j->on || j->notes != notes || j->count != count || now < j->last_now) {
        /* A new song, or an option just turned on: what the original has
         * shown already is done. */
        memset(j, 0, sizeof *j);
        j->notes = notes;
        j->count = count;
        for (i = 0; i < count && i < MAX_NOTES; i++) {
            uint32_t rec = notes + NOTE_SIZE * i;
            int g = note_grade(rec);
            if (g >= 1 && final_after(rec, g) < prev)
                j->fired[i] = 1;
            j->combo[i] = (int32_t)XB32(rec + NOTE_TICK) + (int32_t)XB8(rec + NOTE_LATE) < prev;
        }
    }
    j->on = count > 0 && count <= MAX_NOTES;
    j->last_now = now;
    if (!j->on)
        return;
    j->first = j->lo;
    for (i = 0; i < NEAR; i++)
        j->was[i] = j->first + i < count ? XB32(notes + NOTE_SIZE * (j->first + i) + NOTE_PRESS) : 0u;
    for (i = 0; i < 16u; i++)
        j->pressed[i] = XBF(blk + 0x50u + 4u * i);
    open_next_notes(j, now);
}

/* Calls a function of the game that pops its n arguments. */
static void call_game(void (*fn)(void), uint32_t ecx, const uint32_t *arg, int n)
{
    uint32_t r[8] = { g_eax, g_ecx, g_edx, g_ebx, g_esp, g_ebp, g_esi, g_edi };

    while (n > 0) {
        g_esp -= 4; XB32(g_esp) = arg[--n];
    }
    g_esp -= 4; XB32(g_esp) = 0;              /* a return address its ret pops */
    g_ecx = ecx;
    fn();
    g_eax = r[0]; g_ecx = r[1]; g_edx = r[2]; g_ebx = r[3];
    g_esp = r[4]; g_ebp = r[5]; g_esi = r[6]; g_edi = r[7];
}

/* Challenge Mode: shows a note's grade, or its combo once that is counted. A
 * note that a rule does not count (flag 8) is not shown, as in the original. */
enum { HUD_PTR = 0x0035EE48 };

static void challenge_show(uint32_t obj, uint32_t p, uint32_t i, uint32_t rec, int combo)
{
    uint32_t a[4] = { p, i, (uint32_t)note_grade(rec),
                      (int32_t)XB32(rec + NOTE_PRESS) < (int32_t)XB32(rec + NOTE_TICK) };

    if (XB8(rec + NOTE_FLAGS) & 8)
        return;
    if (combo) {
        a[1] = XB32(obj + 0x364u + 0xDCu * p);
        call_game(sub_000A1000_gen, XB32(HUD_PTR), a, 2);
    } else {
        call_game(sub_000A0FC0_gen, XB32(HUD_PTR), a, 4);
    }
}

static void judge_after(uint32_t obj, uint32_t p)
{
    Judge *j = &g_judge[p];
    uint32_t blk = obj + 0xDCu + 0x90u * p, ses = XB32(SESSION_PTR), i, b;
    uint32_t layout = XB32(ses + 0x154u), cols = layout == 0u ? 4u : layout == 1u ? 8u : layout == 2u ? 12u : 16u;
    int32_t now = j->last_now;
    int challenge = challenge_mode(), in_order = 0, open = 0, combo_open = 0, out = 0;

    if (!j->on)
        return;
    close_next_notes(j);
    if (challenge)                            /* rules 48, 71 and 72 */
        in_order = (XB32(ses + 0x220u) & 0x10000u) || (XB32(ses + 0x224u) & 0x180u);
    if (XB32(ses + 4u) == 1u) {
        /* Out of a versus game: the original scores nothing more for them. */
        uint32_t kind = XB32(ses + 0x214u);

        if (kind == 7u) {                     /* one life bar for all */
            out = (int32_t)XB32(obj + 0x6C4u) <= 0;
        } else {
            int32_t at = (int32_t)XB32(obj + (kind == 2u ? 0x3F4u : 0x3A0u) + 0xDCu * p);
            out = at != 0 && at < (int32_t)XB32(obj + (kind == 2u ? 0x68u : 0x70u));
        }
    }
    for (b = 0; b < 16u; b++)
        XBF(blk + 0x50u + 4u * b) = j->pressed[b];
    for (i = j->lo; i < j->count; i++) {
        uint32_t rec = j->notes + NOTE_SIZE * i;
        int32_t note = (int32_t)XB32(rec + NOTE_TICK);
        uint16_t m = XB16(rec);
        int g;

        if (now < note - 24)
            break;
        g = m ? note_grade(rec) : 0;
        if (g >= 1 && !j->fired[i] && g_exact_timing && (int32_t)XB32(rec + NOTE_PRESS) == now &&
            i - j->first < NEAR && j->was[i - j->first] != (uint32_t)now) {
            /* Stored on this frame. Kept inside the window it was let into. */
            int32_t d = (int32_t)floor(g_song_exact - note_exact(obj, rec) + 0.5);
            int32_t lo = (int32_t)XB8(rec + NOTE_EARLY), hi = (int32_t)XB8(rec + NOTE_LATE);

            if (lo < -24) lo = -24;
            if (hi > 29) hi = 29;
            XB32(rec + NOTE_PRESS) = (uint32_t)(note + (d < lo ? lo : d > hi ? hi : d));
            g = note_grade(rec);
        }
        if (in_order && open && g >= 1 && !j->fired[i]) {
            j->waited[i] = 1;
        } else if (g >= 1 && !j->fired[i] && hook_scores() &&
                   (g_instant_judge || now > final_after(rec, g))) {
            j->fired[i] = 1;
            if (!out) {
                const uint32_t a[3] = { p, i, cols };

                call_game(sub_000A4DD0_gen, obj, a, 3);
                if (challenge)
                    challenge_show(obj, p, i, rec, 0);
                if (g >= 3 && !j->waited[i])  /* as the original: the press is used up */
                    for (b = 0; b < cols; b++)
                        if (m & (1u << b))
                            XBF(blk + 0x50u + 4u * b) = 0.0f;
            }
        }
        /* A miss (0) was scored by the original, which ran before this. */
        if (m && (g >= 1 ? !j->fired[i] : g < 0 && now <= note + 29))
            open = 1;
        if (challenge && m && !j->combo[i]) {
            if (g >= 1 && j->fired[i] && !combo_open && hook_scores()) {
                const uint32_t a[3] = { p, i, cols };

                j->combo[i] = 1;
                call_game(sub_000A4BF0_gen, obj, a, 3);
                challenge_show(obj, p, i, rec, 1);
            } else {
                combo_open = 1;
            }
        }
        if (i == j->lo && now > note + 41 && (g < 1 || j->fired[i]))
            j->lo++;
    }
}

void sub_000A69F0(void)
{
    uint32_t obj = g_ecx, ses = XB32(SESSION_PTR), p;
    int own = (g_instant_judge || g_exact_timing) &&
              !(XB32(ses + 4u) == 1u && XB32(ses + 0x214u) == 5u);
    int used[PLAYERS];

    for (p = 0; p < PLAYERS; p++) {
        used[p] = own && player_type(p) == 1u;
        if (used[p])
            judge_before(obj, p);
    }
    g_judge_own = own;
    sub_000A69F0_gen();
    g_judge_own = 0;
    for (p = 0; p < PLAYERS; p++) {
        int32_t now = (int32_t)XB32(obj + 0x7Cu + 0x18u * p);

        if (used[p])
            judge_after(obj, p);
        else if (g_judge[p].on && (now > g_judge[p].last_now + 60 || now < g_judge[p].last_now))
            g_judge[p].on = 0;                /* turned off: nothing it scored is left */
    }
}

/* Scores a note: ecx the play object; player, note and number of arrows on
 * the stack (ret 0xC). The original's call for a press the hook scores is
 * dropped. */
void sub_000A4DD0(void)
{
    if (XB32(g_esp) == 0x000A70C8u) {
        uint32_t p = XB32(g_esp + 4u), i = XB32(g_esp + 8u);

        if (p < PLAYERS && g_judge[p].on && i < g_judge[p].count &&
            g_judge[p].notes == XB32(g_ecx + 0x320u + 0xDCu * p) &&
            (g_judge[p].fired[i] ||
             (g_judge_own && hook_scores() && player_type(p) == 1u &&
              note_grade(g_judge[p].notes + NOTE_SIZE * i) >= 1))) {
            g_esp += 4u + 0xCu;
            return;
        }
    }
    sub_000A4DD0_gen();
}

/* Challenge Mode: the original's count of a combo, and its showing of a grade
 * and then of the combo, at the end of a note's window. Dropped for what the
 * hook has counted or shown. */
void sub_000A4BF0(void)
{
    uint32_t p = XB32(g_esp + 4u), i = XB32(g_esp + 8u);

    if (XB32(g_esp) == 0x000A71B7u && challenge_mode() && p < PLAYERS && g_judge[p].on &&
        i < g_judge[p].count) {
        if (g_judge[p].combo[i]) {
            g_esp += 4u + 0xCu;
            return;
        }
        g_judge[p].combo[i] = 2;
    }
    sub_000A4BF0_gen();
}

void sub_000A0FC0(void)
{
    uint32_t p = XB32(g_esp + 4u), i = XB32(g_esp + 8u);

    if (XB32(g_esp) == 0x000A7208u && p < PLAYERS) {
        Judge *j = &g_judge[p];
        int here = j->on && i < j->count;

        j->combo_shown = here && j->combo[i] == 1;
        if (here && j->fired[i]) {
            g_esp += 4u + 0x10u;
            return;
        }
    }
    sub_000A0FC0_gen();
}

void sub_000A1000(void)
{
    uint32_t p = XB32(g_esp + 4u);

    if (XB32(g_esp) == 0x000A721Fu && p < PLAYERS && g_judge[p].combo_shown) {
        g_judge[p].combo_shown = 0;
        g_esp += 4u + 8u;
        return;
    }
    sub_000A1000_gen();
}

/* The note of a player here that this record is, scored at its press or only
 * waiting to be. */
static int scored_at_press(uint32_t rec)
{
    uint32_t p;

    for (p = 0; p < PLAYERS; p++) {
        const Judge *j = &g_judge[p];
        if (j->on && rec >= j->notes && rec < j->notes + NOTE_SIZE * j->count)
            return j->fired[(rec - j->notes) / NOTE_SIZE] ||
                   (g_instant_judge && j->waited[(rec - j->notes) / NOTE_SIZE]);
    }
    return 0;
}

/* Judging at the press, drawn. sub_0009C900 draws a player's notes: one whose
 * result is final (sub_000A30E0) and Perfect or Great is replaced by its
 * flash, timed from the press, or from after the note for an early Great. At
 * its three questions, a press already made is final now; a long freeze's
 * only from its note on, where the game pins it to the receptor. For an early
 * Great the note's tick reads as the press's while the flash is timed. The
 * judging's own question (000A6BF0): a note scored already takes no other
 * press. */
extern void sub_0009C900_gen(void);
extern void sub_000A3070_gen(void);
extern void sub_000A30E0_gen(void);

static int g_draw_local;
static uint32_t g_tick_at, g_tick_was;

static void tick_back(void)
{
    if (g_tick_at)
        XB32(g_tick_at) = g_tick_was;
    g_tick_at = 0;
}

void sub_0009C900(void)
{
    uint32_t p = XB32(g_esp + 4u);

    g_draw_local = g_instant_judge && p < PLAYERS && player_type(p) == 1u && g_judge[p].on;
    sub_0009C900_gen();
    tick_back();
    g_draw_local = 0;
}

void sub_000A30E0(void)
{
    uint32_t ret = XB32(g_esp), rec = XB32(g_esp + 4u);
    int32_t now = (int32_t)XB32(g_esp + 8u);

    tick_back();
    if ((g_judge_own && ret == 0x000A6BF0u && scored_at_press(rec)) ||
        (g_draw_local && (ret == 0x0009D471u || ret == 0x0009D1EEu ||
                          (ret == 0x0009CEA5u && now >= (int32_t)XB32(rec + NOTE_TICK))) &&
         note_grade(rec) >= 1 && (int32_t)XB32(rec + NOTE_PRESS) <= now)) {
        g_eax = 1;
        g_esp += 4;
        return;
    }
    sub_000A30E0_gen();
}

void sub_000A3070(void)
{
    uint32_t ret = XB32(g_esp), rec = XB32(g_esp + 4u);

    tick_back();
    sub_000A3070_gen();
    if (g_draw_local && g_eax == 3u && (ret == 0x0009D534u || ret == 0x0009D20Cu) &&
        (int32_t)XB32(rec + NOTE_PRESS) < (int32_t)XB32(rec + NOTE_TICK)) {
        g_tick_at = rec + NOTE_TICK;
        g_tick_was = XB32(g_tick_at);
        XB32(g_tick_at) = XB32(rec + NOTE_PRESS);
    }
}

/* The frame's input blocks (sub_000A2C00, between the clock and the judging):
 * an arrow's second button is added, and the step log records them, or a
 * replay sets them (step_log.c). */
extern void sub_000A2C00_gen(void);
void step_log_frame(uint32_t obj, double exact);

void sub_000A2C00(void)
{
    uint32_t obj = g_ecx, p, b;

    sub_000A2C00_gen();
    for (p = 0; p < PLAYERS; p++) {
        uint32_t blk = obj + 0xDCu + 0x90u * p;
        uint16_t extra;

        if (player_type(p) != 1u)
            continue;
        extra = second_button(p);
        if (!extra)
            continue;
        XB16(blk + 6u) |= extra;
        XB16(blk + 2u) |= extra;
        for (b = 0; b < 16u; b++)             /* each arrow's press time, set as the game */
            if (extra & (1u << b))            /* sets it on a press, to +0x10: held now */
                XBF(blk + 0x50u + 4u * b) = XBF(blk + 0x10u + 4u * b);
    }
    step_log_frame(obj, g_song_exact);
}

/* ── Assist sounds on time under Audio sync ─────────────────────────────
 *
 * sub_000970B0 starts the metronome (0x26, 0x27) and the clap (0x28) when the
 * song's tick, plus a fixed lead, reaches a beat or note: after last frame's
 * tick and up to this one's, so once each. With audio_sync the tick is where
 * the listener is, and a sound started now is heard the output's lag later.
 * So it sees both ticks moved forward by that lag. Last frame's end is
 * remembered, so a lag that drifts neither repeats nor skips one. */
extern void sub_000970B0_gen(void);
extern double hle_dsound_heard_lag_ms(void);  /* 0 without audio_sync */

void sub_000970B0(void)
{
    static uint32_t last_obj, last_cur, last_end;
    uint32_t obj = g_ecx, cur0 = XB32(obj + 0x4Cu), prev0 = XB32(obj + 0x50u), cur, prev;
    double lag = hle_dsound_heard_lag_ms();
    uint32_t ahead = lag > 0.0 && lag < 500.0 ? (uint32_t)(lag * 0.15 + 0.5) : 0u;

    cur = cur0 + ahead;
    prev = prev0 + ahead;
    if (obj == last_obj && prev0 == last_cur && (int32_t)(last_end - prev0) >= 0 &&
        (int32_t)(last_end - prev0) <= 150)
        prev = last_end;
    if ((int32_t)(cur - prev) < 0)
        cur = prev;                           /* the lag fell: wait for it */
    last_obj = obj;
    last_cur = cur0;
    last_end = cur;
    XB32(obj + 0x4Cu) = cur;
    XB32(obj + 0x50u) = prev;
    sub_000970B0_gen();
    XB32(obj + 0x4Cu) = cur0;
    XB32(obj + 0x50u) = prev0;
}

/* ── Held-button repeats at their 60 fps rhythm ─────────────────────────
 *
 * The functions that answer "pressed, or held long enough to repeat" for every
 * list, the song wheel and Edit Mode share a table of delays and repeats in
 * ms, six kinds at 0x00320050, (300, 30) to (1250, 1000) (Ultramix 3 had two
 * tables), and a wait starts again at the frame it fired. So at 60 fps it
 * lasts whole frames: 60 ms took 4, 66.7 ms, and 30 ms took 2, 33.3 ms. Above
 * it they took 60 and 30 ms, about 10% quicker.
 *
 * Here the table holds the whole 60 Hz frames each wait took at 60 fps, less
 * 1 ms for the clock's whole-ms jitter, as in Ultramix 1 to 3: at 60 fps it
 * fires on the same frame as before, above 60 at the same time. */
static void repeat_waits(void)
{
    const uint32_t at = 0x00320050u;
    uint32_t i;

    if (XB32(at) != 300u || XB32(at + 4u) != 30u)
        return;                               /* done already */
    for (i = 0; i < 12u; i++)
        XB32(at + 4u * i) = (XB32(at + 4u * i) * 60u + 999u) / 1000u * 1000u / 60u - 1u;
}

/* ── Fast loading (fast_loading; RECOMP_FAST_LOADING) ────────────────────
 *
 * Both of the game's loaders do a step a frame, so a load took as long as it
 * had frames, at 60 fps most of it spent waiting for the next one:
 *   sub_0008C330  a song, before play: ecx the play object, its list of states
 *                 and an index on the stack, ret 8, al = 1 when it is ready
 *   sub_0007B410  the song lists of the disc and the packs, on the loading
 *                 screen and after it: the same arguments
 * On, they are called again for up to 12 ms of the frame. Neither draws: the
 * loading screen's text is drawn by the functions that call the second one,
 * and its colour is on the clock, so unlike Ultramix 3's bubbles it needs no
 * hook of its own.
 *
 * From state 5 a song waits for others that also take a step a frame, so those
 * are run in between: in 5 the players' graphics ([0x00347ED8], updated by
 * sub_0006AF50, ready in its state 11), in 6 and 7 the music (sub_001DC060),
 * to stop the menu's and to buffer the song's.
 *
 * Each step also asks sub_001A4600 whether the file reads are done, which
 * sleeps 1 ms first (SleepEx, so that they can complete). That is what is left
 * of a load above 60 fps. On, it sleeps 0 ms: finished reads still complete.
 * RECOMP_LOAD_LOG=1 prints how long each load took. */
extern void sub_0008C330_gen(void);
extern void sub_0007B410_gen(void);
extern void sub_001A4600_gen(void);
extern void sub_0006AF50(void);
extern void sub_001DC060(void);
extern void sub_00032ED0_gen(void);
extern void sub_00158524(void);                               /* SleepEx */
extern int64_t xbox_KeQueryPerformanceCounter(void);          /* LARGE_INTEGER */
extern int64_t xbox_KeQueryPerformanceFrequency(void);

static double host_ms(void)
{
    return (double)xbox_KeQueryPerformanceCounter() * 1000.0 /
           (double)xbox_KeQueryPerformanceFrequency();
}

static int load_log(void)
{
    static int log = -1;

    if (log < 0) {
        const char *v = getenv("RECOMP_LOAD_LOG");
        log = v ? atoi(v) : 0;
    }
    return log;
}

void sub_001A4600(void)
{
    if (!g_fast_loading) {
        sub_001A4600_gen();
        return;
    }
    g_esp -= 4; XB32(g_esp) = 1u;             /* alertable */
    g_esp -= 4; XB32(g_esp) = 0u;             /* ms */
    g_esp -= 4; XB32(g_esp) = 0x001A4609u;
    sub_00158524();
    g_eax = XB32(0x00327E34u) == 0xFFFFFFFFu && !XB8(0x003622ACu);
    g_esp += 4;
}

/* Another update, as the game's main loop makes it. */
static void run_again(void (*update)(void), uint32_t obj)
{
    g_esp -= 4; XB32(g_esp) = 0u;             /* the return address its ret pops */
    g_ecx = obj;
    update();
}

void sub_0008C330(void)
{
    static double began;
    static unsigned frames;
    uint32_t ret = XB32(g_esp), list = XB32(g_esp + 4u), slot = XB32(g_esp + 8u), obj = g_ecx;
    uint32_t s0 = XB32(list + 4u + 4u * slot), s;
    double now = host_ms(), end = now + 12.0;
    int done;

    if (!frames++)
        began = now;
    for (;;) {
        g_ecx = obj;
        sub_0008C330_gen();
        done = (g_eax & 0xFFu) == 1u;
        s = XB32(list + 4u + 4u * slot);
        if (done || !g_fast_loading || s > 7u || host_ms() >= end)
            break;
        if (s == 5u && XB32(XB32(0x00347ED8u) + 8u) < 11u)
            run_again(sub_0006AF50, XB32(0x00347ED8u));
        else if (s > 5u)
            run_again(sub_001DC060, XB32(0x003F46D0u));
        g_esp -= 4; XB32(g_esp) = slot;       /* call it again */
        g_esp -= 4; XB32(g_esp) = list;
        g_esp -= 4; XB32(g_esp) = ret;
    }
    if (load_log() && (done || s != s0 || frames == 1))
        fprintf(stderr, "[DDR] song load: state %u -> %u%s at %.0f ms, %u frames\n", s0, s,
                done ? ", loaded" : "", host_ms() - began, frames);
    if (done)
        frames = 0;
}

void sub_0007B410(void)
{
    static double began;
    static unsigned frames;
    uint32_t ret = XB32(g_esp), list = XB32(g_esp + 4u), slot = XB32(g_esp + 8u), obj = g_ecx;
    double now = host_ms(), end = now + 12.0;
    int done;

    if (!XB32(list + 4u + 4u * slot))
        frames = 0;
    if (!frames++)
        began = now;
    for (;;) {
        g_ecx = obj;
        sub_0007B410_gen();
        done = (g_eax & 0xFFu) == 1u;
        if (done || !g_fast_loading || host_ms() >= end)
            break;
        g_esp -= 4; XB32(g_esp) = slot;       /* call it again */
        g_esp -= 4; XB32(g_esp) = list;
        g_esp -= 4; XB32(g_esp) = ret;
    }
    if (done) {
        if (load_log())
            fprintf(stderr, "[DDR] song lists loaded in %.0f ms, %u frames\n", host_ms() - began, frames);
        frames = 0;
    }
}

/* The game's list of tasks, updated once a frame. */
void sub_00032ED0(void)
{
    repeat_waits();
    sub_00032ED0_gen();
}

/* For step_log.c. */
int32_t ddr_grade_of(uint32_t rec)
{
    return note_grade(rec);
}

void ddr_options(int *instant, int *exact, int *smooth)
{
    *instant = g_instant_judge != 0;
    *exact = g_exact_timing != 0;
    *smooth = g_smooth_scroll != 0;
}

static int option(const char *env, const char *key, int dflt)
{
    const char *v = recomp_config_lookup(env, key);

    return !v || !*v ? dflt : strcmp(v, "0") != 0 && strcmp(v, "off") != 0;
}

/* ── Precise clock in long sessions (precise_clock; RECOMP_PRECISE_CLOCK) ─
 *
 * The game's clock is whole ms since it started (CLOCK_MS, and PLAY_MS less
 * pauses), and animations ask for it in seconds. Where that is worked out and used on the x87 stack it is
 * exact. Where it is first put in a float it is not: a float holds 24 bits, so
 * past 4.5 hours it moves in steps of 2 ms, past 9 hours 4, past 18 hours 8,
 * and what is drawn from it moves unevenly. The console does the same.
 * The places that do this were found by listing every conversion of the
 * clock to a float. With the option on, each one that is drawn works its
 * difference out again from the clock itself: exact_now() knows the value by
 * its being the clock rounded to a float, and leaves any other alone.
 * Start times kept in memory stay floats. They are read back as stored, so
 * that shifts an animation as a whole by at most half a step, and stays even. */
volatile int g_precise_clock = 1;

#define RECOMP_FLOAT_SUB_HOOK(va)             /* read by recompose's manual_scan.py */
RECOMP_FLOAT_SUB_HOOK(0x000A2958)
RECOMP_FLOAT_SUB_HOOK(0x000A297B)

/* The clock times `scale`, unrounded, if `rounded` is that as a float. */
static int exact_now(float rounded, double scale, double *now)
{
    static const uint32_t clocks[] = { PLAY_MS, CLOCK_MS };
    uint32_t i;

    for (i = 0; g_precise_clock && i < sizeof clocks / sizeof clocks[0]; i++) {
        *now = XB32(clocks[i]) * scale;
        if ((float)*now == rounded)
            return 1;
    }
    return 0;
}

float recomp_float_sub_hook(uint32_t va, float a, float b)
{
    double now;

    (void)va;
    return exact_now(a, 0.001f, &now) ? (float)(now - b) : a - b;
}

/* 000A2F80 returns when an arrow was last pressed, in st(0). At 0009C1F1 it is
 * taken from the clock, already a float, for the size of the arrow's flash:
 * what the clock lost in rounding is taken off here too. */
extern void sub_000A2F80_gen(void);

void sub_000A2F80(void)
{
    uint32_t ret = XB32(g_esp);

    sub_000A2F80_gen();
    if (ret == 0x0009C1F1u && g_precise_clock) {
        double now = XB32(PLAY_MS) * (double)0.001f;
        g_fp_stack[g_fp_top & 7u] += (double)(float)now - now;
    }
}

/* fmod(st(1), st(0)). At 000BE4F9 and 00144AF9: where a scrolling line of text
 * is, -40 pixels a second since the game started, over its width. Kept as a float it
 * moves in steps of 1/8 pixel after 7 hours and 1/4 after 15. */
extern void sub_001EEDFA_gen(void);

void sub_001EEDFA(void)
{
    uint32_t ret = XB32(g_esp);
    double *x = &g_fp_stack[(g_fp_top + 1u) & 7u], now;

    if ((ret == 0x000BE4F9u || ret == 0x00144AF9u) && exact_now((float)*x, -40.0 * 0.001f, &now))
        *x = now;
    sub_001EEDFA_gen();
}

/* ── In-game menu: options, presets and the first start's welcome ──────── */
void ddr_menu_install(void)
{
    extern void recomp_menu_add_title_option(const char *key, const char *label,
                                             const char *help, volatile int *value);
    extern void recomp_menu_add_preset(const char *name, const char *help,
                                       const char *const *settings);
    extern void recomp_menu_set_welcome(const char *title, const char *text);
    extern void step_log_install(void);       /* step_log.c: Debug > Save step logs */
    static const char *const k_original[] = {
        "frame_cap", "60", "frame_adaptive", "0", "vrr", "0", "resolution_scale", "1",
        "widescreen", "0", "smooth_scroll", "0", "instant_judge", "0", "exact_timing", "0",
        "fast_loading", "0", "both_buttons", "0", "precise_clock", "0",
        "low_latency", "0", "audio_sync", "1", NULL
    };
    static const char *const k_modern[] = {
        "frame_cap", "144", "frame_adaptive", "1", "vrr", "1", "resolution_scale", "3",
        "widescreen", "0", "smooth_scroll", "1", "instant_judge", "1", "exact_timing", "1",
        "fast_loading", "1", "both_buttons", "1", "precise_clock", "1",
        "low_latency", "1", "audio_sync", "1", NULL
    };

    g_smooth_scroll = option("RECOMP_SMOOTH_SCROLL", "smooth_scroll", 1);
    g_instant_judge = option("RECOMP_INSTANT_JUDGE", "instant_judge", 0);
    g_exact_timing = option("RECOMP_EXACT_TIMING", "exact_timing", 0);
    g_fast_loading = option("RECOMP_FAST_LOADING", "fast_loading", 0);
    g_both_buttons = option("RECOMP_BOTH_BUTTONS", "both_buttons", 1);
    g_precise_clock = option("RECOMP_PRECISE_CLOCK", "precise_clock", 1);
    fprintf(stderr, "[DDR] smooth_scroll %d, instant_judge %d, exact_timing %d, fast_loading %d, both_buttons %d, "
            "precise_clock %d\n", g_smooth_scroll, g_instant_judge, g_exact_timing, g_fast_loading,
            g_both_buttons, g_precise_clock);

    recomp_menu_add_title_option("instant_judge", "Judge steps at the press",
        "Off: the console's judging. An early Great, Good or Almost can still be replaced by "
        "another press, so it shows only 47 to 133 ms after the note. On: the first press "
        "inside a note's window counts and shows at once, as in ITGMania and the arcade games.",
        &g_instant_judge);
    recomp_menu_add_title_option("exact_timing", "Exact step timing",
        "Off: the console's timing. Notes and presses are rounded down to 1/150 s before they "
        "are compared, so where a window ends moves by up to 6.7 ms from one note to the next. "
        "On: each press is judged from the exact times, against the same windows (Perfect "
        "-36.7 to +43.3 ms), so they stay put on every note at any tempo.",
        &g_exact_timing);
    recomp_menu_add_title_option("both_buttons", "Arrows on both D-pad and buttons",
        "Each arrow is on the D-pad and on a face button (X left, A down, Y up, B right). "
        "Off: the console's way, the two are one arrow, so with one already down (a thumb "
        "rolled into a diagonal) pressing the other does nothing and the note is missed. "
        "On: pressing the second one is a new step, on any player's controller.",
        &g_both_buttons);
    recomp_menu_add_title_option("smooth_scroll", "Smooth note scrolling",
        "On: the arrows are drawn from the music's exact position, so they move evenly. "
        "Off: the console's own motion, in steps of 1/150 s.",
        &g_smooth_scroll);
    recomp_menu_add_title_option("fast_loading", "Fast loading",
        "On: songs, and the song lists before the title, load as fast as your PC can. Off: "
        "the game's own pace, one step a frame, so a higher frame rate already loads faster.",
        &g_fast_loading);
    recomp_menu_add_title_option("precise_clock", "Precise clock in long sessions",
        "On: animations stay even however long the game has been running. Off: the console's "
        "way. It rounds its clock more the longer it runs, to 2 ms after 4.5 hours and 8 ms "
        "after 18, so some text and arrow effects move unevenly. No difference in a short session.",
        &g_precise_clock);
    step_log_install();

    /* Original Game keeps the console's 60 fps. Modern PC runs at 144 (the
     * user's choice, 2026-12-21); what counts frames is held to 60 Hz above. */
    recomp_menu_add_preset("Original Game",
        "As on the console: 60 Hz with late frames waiting for the next vblank, 640x480, the "
        "arrows in the game's own steps, and the console's judging.",
        k_original);
    recomp_menu_add_preset("Modern PC",
        "144 fps, 3x resolution, smooth arrows, hits judged and shown the moment you press, exact timing, "
        "fast loading, and the lowest input latency.",
        k_modern);
    recomp_menu_set_welcome("Dance Dance Revolution Ultramix 4",
        "Press Esc or F1 at any time in the game to open this menu: display, controls, sound "
        "timing and more. Esc or F1 again closes it.");
}
