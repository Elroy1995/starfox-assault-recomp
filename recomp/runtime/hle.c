/* hle.c - host reimplementations of guest functions listed in hle_overrides.txt.
 *
 * Calling convention (PowerPC EABI): arguments in r3-r10 / f1-f8, return value in r3 (or f1).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include "funcs.h"
#include "runtime.h"
#include "gx.h"
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <xmmintrin.h> /* _mm_getcsr / _mm_setcsr */
#endif

/* int __write_console(__file_handle handle, unsigned char *buf, size_t *count, __idle_proc idle) */
static void write_console(Ctx *c) {
    uint32_t buf = c->r[4], count = rd32(c->r[5]);
    for (uint32_t i = 0; i < count; i++) rt_console_putc((char)rd8(buf + i));
    c->r[3] = 0; /* __no_io_error */
}
HLE(__write_console) { write_console(c); }
HLE(__TRK_write_console) { write_console(c); }

/* void __OSInitAudioSystem(void): DSP boot handshake. Nothing to do until audio has a host backend. */
HLE(__OSInitAudioSystem) { (void)c; }

/* void __OSInitMemoryProtection(void): MMU/BAT and MI setup through RealMode()/rfi. */
HLE(__OSInitMemoryProtection) { (void)c; }

/* void PPCSetFpNonIEEEMode(void): OSInit calls it, so the game always runs with FPSCR NI set: a float
 * result too small for a normal number is flushed to zero instead of becoming a denormal (and denormal
 * operands count as zero). Code relies on it. Mission 1's last boss steers toward a point by normalizing
 * (target - position); as it arrives, the squared distance (~1e-39) must become exactly 0, so the
 * distance is 0 and the step is skipped. Kept as a denormal, PSVECNormalize's Newton step overflowed to
 * infinity, the boss's position went to -inf and then NaN, it vanished, and the debris it sheds piled
 * up by the thousand (with NaN positions they never landed, so never expired).
 *
 * The host FPU gets the same mode: on x86, MXCSR flush-to-zero and denormals-are-zero, which also cover
 * the float<->double conversions the generated code rounds through (the generated code computes in
 * double and rounds singles with a conversion). The mode is per host thread: it is applied here and
 * when each guest thread starts. */
static volatile int g_fp_ni;

void rt_fp_apply_mode(void) {
    if (!g_fp_ni) return;
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    _mm_setcsr(_mm_getcsr() | 0x8040u); /* FTZ (bit 15) | DAZ (bit 6) */
#elif defined(__aarch64__)
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    __asm__ volatile("msr fpcr, %0" : : "r"(fpcr | (1ull << 24))); /* FZ */
#endif
}

/* fn_800FA400(p0, p1, p2, p3, end) -> f1: the length of the cubic Bezier curve p0..p3 (float[3] each) from
 * t = 0 to end, summed over steps of 0.001 (so ~1,000 steps). When Mission 1's fleet is set up the game
 * measures ~680 curves at once; recompiled (each step calls a vector subtract and a vector length, with
 * every value going through Ctx and guest memory) that took 25-42 ms in one frame, a visible hitch. This
 * does the same float operations in the same order (every rounding to single, every fused multiply-add,
 * the same rsqrt and Newton steps of the length function fn_8015ECE4), so the result is identical, in
 * host registers. SFA_CURVE_VERIFY=1 also runs the game's own helpers for every call and compares bits. */
static inline __attribute__((always_inline)) double curve_vec_length(double x, double y, double z, double k0, double k_half, double k_three, double k_neg,
                               double k_nan) {
    double xx = rs(x * x), yy = rs(y * y), zz = rs(z * z);
    double s = rs(xx + yy), f4 = rs(zz + s);
    if (f4 > k0) { /* fn_8015ECE4: an rsqrt estimate, three Newton steps in double, then x * rsqrt(x) */
        double r = ppc_frsqrte(f4), e;
        e = r * r; r = k_half * r; e = -fma(f4, e, -k_three); r = r * e;
        e = r * r; r = k_half * r; e = -fma(f4, e, -k_three); r = r * e;
        e = r * r; r = k_half * r; e = -fma(f4, e, -k_three); e = r * e;
        return rs(f4 * e);
    }
    if (f4 < k_neg) return k_nan;
    return f4 != f4 ? k_nan : f4; /* NaN gives the constant; zero, denormals and infinity themselves */
}

static inline __attribute__((always_inline)) double curve_length_core(Ctx *c) {
    float p[4][3];
    for (int k = 0; k < 4; k++)
        for (int i = 0; i < 3; i++) p[k][i] = u2f(rd32(c->r[3 + k] + 4u * (uint32_t)i));
    double t = rs(u2f(rd32(0x80389BE4u))), len = t, one = rs(u2f(rd32(0x80389C00u)));
    double three = rs(u2f(rd32(0x80389C04u))), step = rs(u2f(rd32(0x80389C08u))), end = c->f[1].ps0;
    /* fn_8015ECE4's constants (small data, r2 - 0x40B0 .. - 0x4098 in the USA program), by address: r2 differs
     * between versions, and port_runtime.py translates addresses, not offsets (read through the European
     * program's r2 they were 176 and garbage, and paths and cameras in flight jumped) */
    double k0 = rs(u2f(rd32(0x8038AB70u))), k_half = u2d(rd64(0x8038AB78u)), k_three = u2d(rd64(0x8038AB80u));
    double k_neg = u2d(rd64(0x8038AB88u)), k_nan = rs(u2f(rd32(0x80385AA8u)));
    float prev[3] = {p[0][0], p[0][1], p[0][2]};
    while (t <= end) {
        double f9 = rs(one - t), f8 = rs(t * t);
        double f1 = rs(f9 * f9), f2 = rs(three * f9), f0 = rs(f8 * t), f3 = rs(three * f1);
        f1 = rs(f1 * f9);
        f2 = rs(f2 * f8);
        f8 = rs(f3 * t);
        float cur[3];
        for (int i = 0; i < 3; i++) {
            double a = rs(p[1][i] * f8);
            a = rs(fma(f1, p[0][i], a));
            a = rs(fma(p[2][i], f2, a));
            a = rs(fma(f0, p[3][i], a));
            cur[i] = (float)a;
        }
        double dx = rs((double)cur[0] - prev[0]), dy = rs((double)cur[1] - prev[1]), dz = rs((double)cur[2] - prev[2]);
        len = rs(len + curve_vec_length(dx, dy, dz, k0, k_half, k_three, k_neg, k_nan));
        t = rs(t + step);
        memcpy(prev, cur, sizeof prev);
    }
    return len;
}

/* The same loop built twice: for any x86-64 CPU (fma() is then a library call, which keeps the CPU from
 * overlapping steps), and with the FMA instruction for CPUs that have it (Haswell/Piledriver and later,
 * the Steam Deck). Both round identically: fma() is exact either way. */
static double curve_length_plain(Ctx *c) { return curve_length_core(c); }
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
#include <cpuid.h>
/* FMA3 (CPUID 1: ECX bit 12), with AVX state enabled by the OS (OSXSAVE, ECX bit 27; XCR0 bits 1-2). */
static int cpu_has_fma(void) {
    unsigned a, b, c, d;
    if (!__get_cpuid(1, &a, &b, &c, &d)) return 0;
    if (!(c & (1u << 12)) || !(c & (1u << 27))) return 0;
    unsigned lo, hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return (lo & 6) == 6;
}
#endif
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
__attribute__((target("fma"))) static double curve_length_fma(Ctx *c) { return curve_length_core(c); }
#endif
static double curve_length_native(Ctx *c) {
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
    static int has_fma = -1;
    if (has_fma < 0) has_fma = cpu_has_fma();
    if (has_fma) return curve_length_fma(c);
#endif
    return curve_length_plain(c);
}

/* The same loop through the game's own helpers (fn_8015E8A8 subtract, fn_8015ECE4 length), for checking. */
static double curve_length_helpers(Ctx *c) {
    Ctx k = *c;
    uint32_t buf = c->r[1] - 0x100u; /* scratch below the caller's stack, as the original's frame would be */
    float pts[4][3];
    for (int q = 0; q < 4; q++)
        for (int i = 0; i < 3; i++) pts[q][i] = u2f(rd32(c->r[3 + q] + 4u * (uint32_t)i));
    double t = rs(u2f(rd32(0x80389BE4u))), len = t, one = rs(u2f(rd32(0x80389C00u)));
    double three = rs(u2f(rd32(0x80389C04u))), step = rs(u2f(rd32(0x80389C08u))), end = c->f[1].ps0;
    for (int i = 0; i < 3; i++) wr32(buf + 0x20 + 4u * (uint32_t)i, f2u(pts[0][i]));
    k.r[1] = buf;
    while (t <= end) {
        double f9 = rs(one - t), f8 = rs(t * t);
        double f1 = rs(f9 * f9), f2 = rs(three * f9), f0 = rs(f8 * t), f3 = rs(three * f1);
        f1 = rs(f1 * f9);
        f2 = rs(f2 * f8);
        f8 = rs(f3 * t);
        for (int i = 0; i < 3; i++) {
            double a = rs(pts[1][i] * f8);
            a = rs(fma(f1, pts[0][i], a));
            a = rs(fma(pts[2][i], f2, a));
            a = rs(fma(f0, pts[3][i], a));
            wr32(buf + 0x30 + 4u * (uint32_t)i, f2u((float)a));
        }
        k.r[3] = buf + 0x10; k.r[4] = buf + 0x30; k.r[5] = buf + 0x20;
        f_8015E8A8(&k);
        k.r[3] = buf + 0x10;
        f_8015ECE4(&k);
        len = rs(len + k.f[1].ps0);
        t = rs(t + step);
        for (int i = 0; i < 3; i++) wr32(buf + 0x20 + 4u * (uint32_t)i, rd32(buf + 0x30 + 4u * (uint32_t)i));
    }
    return len;
}

HLE(fn_800FA400) {
    static int verify = -1, timing = -1;
    if (verify < 0) verify = getenv("SFA_CURVE_VERIFY") != NULL;
    if (timing < 0) timing = getenv("SFA_PROFILE") != NULL;
    uint64_t t0 = timing ? rt_timebase() : 0;
    double len = curve_length_native(c);
    if (timing) { /* SFA_PROFILE: report bursts of curve measuring (calls less than 50 ms apart) */
        static uint64_t burst_start, burst_last, burst_ticks;
        static unsigned burst_calls;
        uint64_t t1 = rt_timebase();
        if (burst_calls && t0 - burst_last > 50ull * 40500ull) {
            if (burst_ticks > 2ull * 40500ull)
                printf("[curve] %u curve lengths took %.1f ms over %.1f ms\n", burst_calls, burst_ticks / 40500.0,
                       (burst_last - burst_start) / 40500.0);
            burst_calls = 0;
        }
        if (!burst_calls) { burst_start = t0; burst_ticks = 0; }
        burst_calls++;
        burst_ticks += t1 - t0;
        burst_last = t1;
    }
    if (verify) {
        static unsigned long calls, bad;
        double ref = curve_length_helpers(c);
        calls++;
        if (f2u((float)len) != f2u((float)ref) && bad++ < 20)
            printf("[curve] native %.9g, game helpers %.9g (end %g)\n", len, ref, c->f[1].ps0);
        if (calls % 1000 == 0) printf("[curve] %lu curve lengths checked, %lu differed\n", calls, bad);
    }
    c->f[1].ps0 = len; /* fmr f1, f29 */
}

/* u8 OSGetLanguage(void): the console's language, from its settings memory (SRAM), which isn't emulated
 * (it would read 0, English). The European disc shows its text in this language: 0 English, 1 German,
 * 2 French, 3 Spanish, 4 Italian (5 Dutch: the game has no Dutch and falls back on English). The start
 * screen's Language row sets it (g_language); SFA_LANGUAGE=<0-5 or en/de/fr/es/it/nl> wins. The USA disc
 * asks only for its disc-error screens. */
int g_language;
HLE(OSGetLanguage) {
    static int lang = -1;
    if (lang < 0) {
        static const char *const codes[6] = {"en", "de", "fr", "es", "it", "nl"};
        const char *e = getenv("SFA_LANGUAGE");
        lang = g_language >= 0 && g_language < 6 ? g_language : 0;
        if (e) {
            for (int i = 0; i < 6; i++) if (!strcmp(e, codes[i])) lang = i;
            if (*e >= '0' && *e <= '5' && !e[1]) lang = *e - '0';
        }
        printf("[os] language %d (%s)\n", lang, codes[lang]);
    }
    c->r[3] = (uint32_t)lang;
}

#if RT_GAME_PAL
/* BOOL OSGetEuRgb60Mode(void) (European disc; unnamed in dtk's symbols): the console's 60 Hz setting, from
 * SRAM, which isn't emulated (0: 50 Hz). The game then runs at PAL's 50 Hz (frame rates 25/50) while the
 * frames are shown at 60 Hz, and plays 10-20% too fast. Report 60 Hz: the game uses EURGB60, the same
 * timing as the USA disc (and the 60 fps option applies). */
int rt_skip_801375DC(Ctx *c) {
    c->r[3] = 1;
    return 1;
}
#endif

HLE(PPCSetFpNonIEEEMode) {
    c->fpscr |= 0x4u; /* NI */
    g_fp_ni = 1;
    rt_fp_apply_mode();
}

/* void GXDrawDone(void): flush and wait for the GPU (here, the GX thread). */
HLE(GXDrawDone) {
    F_GXFlush(c);
    gx_sync(); /* the commands run on the GX thread: wait for them, like waiting for the GPU */
}

/* u32 PADRead(PADStatus status[4]). PADStatus (12 bytes): u16 button; s8 stickX, stickY,
 * substickX, substickY; u8 triggerL, triggerR, analogA, analogB; s8 err. Input comes from the
 * host (keyboard and game controllers, see video.c). */
#define PAD_ERR_NONE 0
#define PAD_ERR_NO_CONTROLLER (-1)
static void netplay_test_pads(uint32_t status);
static void netplay_test_after(void);
extern uint32_t g_game_state;
HLE(PADRead) {
    uint32_t status = c->r[3];
    for (int port = 0; port < 4; port++) {
        uint32_t p = status + (uint32_t)port * 12;
        PadState in;
        video_get_pad(port, &in);
        for (uint32_t i = 0; i < 12; i++) wr8(p + i, 0);
        wr16(p, in.buttons);
        wr8(p + 2, (uint8_t)in.stick_x);
        wr8(p + 3, (uint8_t)in.stick_y);
        wr8(p + 4, (uint8_t)in.substick_x);
        wr8(p + 5, (uint8_t)in.substick_y);
        wr8(p + 6, in.trigger_l);
        wr8(p + 7, in.trigger_r);
        wr8(p + 10, (uint8_t)(in.connected ? PAD_ERR_NONE : PAD_ERR_NO_CONTROLLER));
        static int log = -1; /* SFA_PAD_LOG=1 (testing): each change of a port's buttons or stick */
        static uint32_t last[4];
        if (log < 0) log = getenv("SFA_PAD_LOG") != NULL;
        uint32_t now = (uint32_t)in.buttons << 16 | (uint8_t)in.stick_x << 8 | (uint8_t)in.stick_y;
        if (log && now != last[port]) {
            extern volatile uint32_t g_video_frame_number;
            printf("[pad] frame %u, %.2f s port %d: buttons %04X stick %d,%d%s\n", g_video_frame_number, rt_timebase() / 40500000.0, port + 1, in.buttons,
                   in.stick_x, in.stick_y, in.connected ? "" : " (none)");
            last[port] = now;
        }
    }
    { extern void online_pads(uint32_t status); online_pads(status); } /* online.c: the menu's Online row */
    { extern void coop_title_pads(uint32_t status); coop_title_pads(status); } /* coop.c: the title menu's CO-OP MODE row */
    netplay_test_pads(status);
    { extern void aim_test_pads(uint32_t status); aim_test_pads(status); } /* aim.c (testing) */
    { extern void netplay_pads(uint32_t status); netplay_pads(status); } /* netplay.c: the players' inputs */
    netplay_test_after();
    { extern void aim_log_pads(uint32_t status); aim_log_pads(status); }
    c->r[3] = 0; /* no motor/reset bits */
}

/* Determinism testing for netplay (two games kept in step by exchanging inputs only).
 * SFA_INPUT_RECORD=<file>: every PADRead's four PADStatus records (48 bytes) in call order;
 * SFA_INPUT_REPLAY=<file>: the same, fed back in place of the live input (live input once it ends).
 * SFA_RAM_HASH=<file>: at every SFA_RAM_HASH_EVERY'th PADRead (default 1), from call
 * SFA_RAM_HASH_FROM on, the call number, the game state and a 64-bit hash of each 1 MB of main RAM
 * (24 per line), so two runs with the same input can be compared call by call. */
static void netplay_test_pads(uint32_t status) {
    static int init;
    static FILE *rec, *rep;
    if (!init) {
        init = 1;
        const char *e;
        if ((e = getenv("SFA_INPUT_RECORD"))) rec = fopen(e, "wb");
        if ((e = getenv("SFA_INPUT_REPLAY"))) rep = fopen(e, "rb");
    }
    uint8_t *p = ppc_ram(status);
    if (rep) {
        uint8_t buf[48];
        if (fread(buf, 1, 48, rep) == 48) memcpy(p, buf, 48);
        else { fclose(rep); rep = NULL; }
    }
    if (rec) fwrite(p, 1, 48, rec);
}

/* the second half, after netplay has put the players' inputs in: hashes and dumps (see above) */
static void netplay_test_after(void) {
    static int init;
    static FILE *hash;
    static uint32_t calls, every = 1, from;
    if (!init) {
        init = 1;
        const char *e;
        if ((e = getenv("SFA_RAM_HASH"))) hash = fopen(e, "w");
        if ((e = getenv("SFA_RAM_HASH_EVERY")) && atoi(e) > 0) every = (uint32_t)atoi(e);
        if ((e = getenv("SFA_RAM_HASH_FROM"))) from = (uint32_t)atoi(e);
    }
    if (hash && calls >= from && (calls - from) % every == 0) {
        fprintf(hash, "%u %u", calls, g_game_state);
        for (uint32_t b = 0; b < PPC_MEM_SIZE; b += 0x100000u) {
            const uint64_t *w = (const uint64_t *)(g_mem + b);
            uint64_t h = 1469598103934665603ull;
            for (uint32_t i = 0; i < 0x100000u / 8; i++) h = (h ^ w[i]) * 1099511628211ull;
            fprintf(hash, " %016llx", (unsigned long long)h);
        }
        fprintf(hash, "\n");
    }
    static char dump_at[256] = {1}; /* SFA_RAM_DUMP_AT=<prefix>:<call>,<call>,...: main RAM to <prefix>_<call>.bin */
    if (dump_at[0] == 1) { const char *e = getenv("SFA_RAM_DUMP_AT"); snprintf(dump_at, sizeof dump_at, "%s", e ? e : ""); }
    if (dump_at[0]) {
        char *colon = strrchr(dump_at, ':');
        for (const char *q = colon ? colon + 1 : ""; *q; ) {
            if ((uint32_t)strtoul(q, NULL, 10) == calls) {
                char path[300];
                snprintf(path, sizeof path, "%.*s_%u.bin", (int)(colon - dump_at), dump_at, calls);
                FILE *f = fopen(path, "wb");
                if (f) { fwrite(g_mem, 1, PPC_MEM_SIZE, f); fclose(f); }
            }
            const char *comma = strchr(q, ',');
            if (!comma) break;
            q = comma + 1;
        }
    }
    calls++;
}

/* BOOL __OSReadROM(void *buffer, s32 length, s32 offset): read the boot ROM (IPL) over EXI.
 * Games only read the system fonts from it: the SJIS font at 0x1AFF00 and the ANSI font at
 * 0x1FCF00, Yay0-compressed. They come from user/GF7E01/ipl.bin (a dump of your own console's
 * boot ROM), else from font files in user/fonts/, else from the replacement fonts compiled into
 * the program (recomp/fonts: Dolphin's font_western.bin and font_japanese.bin, generated from
 * Droid Sans, Apache 2.0). */
#define IPL_SIZE 0x200000u
static uint8_t *g_ipl;

static long load_into(const char *path, uint8_t *dst, uint32_t max) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    long n = (long)fread(dst, 1, max, f);
    fclose(f);
    return n;
}

static void ipl_init(void) {
    if (g_ipl) return;
    g_ipl = calloc(1, IPL_SIZE);
    if (load_into("user/" RT_GAME_ID "/ipl.bin", g_ipl, IPL_SIZE) > 0) {
        printf("[rom] using the boot ROM dump user/" RT_GAME_ID "/ipl.bin\n");
        return;
    }
    long a = load_into("user/fonts/font_western.bin", g_ipl + 0x1FCF00, IPL_SIZE - 0x1FCF00);
    long s = load_into("user/fonts/font_japanese.bin", g_ipl + 0x1AFF00, 0x1FCF00 - 0x1AFF00);
    if (a > 0 || s > 0) {
        printf("[rom] system fonts from user/fonts (western %ld bytes, japanese %ld bytes)\n", a, s);
        return;
    }
    extern const unsigned char g_font_western[], g_font_japanese[];
    extern const size_t g_font_western_size, g_font_japanese_size;
    memcpy(g_ipl + 0x1FCF00, g_font_western, g_font_western_size);
    memcpy(g_ipl + 0x1AFF00, g_font_japanese, g_font_japanese_size);
    printf("[rom] built-in system fonts (Droid Sans, Apache 2.0)\n");
}

HLE(__OSReadROM) {
    uint32_t buf = c->r[3], len = c->r[4], off = c->r[5];
    ipl_init();
    for (uint32_t i = 0; i < len; i++) wr8(buf + i, off + i < IPL_SIZE ? g_ipl[off + i] : 0);
    c->r[3] = 1; /* TRUE */
}

/* --stage=N starts stage N of the stage table instead of Mission 1. The table at 0x80223560 has 20-byte
 * records (byte 0 = mission - 1, byte 5 = play type: 0 ground, 1 flight); the first stages of missions
 * 1-10 are 0, 5, 9, 11, 15, 19, 20, 24, 27 and 29.
 *
 * fn_8001D5B4(stage) sets the current stage: it copies the record into the game info at 0x802A2B60
 * (+0x13C stage, +0x140 mission, +0x13F play type, which picks the gameplay module m8 or m9). Replacing
 * the first request for stage 0 there makes the game set up stage N the way its own menus would: the
 * briefing, the gameplay module and the stage start all follow from it. */
int g_start_stage = -1;

void rt_hook_8001D5B4(Ctx *c) {
    static int replaced;
    if (g_start_stage >= 0 && !replaced && (c->r[3] & 0xFF) == 0 && g_start_stage < 0x3B) {
        replaced = 1;
        c->r[3] = (uint32_t)g_start_stage;
        printf("[stage] --stage=%d: current stage set to %d (play type %u)\n", g_start_stage, g_start_stage,
               rd8(0x80223565u + (uint32_t)g_start_stage * 0x14));
        /* later parts of a mission take their resource list from RAM the earlier parts fill in
         * (the table's pointer is outside the DOL's read-only data), so they can't start cold */
        if (rd32(0x80229748u + (uint32_t)g_start_stage * 12) >= 0x80380000u)
            printf("[stage] warning: stage %d is a later part of its mission and needs the earlier parts' state; "
                   "start from a mission's first stage (0, 5, 9, 11, 15, 19, 20, 24, 27, 29)\n", g_start_stage);
        fflush(stdout);
    }
}
/* (a skip hook, so story co-op can put player 2's port back once the stage is set: coop.c, and the story
 * pilot comes back: story_char_after_setup) */
static void story_char_after_setup(void);
int rt_skip_8001D5B4(Ctx *c) {
    static int inside;
    if (inside) return 0;
    extern void coop_stage_set(void);
    rt_hook_8001D5B4(c);
    inside = 1;
    rt_call(c, 0x8001D5B4u);
    inside = 0;
    story_char_after_setup();
    coop_stage_set();
    return 1;
}

/* fn_80095750(size, size2): sets up the motion pack loader's buffers, when a stage that loads everything starts
 * (story missions pass 0x7D000, VS 0xCD000). With another story pilot the buffer gets VS's size, so that
 * character's motions (mot_pack_0X_2) fit beside the mission's own; two different ones (story co-op) need more. */
static int g_story_char_on; /* the current stage loads another character (set at stage start) */
static int g_story_fresh;   /* the areas were just made: the pilots' packs go in before the stage's */
static int g_story_packs;   /* the pilots' model packs, below the mission's own (rt_hook_80016ED0) */
static int story_char_two(void);
void rt_hook_80095750(Ctx *c) {
    g_story_packs = 0;
    g_story_fresh = g_story_char_on;
    if (g_story_char_on && c->r[3] < 0xCD000u) {
        uint32_t size = story_char_two() ? 0x11D000u : 0xCD000u;
        printf("[stage] motion buffers %X, %X -> %X, 96000\n", c->r[3], c->r[4], size);
        c->r[3] = size;
        if (c->r[4] < 0x96000u) c->r[4] = 0x96000u; /* model slots (fn_80092FB8), as VS sizes it */
    }
}

/* Story pilots: the player picks a character before each story mission (video_pick_pilot, an overlay in
 * the game window) and plays that mission's parts on foot as them. Character IDs: 0 Fox, 1 Falco,
 * 2 Slippy, 3 Krystal, 4 Peppy, 5 Wolf, kept in the game info at +0x143 (0x802A2CA3, copy at +0x2EB), which VS mode's
 * character screen fills and player objects copy to +0x1FB.
 * - The disc has story models (nud/tex_pack_62-64) and story motions (mot_pack_0X_2) for each of them, made like
 *   Fox's, which the game never loads: they're loaded before the mission's own packs (rt_hook_8005ECA4), with a
 *   larger motion buffer (fn_80095750 above). VS's own are simpler and move at half the rate. That these packs
 *   exist, and the order they must load in, is bossman-CT's finding (sfassault-recomp, MIT license:
 *   docs/dev/story-character.md, src/story_character.cpp).
 * - Riding on an Arwing's wing (stage table +4 = 2: stages 13, 21-23): m10 asks for Fox by number, so the
 *   pilot is put in as the rider is made (rt_hook_80079250).
 * SFA_STORY_CHAR=<0-3> (testing) skips the picker and plays every mission as that character;
 * SFA_NO_PILOT_PICKER=1 skips it too (Fox). */
extern int g_netplay;
static int g_story_char = -1;                 /* this stage's character when not Fox, else -1 */
static int g_story_char_mission = -1;         /* ...and its mission */
int g_story_char2 = -1;                       /* story co-op: player 2's, when not Fox (coop.c creates it) */
static int story_char_two(void) { return g_story_char > 0 && g_story_char2 > 0 && g_story_char != g_story_char2; }
static int g_pick_mission = -1, g_pick_char;  /* the mission picked for and its character */
static int g_pick_char2;                      /* story co-op: player 2's character */
static int g_pick_choice = -1, g_pick_choice2 = -1; /* the pickers' entries (0-5 the pilots, 6 = Random), remembered */
static int g_pick_players;                    /* story co-op: the last "How many players?" answer (1 = two) */

/* The file keeps 4 for Random, as it was before Peppy and Wolf (now 5 and 6 there) were added. */
static int pick_from_file(int v) { return v == 4 ? 6 : v == 5 || v == 6 ? v - 1 : v >= 0 && v <= 3 ? v : 0; }
static int pick_to_file(int v) { return v == 6 ? 4 : v >= 4 ? v + 1 : v; }

static void pick_choice_load(void) {
    FILE *f = fopen("user/story_pilot.cfg", "r");
    int v = 0, v2 = 0;
    if (f) {
        if (fscanf(f, "choice=%d", &v) != 1) v = 0;
        if (fscanf(f, " choice2=%d", &v2) != 1) v2 = 0;
        if (fscanf(f, " players=%d", &g_pick_players) != 1) g_pick_players = 0;
        fclose(f);
    }
    g_pick_choice = pick_from_file(v);
    g_pick_choice2 = pick_from_file(v2);
}
static void pick_choice_save(void) {
    FILE *f = fopen("user/story_pilot.cfg", "w");
    if (f) { fprintf(f, "choice=%d\nchoice2=%d\nplayers=%d\n", pick_to_file(g_pick_choice), pick_to_file(g_pick_choice2), g_pick_players); fclose(f); }
}

/* whether a story mission has a part played on foot (any stage of it whose +4 field is 0) */
static int mission_on_foot(int mission) {
    for (uint32_t s = 0; s < 0x20; s++)
        if (rd8(0x80223560u + s * 0x14) == (uint32_t)mission && rd16(0x80223564u + s * 0x14) == 0) return 1;
    return 0;
}

/* Stage start, fn_8005F470(state, stage, a, b): logs each stage the game starts (from here on
 * --auto-press plays, firing and moving, instead of tapping START) and sets up the story pilot. */
void rt_hook_8005F470(Ctx *c) {
    video_set_auto_play(1);
    uint32_t stage = c->r[4];
    uint32_t mission = stage < 0x3B ? rd8(0x80223560u + stage * 0x14) : 0xFF;
    uint32_t part = stage < 0x3B ? rd8(0x80223561u + stage * 0x14) : 0;
    printf("[stage] start stage %d (mission %d, part %02X)\n", (int)stage, (int)mission + 1, part);

    g_story_char = -1;
    g_story_char2 = -1;
    g_story_char_on = 0;
    int story = stage < 0x20 && mission <= 9 && rd8(0x802A2C9Du) == 0;
    if (!story) { fflush(stdout); return; }

    extern int coop_enabled(void), coop_forced(void);
    extern void coop_set_players(int two);
    /* Before a mission's first part (also on a retry) the story lobby (video_story_lobby) shows a panel per
     * player: player 2 joins there with A (story co-op), each player picks a pilot for the parts on foot, and
     * both ready up. Mission 3 is on rails and stays one player (coop.c). Netplay and SFA_NO_PILOT_PICKER
     * (testing) skip it: one player, as Fox; SFA_COOP=1 (testing) has player 2 joined already. */
    int ch = 0, ch2 = 0;
    const char *sc = getenv("SFA_STORY_CHAR"), *sc2 = getenv("SFA_COOP_CHAR");
    if (part == 1 || mission != (uint32_t)g_pick_mission) {
        int two = 0;
        g_pick_char = g_pick_char2 = 0;
        video_set_keyboard_split(0);
        extern int g_menu_pick_valid, g_menu_pick_two, g_menu_pick_ch[2], g_menu_pick_split; extern int g_coop_mode;
        if (g_menu_pick_valid) { /* chosen on the game's Select Player screen (coop.c story_select) */
            g_menu_pick_valid = 0;
            two = g_menu_pick_two && mission != 2;
            if (two && g_menu_pick_split) video_set_keyboard_split(g_menu_pick_split); /* keyboard + one controller */
            if (g_menu_pick_two && mission == 2) video_toast("Mission 3 is for one player: player 2 joins again from Mission 4");
            if (mission_on_foot((int)mission)) {
                g_pick_char = g_menu_pick_ch[0] >= 0 && g_menu_pick_ch[0] <= 5 ? g_menu_pick_ch[0] : 0;
                if (two) g_pick_char2 = g_menu_pick_ch[1] >= 0 && g_menu_pick_ch[1] <= 5 ? g_menu_pick_ch[1] : 0;
            }
            printf("[stage] from Select Player: mission %d, pilot %d%s", (int)mission + 1, g_pick_char, two ? ", player 2: " : "");
            if (two) printf("%d", g_pick_char2);
            printf("\n");
        } else if (!g_netplay && !getenv("SFA_NO_PILOT_PICKER") && !g_coop_mode && !coop_forced()) {
            /* Single Mode (not the title menu's CO-OP MODE): one player, the pilot picker for parts on foot */
            if (mission_on_foot((int)mission)) {
                if (g_pick_choice < 0) pick_choice_load();
                g_pick_char = video_pick_pilot_for((int)mission + 1, &g_pick_choice, 0);
                pick_choice_save();
                printf("[stage] pilot for mission %d: %d (entry %d)\n", (int)mission + 1, g_pick_char, g_pick_choice);
            }
        } else if (!g_netplay && !getenv("SFA_NO_PILOT_PICKER")) {
            int on_foot = mission_on_foot((int)mission);
            int open = mission == 2 ? 0 : coop_forced() ? 2 : 1;
            if (g_pick_choice < 0) pick_choice_load();
            two = video_story_lobby((int)mission + 1, on_foot, open, &g_pick_choice, &g_pick_choice2);
            g_pick_players = two;
            pick_choice_save();
            if (on_foot) {
                g_pick_char = g_pick_choice == 6 ? (int)(clock() % 6) : g_pick_choice;
                if (two) g_pick_char2 = g_pick_choice2 == 6 ? (int)((clock() / 3 + 1) % 6) : g_pick_choice2;
            }
            printf("[stage] pilot for mission %d: %d (entry %d)", (int)mission + 1, g_pick_char, g_pick_choice);
            if (two) printf(", player 2: %d (entry %d)", g_pick_char2, g_pick_choice2);
            printf("\n");
        }
        if (!coop_forced()) coop_set_players(two);
        g_pick_mission = (int)mission;
    }
    int coop = coop_enabled();
    ch = sc ? atoi(sc) : g_pick_char;
    ch2 = sc2 ? atoi(sc2) : g_pick_char2;
    if (!mission_on_foot((int)mission)) ch = ch2 = 0;
    int wing = rd16(0x80223564u + stage * 0x14) == 2, m3 = mission == 2;
    /* player 2 (story co-op, on-foot parts; Mission 3 is for one player) */
    if (coop && ch2 >= 1 && ch2 <= 5 && !wing && !m3) {
        g_story_char2 = ch2;
        g_story_char_on = 1;
        printf("[stage] player 2 is character %d\n", ch2);
    }
    if (ch < 1 || ch > 5) ch = 0;
    if (ch) {
        g_story_char = ch;
        g_story_char_mission = (int)mission;
        g_story_char_on = 1;
        printf("[stage] player 1 is character %d%s\n", ch, wing ? " (on an Arwing's wing)" : "");
    }
    wr8(0x802A2CA3u, (uint8_t)ch);
    wr8(0x802A2E4Bu, (uint8_t)ch);
    fflush(stdout);
}

/* A mission's later parts run the stage setup (fn_8001D5B4) after the stage start above, and it sets the
 * pilot byte back to Fox (0). A part that keeps the player from the part before (Mission 4's second) still
 * showed the chosen pilot, but one that makes a new player (Mission 4's last, after the ride on Falco's
 * wing) made Fox. So once the setup has run for a stage of the pilot's mission, it's set again. */
static void story_char_after_setup(void) {
    if (g_story_char < 1 || g_story_char > 5) return;
    uint32_t stage = rd8(0x802A2B60u + 0x13C); /* (a retry of a later part starts the mission's first stage too) */
    if (rd8(0x802A2C9Du) != 0 || stage >= 0x20 || (int)rd8(0x80223560u + stage * 0x14) != g_story_char_mission) return;
    wr8(0x802A2CA3u, (uint8_t)g_story_char);
    wr8(0x802A2E4Bu, (uint8_t)g_story_char);
}

/* fn_80079250(parent, port, character, ...): m10 makes the rider on an Arwing's wing with it, asking for Fox (0) */
void rt_hook_80079250(Ctx *c) {
    uint32_t stage = rd8(0x802A2B60u + 0x13C);
    if (g_story_char < 1 || c->r[4] != 0 || rd8(0x802A2C9Du) != 0 || stage >= 0x20) return;
    if (rd16(0x80223564u + stage * 0x14) == 2 && (int)rd8(0x80223560u + stage * 0x14) == g_story_char_mission)
        c->r[5] = (uint32_t)g_story_char;
}

/* fn_8000ECC8(ctl): the game's main state machine, called every frame with its control block; ctl+0x34
 * is the state (16 = a stage part is being played). SFA_GAME_STATES=1 logs each change with the
 * current stage.
 *
 * In state 16 the game watches the part's outcome, game info +0x142 (0x802A2CA2), which the gameplay
 * code sets: 7 when a part is finished. The state machine then plays the part's closing scene and moves
 * to the next part through the table at 0x8021CF38, as in normal play. SFA_CLEAR_PART=<seconds>
 * (testing; "seconds:stop_stage" leaves stage stop_stage and later alone) sets it once a part has been
 * played that long, to reach later parts and bosses with the
 * state the earlier parts build up. */
uint32_t g_game_state; /* the main state machine's state (16 = a part is being played), set below */

void rt_hook_8000ECC8(Ctx *c) {
    static int log = -1;
    static double clear_after = -1;
    static int stop_stage;
    static uint32_t last = 0xFFFFFFFFu;
    static uint64_t entered;
    if (log < 0) {
        log = getenv("SFA_GAME_STATES") != NULL;
        const char *s = getenv("SFA_CLEAR_PART"); /* "seconds" or "seconds:stop_stage" */
        clear_after = s ? atof(s) : 0;
        const char *colon = s ? strchr(s, ':') : NULL;
        stop_stage = colon ? atoi(colon + 1) : 0x3B;
    }
    uint32_t st = rd32(c->r[3] + 0x34);
    g_game_state = st;
    if (st != last) {
        if (log) {
            printf("[state] %d -> %u (stage %u, ctl %08X)\n", (int)last, st, rd8(0x802A2B60u + 0x13C), c->r[3]);
            fflush(stdout);
        }
        last = st;
        entered = rt_timebase();
        extern void coop_state_changed(uint32_t st);
        coop_state_changed(st); /* story co-op: a part's player 2 ends with the part */
        /* --auto-press plays only while a part runs (state 16); results screens and story scenes between
         * parts and missions get the menu taps again */
        video_set_auto_play(st == 16 || st == 22); /* 22: a VS match */
    }
    if (st == 16 && clear_after > 0 && rd8(0x802A2B60u + 0x13C) < stop_stage &&
        (double)(rt_timebase() - entered) / 40500000.0 >= clear_after) {
        wr8(0x802A2B60u + 0x142, 7); /* the part's outcome: finished */
        printf("[stage] SFA_CLEAR_PART: part of stage %u marked cleared\n", rd8(0x802A2B60u + 0x13C));
        fflush(stdout);
        entered = rt_timebase(); /* once per part */
    }
    /* SFA_QUIT_PART=<seconds>[:how] (testing): quits a part to the title once it has been played that long, as the
     * pause menu does (outcome 7 with +0x14C, how: 1-3, set) */
    static double quit_after = -1;
    static int quit_how = 1;
    if (quit_after < 0) {
        const char *s = getenv("SFA_QUIT_PART"), *colon = s ? strchr(s, ':') : NULL;
        quit_after = s ? atof(s) : 0;
        if (colon) quit_how = atoi(colon + 1);
    }
    if (st == 16 && quit_after > 0 && (double)(rt_timebase() - entered) / 40500000.0 >= quit_after) {
        wr8(0x802A2B60u + 0x14C, (uint8_t)quit_how);
        wr8(0x802A2B60u + 0x142, 7);
        printf("[stage] SFA_QUIT_PART: quitting stage %u\n", rd8(0x802A2B60u + 0x13C));
        fflush(stdout);
        entered = rt_timebase();
    }
    /* SFA_COUNT_CALLS (see runtime.c): report every 10 s from the SFA_CLEAR_PART stop stage on */
    static uint64_t next_count;
    if (g_count_hi && rd8(0x802A2B60u + 0x13C) >= stop_stage && rt_timebase() >= next_count) {
        if (next_count) rt_count_report();
        next_count = rt_timebase() + 10ull * 40500000ull;
    }
    /* SFA_RAM_SNAPSHOTS=<seconds> (testing): while a part is played from the SFA_CLEAR_PART stop stage on,
     * save main RAM to build/GF7E01/ram_NN.bin that often, to compare the game's state over time */
    static double snap_every = -1;
    static uint64_t next_snap;
    static int snap_n;
    if (snap_every < 0) { const char *s = getenv("SFA_RAM_SNAPSHOTS"); snap_every = s ? atof(s) : 0; }
    if (snap_every > 0 && st == 16 && rd8(0x802A2B60u + 0x13C) >= stop_stage && rt_timebase() >= next_snap) {
        char path[64];
        snprintf(path, sizeof path, "build/" RT_GAME_ID "/ram_%02d.bin", snap_n++);
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(g_mem, 1, PPC_MEM_SIZE, f); fclose(f); }
        printf("[stage] RAM snapshot %s (stage %u)\n", path, rd8(0x802A2B60u + 0x13C));
        fflush(stdout);
        next_snap = rt_timebase() + (uint64_t)(snap_every * 40500000.0);
    }
}

/* 60 fps option (launcher "Frame rate: 60 fps", or SFA_60FPS=1; SFA_60FPS=0 turns it off).
 *
 * The game keeps its target frame rate at 0x80385AF4: 60 in flight, 30 for on-foot parts (set as the stage
 * loads) and in-engine cutscenes. fn_8003AEB0(), once a frame, derives from it the frame period (0x80385B04,
 * in VI units of 0x444) and the time-step constants the game code uses, and each frame then advances game
 * time by one step: 1/60 or 1/30 s. So the game is correct at either rate as long as frames keep up (measured:
 * forced to 60, Mission 2's game clock advanced exactly frames / 60), but a PC that can't hold 60 would run the
 * game slower than real time. While a part or a VS match is played (state 16 or 22; after its first 5 s, which have loading hitches), the
 * hook therefore checks the frame rate: below about 54
 * for 2 s, it gives the game its own rate back for 20 s, then tries 60 again (waiting twice as long after each
 * failure, up to 160 s; a new stage starts over at 20 s). SFA_FPS_LOG=1 logs it all. */
int g_force_60fps = -1; /* set by runtime.c from the launcher setting; the environment wins */

/* VIWaitForRetrace: no waiting a whole retrace after a late frame. The game's frame end (fn_801759C0,
 * fn_80175CCC) swaps buffers, calls VIFlush, then always waits for the next retrace, and stores the
 * retrace count at 0x80386A28. On the console a frame that misses its retrace by 1 ms is therefore shown
 * 15.7 ms later, like a 30 fps frame; on a PC that can only just hold 60 that's most of the drops. When
 * a retrace has already passed since the last swap (at least 0x803869A0 of them, which the game sets to
 * 0), that wait is skipped and the frame is shown as soon as it's ready. Game time is unaffected: the
 * main loop still paces frames by its retrace budget (0x80385B40), so the game's own 30 fps holds, and a
 * frame that runs long just shows late. Every other caller waits as the SDK does. SFA_ELASTIC_VI=0
 * turns the skipping off. */
unsigned long g_vi_early; /* waits skipped, for SFA_FPS_LOG */
static unsigned long rep_early;
HLE(VIWaitForRetrace) {
    static int on = -1;
    if (on < 0) on = !getenv("SFA_ELASTIC_VI") || atoi(getenv("SFA_ELASTIC_VI")) != 0;
    uint32_t ret = c->lr;
    if (on && (ret == 0x80175A74u || ret == 0x80175BACu || ret == 0x80175D50u || ret == 0x80175E78u)) {
        uint32_t since = rd32(0x80386664u) - rd32(0x80386A28u), min = rd32(0x803869A0u);
        if (since >= (min ? min : 1) && since < 60) {
            g_vi_early++;
            return;
        }
    }
    /* the SDK's code, step by step: its stack frame (lr and r30/r31 saved), the same return addresses
     * for each call, interrupts off while it sleeps on the retrace queue until the retrace count changes */
    uint32_t sp = c->r[1];
    wr32(sp + 4, ret);
    c->r[1] = sp - 0x10;
    wr32(c->r[1], sp);
    wr32(c->r[1] + 0xC, c->r[31]);
    wr32(c->r[1] + 0x8, c->r[30]);
    c->lr = 0x80140588u; F_OSDisableInterrupts(c);
    c->r[30] = rd32(0x80386664u);
    c->r[31] = c->r[3];
    do {
        c->r[3] = 0x8038666Cu;
        c->lr = 0x80140598u; F_OSSleepThread(c);
    } while (rd32(0x80386664u) == c->r[30]);
    c->r[3] = c->r[31];
    c->lr = 0x801405ACu; F_OSRestoreInterrupts(c);
    c->r[31] = rd32(c->r[1] + 0xC);
    c->r[30] = rd32(c->r[1] + 0x8);
    c->r[1] = sp;
    c->lr = ret;
}

void rt_hook_8003AEB0(Ctx *c) {
    (void)c;
    static int log = -1, force;
    static uint32_t last, native = 60; /* the rate the game itself asked for in this stage */
    static double slow_ms = -1; /* SFA_FRAME_SLOW_MS=<ms> (testing): busy-wait that long each frame, as on a slower PC */
    if (slow_ms < 0) slow_ms = getenv("SFA_FRAME_SLOW_MS") ? atof(getenv("SFA_FRAME_SLOW_MS")) : 0;
    static double dump_every = -1; /* SFA_RAM_DUMP=<s> (testing): in a VS match, all of RAM to build/GF7E01/ramdump */
    if (dump_every < 0) dump_every = getenv("SFA_RAM_DUMP") ? atof(getenv("SFA_RAM_DUMP")) : 0;
    static int dump_menus = -1; /* SFA_RAM_DUMP_MENUS=1: in menus (state 6) instead of matches */
    if (dump_menus < 0) dump_menus = getenv("SFA_RAM_DUMP_MENUS") != NULL;
    if (dump_every > 0 && g_game_state == (dump_menus ? 6u : 22u)) {
        static uint64_t next_dump;
        static int n;
        uint64_t t = rt_timebase();
        if (!next_dump) { /* SFA_RAM_DUMP_FROM=<s>: not before that many seconds after launch */
            double from = getenv("SFA_RAM_DUMP_FROM") ? atof(getenv("SFA_RAM_DUMP_FROM")) : 0;
            next_dump = t + (uint64_t)(3 * 40500000.0);
            if (next_dump < (uint64_t)(from * 40500000.0)) next_dump = (uint64_t)(from * 40500000.0);
        }
        if (t >= next_dump && n < 60) {
            next_dump = t + (uint64_t)(dump_every * 40500000.0);
            char path[96];
            if (!n) {
#ifdef _WIN32
                system("if not exist build\\" RT_GAME_ID "\\ramdump mkdir build\\" RT_GAME_ID "\\ramdump");
#else
                system("mkdir -p build/" RT_GAME_ID "/ramdump");
#endif
            }
            snprintf(path, sizeof path, "build/" RT_GAME_ID "/ramdump/ram_%02d.bin", n++);
            FILE *f = fopen(path, "wb");
            if (f) { fwrite(g_mem, 1, PPC_MEM_SIZE, f); fclose(f); }
            extern volatile uint32_t g_video_frame_number;
            printf("[ramdump] %s at %.2f s, frame %u\n", path, t / 40500000.0, g_video_frame_number);
            fflush(stdout);
        }
    }
    if (slow_ms > 0 && (g_game_state == 16 || g_game_state == 22)) {
        uint64_t until = rt_timebase() + (uint64_t)(slow_ms * 40500.0);
        while (rt_timebase() < until) {}
    }
    if (log < 0) {
        log = getenv("SFA_FPS_LOG") != NULL;
        const char *e = getenv("SFA_60FPS");
        force = e ? atoi(e) != 0 : g_force_60fps > 0;
        if (force) printf("[fps-rate] 60 fps option on\n");
    }
    uint32_t rate = rd32(0x80385AF4u);
    if (rate != last) {
        if (log) {
            printf("[fps-rate] game frame rate %u -> %u (stage %u, state %u)\n", last, rate, rd8(0x802A2B60u + 0x13C),
                   g_game_state);
            fflush(stdout);
        }
        last = rate;
    }
    if (log) { /* every 10 s: frames, how far the game clock (0x802A2D3C, seconds) moved, and the rate in use */
        static uint64_t rep_start;
        static uint32_t rep_frames, rep_rate60;
        static float rep_clock;
        uint64_t t = rt_timebase();
        uint32_t cw = rd32(0x802A2D3Cu);
        float clock;
        memcpy(&clock, &cw, 4);
        if (!rep_start) { rep_start = t; rep_clock = clock; rep_frames = 0; rep_rate60 = 0; }
        rep_frames++;
        rep_rate60 += rate == 60; /* as the frame began: 60 unless the game (or a fallback) set 30 since */
        if (t - rep_start >= 10ull * 40500000ull) {
            double secs = (double)(t - rep_start) / 40500000.0;
            printf("[fps-rate] 10 s: stage %u state %u: %.1f fps, game clock +%.2f s (%.2fx real time), "
                   "%u%% of frames at the 60 rate, %lu late frames shown at once\n", rd8(0x802A2B60u + 0x13C),
                   g_game_state, rep_frames / secs, clock - rep_clock, (clock - rep_clock) / secs,
                   100 * rep_rate60 / rep_frames, g_vi_early - rep_early);
            rep_early = g_vi_early;
            fflush(stdout);
            rep_start = t;
            rep_clock = clock;
            rep_frames = rep_rate60 = 0;
        }
    }
    if (!force) return;
    static double force_from = -1; /* SFA_60FPS_FROM=<s> (testing): the option only from that many seconds on */
    if (force_from < 0) force_from = getenv("SFA_60FPS_FROM") ? atof(getenv("SFA_60FPS_FROM")) : 0;
    if (force_from > 0 && rt_timebase() < (uint64_t)(force_from * 40500000.0)) return;
    /* keeping up? frames counted per second of wall time while a part is played */
    static uint64_t window_start, retry_at;
    static uint32_t frames, slow_secs, wait_secs = 20, stage = 0xFFFFFFFFu;
    static int backed_off;
    uint64_t now = rt_timebase();
    uint32_t cur_stage = rd8(0x802A2B60u + 0x13C);
    static uint32_t last_state;
    int launched = g_game_state == 7 && last_state != 7; /* the menus start a stage (Mission 1 is stage 0, as at boot) */
    last_state = g_game_state;
    if (cur_stage != stage || launched) { /* a new stage: start with a short wait; its own rate is 60 until it sets another */
        stage = cur_stage;
        wait_secs = 20;
        native = 60;
    }
    /* the game asked for another rate since the last frame; not an in-engine cutscene's (state 9): Mission 1's
     * intro set 30 and its flight, which the game runs at 60, could then be dropped to 30 */
    if (rate != 60 && g_game_state != 9) native = rate;
    if (backed_off) {
        if (now < retry_at) return; /* the game's own rate */
        backed_off = 0;
        slow_secs = 0;
        window_start = 0;
        printf("[fps-rate] trying 60 fps again\n");
    }
    static uint64_t playing_since;
    /* a story part (16) or a VS match (22) is being played */
    if (g_game_state != 16 && g_game_state != 22) { window_start = 0; slow_secs = 0; playing_since = 0; }
    else if (!playing_since) playing_since = now;
    else if (now - playing_since < 5ull * 40500000ull) { /* the first seconds of play: loading hitches, shaders */ }
    else if (!window_start) { window_start = now; frames = 0; }
    else if (++frames, now - window_start >= 40500000ull) {
        double fps = frames * 40500000.0 / (double)(now - window_start);
        slow_secs = fps < 54.0 ? slow_secs + 1 : 0;
        window_start = now;
        frames = 0;
        static int no_fallback = -1; /* SFA_NO_FALLBACK=1 (testing): stay at 60 regardless */
        if (no_fallback < 0) no_fallback = getenv("SFA_NO_FALLBACK") != NULL;
        if (slow_secs >= 2 && native != 60 && !no_fallback) { /* where the game itself runs at 60 (flight), there's nothing lower to go back to */
            backed_off = 1;
            retry_at = now + (uint64_t)wait_secs * 40500000ull;
            if (rd32(0x80385AF4u) == 60) wr32(0x80385AF4u, native);
            last = native;
            printf("[fps-rate] can't hold 60 fps here (%.0f): back to the game's own %u fps for %u s\n", fps, native,
                   wait_secs);
            if (wait_secs < 160) wait_secs *= 2; /* failing again soon: wait longer, so it doesn't keep switching */
            fflush(stdout);
            return;
        }
    }
    if (rate != 60) {
        wr32(0x80385AF4u, 60);
        last = 60;
    }
}

/* PSVECNormalize(src, dst): with SFA_VEC_DEBUG=1, log inputs that aren't zero but whose squared length
 * is zero in single precision (normalising them gives infinities), with the caller. */
void rt_hook_8013B2EC(Ctx *c) {
    static int dbg = -1, shown;
    if (dbg < 0) dbg = getenv("SFA_VEC_DEBUG") != NULL;
    if (!dbg || shown >= 40) return;
    float v[3];
    uint32_t w[3];
    for (int k = 0; k < 3; k++) { w[k] = rd32(c->r[3] + 4 * (uint32_t)k); memcpy(&v[k], &w[k], 4); }
    float len2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
    if (len2 == 0.0f && (v[0] != 0 || v[1] != 0 || v[2] != 0)) {
        shown++;
        printf("[vec] PSVECNormalize of a tiny vector (%g, %g, %g) [%08X %08X %08X] from %s\n", v[0], v[1], v[2], w[0],
               w[1], w[2], rt_func_containing(c->lr));
        fflush(stdout);
    }
}

/* Story stages and other pilots (see rt_hook_8005F470). fn_8005ECA4(stage) runs a story stage's asset script,
 * which queues the stage's packs into the pack buffer (base 0x80385BDC, size 0x80385BE0, used 0x80385BF0;
 * fn_80017958 refuses a pack that doesn't fit, error 0x80385BE8 = 0x7E). Another pilot's packs (per-character table
 * at 0x80229120: story models +0x4C, motions +0x58, voice +0x64) are loaded right before the script of the stage
 * that loads the mission: the boss parts take the last model pack off and put another there (fn_80017064), so the
 * pilot's can't be the last. Their models go to a place of their own above the game's RAM (STORY_PILOT_ROOM): Mission
 * 9's packs leave room for one pilot only, and two (story co-op) crashed it. */
static void log_pack_buffer(const char *when) {
    printf("[stage] pack buffer %s: models %X of %X, motions %X of %X; errors %X %X %X\n", when, rd32(0x80385BF0u),
           rd32(0x80385BE0u), rd32(0x80385F78u), rd32(0x80385F58u), rd32(0x80385BE8u), rd32(0x80385F44u), rd32(0x80385C28u));
}

/* queue one character's packs; 0, or -1 when one doesn't fit */
static int story_char_queue_one(Ctx *c, int ch, uint32_t stage) {
    int16_t model = (int16_t)rd16(0x80229120u + 0x4C + ch * 2), motion = (int16_t)rd16(0x80229120u + 0x58 + ch * 2);
    int16_t voice = (int16_t)rd16(0x80229120u + 0x64 + ch * 2);
    /* missions whose own packs have the character's story models already: Slippy's in Mission 3, Krystal's in 6
     * and 9. Mission 3 asks for Slippy's motions itself too, and must find them not loaded: a pack that's there is
     * skipped without taking its entry from the mission's bundle (.fpc), and every entry after it goes wrong */
    int has_model = (ch == 2 && stage == 9) || (ch == 3 && (stage == 19 || stage == 27)), has_motion = ch == 2 && stage == 9;
    int r_voice, r_motion = 1, r_model = 1;
    Ctx saved = *c;
    /* (the voice first, as VS does: its samples pass through the free part of the model buffer) */
    c->r[3] = (uint32_t)(int32_t)voice;
    c->r[4] = 0;
    F_fn_80019344(c);
    r_voice = (int)c->r[3];
    *c = saved;
    if (!has_motion) {
        c->r[3] = (uint32_t)(int32_t)motion;
        c->r[4] = 1; /* the story's set: mot_pack_0X_2 */
        F_fn_800954EC(c);
        r_motion = (int)c->r[3];
        *c = saved;
    }
    if (!has_model) {
        c->r[3] = (uint32_t)(int32_t)model;
        c->r[4] = 0;
        F_fn_80017958(c);
        r_model = (int)c->r[3];
        *c = saved;
        if (r_model == 0) g_story_packs++;
    }
    printf("[stage] character %d's packs: voice %d (%d), motions %d (%d), models %d (%d)\n", ch, voice, r_voice, motion,
           r_motion, model, r_model);
    return r_voice < 0 || r_motion < 0 || r_model < 0 ? -1 : 0;
}

/* Load them now, as VS mode does: from the disc (0x80386148 clear: story stages take packs from the stage's
 * bundle, which only has the mission's own), waiting until they're in (pumping the loads frame by frame, so the
 * disc interrupts and load callbacks run). */
static void story_char_load_now(Ctx *c, uint32_t stage) {
    uint8_t bundle = rd8(0x80386148u);
    Ctx saved = *c;
    uint32_t used = rd32(0x80385BF0u), done = rd32(0x80385BE4u), size = rd32(0x80385BE0u); /* used: queued, done: loaded */
    uint32_t room = 0x80000000u + PPC_MEM_SIZE - STORY_PILOT_ROOM - rd32(0x80385BDCu); /* as an offset in the buffer */
    uint32_t packs = rd32(0x80385BD8u); /* how many model packs are in (their numbers 0x8029AD90, their places 0x8029AECC) */
    log_pack_buffer("before the pilot's");
    wr32(0x80385BF0u, room);
    wr32(0x80385BE4u, room);
    wr32(0x80385BE0u, room + STORY_PILOT_ROOM);
    wr8(0x80386148u, 0);
    if (g_story_char > 0 && story_char_queue_one(c, g_story_char, stage)) {
        printf("[stage] character %d's packs don't fit: player 1 stays Fox\n", g_story_char);
        g_story_char = -1;
        wr8(0x802A2CA3u, 0);
        wr8(0x802A2E4Bu, 0);
    }
    if (g_story_char2 > 0 && g_story_char2 != g_story_char && story_char_queue_one(c, g_story_char2, stage)) {
        printf("[stage] character %d's packs don't fit: player 2 stays Fox\n", g_story_char2);
        g_story_char2 = -1;
    }
    int frames = 0;
    for (; frames < 600; frames++) {
        c->lr = 0x8005ECA4u;
        F_fn_8001A24C(c); /* the load pump: the stage setup calls it every frame while it loads */
        *c = saved;
        c->lr = 0x8005ECA4u;
        F_fn_8001A128(c); /* bytes still to load; then the queues: models, voices, motions */
        if (c->r[3] == 0 && !rd32(0x80385BECu) && !rd32(0x80385C18u) && !rd32(0x80385F74u)) break;
        *c = saved;
        c->lr = 0x8005ECA4u;
        F_VIWaitForRetrace(c);
        *c = saved;
    }
    *c = saved;
    /* the disc requests they used stay "done" (state 3) in the request table (96 slots of 0x44 at
     * 0x8029C640, state at +0x38); story stages never use it, and bundle-mode load callbacks that see
     * state 3 in their slot take the data for a disc read, so those slots are emptied again */
    for (uint32_t i = 0; i < 96; i++) {
        uint32_t slot = 0x8029C640u + i * 0x44u;
        if ((int16_t)rd16(slot + 0x38) == 3) wr16(slot + 0x38, 0);
    }
    wr8(0x80386148u, bundle);
    printf("[stage] the pilot's packs loaded after %d frames\n", frames);
    log_pack_buffer("with the pilot's");
    if (rd32(0x80385BE8u) || rd32(0x80385F44u) || rd32(0x80385BECu) || rd32(0x80385F74u)) {
        /* a pilot whose models didn't load would be invisible: Fox instead */
        printf("[stage] the pilot's packs failed to load: Fox instead\n");
        g_story_char = g_story_char2 = -1;
        wr8(0x802A2CA3u, 0);
        wr8(0x802A2E4Bu, 0);
        wr32(0x80385BE8u, 0);
        wr32(0x80385F44u, 0);
    }
    /* leaving the mission takes the packs off one by one, and the next load goes where the last one taken off was
     * (fn_80016FA8): for the pilots' that must be here, not their own place, or the title's voices run past the end */
    for (uint32_t i = packs; i < rd32(0x80385BD8u); i++) wr32(0x8029AECCu + i * 4, used);
    wr32(0x80385BE4u, done);
    wr32(0x80385BF0u, used); /* the mission's own go where they always do */
    wr32(0x80385BE0u, size);
    fflush(stdout);
}
void rt_hook_8005ECA4(Ctx *c) {
    if (!g_story_fresh) return;
    g_story_fresh = 0;
    story_char_load_now(c, c->r[3]);
}

/* fn_80016ED0(n): the result screen (m3) takes the mission's model packs off again, all but the first n (1: the
 * portraits are in it); the pilots' are below that one, so they stay too */
void rt_hook_80016ED0(Ctx *c) { c->r[3] += (uint32_t)g_story_packs; }

/* The player's shadow in story mode: fn_800A33BC draws a simple model of the pilot (the second of their pair in
 * 0x8022BE28) in one colour into the shadow picture, seen from the light, with fn_80092E60(model, pose slot, place,
 * colour); their weapon follows. Falco's, Slippy's and Krystal's story packs (62-64) don't have that model, so only
 * the weapon cast a shadow. For them the body itself is drawn there, and the head, which is a model of its own
 * (0x8022BE58), at its joint as fn_80077D3C puts it; both with the simple model's skeleton (player+0x354). */
static int model_loaded(Ctx *c, uint32_t id) {
    Ctx saved = *c;
    c->r[3] = id;
    F_fn_80169320(c);
    int there = c->r[3] != 0;
    *c = saved;
    return there;
}
int rt_skip_80092E60(Ctx *c) {
    if (c->lr != 0x800A3690u || model_loaded(c, c->r[3])) return 0;
    uint32_t player = c->r[30], ch = rd8(player + 0x1FB), skel = rd32(player + 0x354), place = c->r[5], colour = c->r[6];
    if (ch > 5 || !ppc_is_ram(skel)) return 0;
    uint32_t body = rd16(0x8022BE28u + ch * 4), head = rd16(0x8022BE58u + ch * 4);
    const uint32_t joints = 0x802CAFF0u, base = 0x802CD650u; /* where the game's own draw puts these matrices */
    Ctx saved = *c;
    uint32_t sp = c->r[1] - 0x60, m = sp + 0x20; /* room for a matrix below the caller's frame */
    wr32(sp, c->r[1]);
    c->r[1] = sp;
    Ctx in = *c;
    /* no in-view check of each part (2 is the usual), as when the body itself is drawn */
    uint32_t check = rd32(0x80385938u);
    wr32(0x80385938u, 0);
#define CALL(f, a, b, d) (c->r[3] = (a), c->r[4] = (b), c->r[5] = (d), f(c), *c = in)
    if (model_loaded(c, body)) {
        int n = (int16_t)rd16(skel + 4);
        for (int i = 0; i < n && i < 36; i++) {
            CALL(F_fn_80014538, m, skel + 0x48 + (uint32_t)i * 0x30, skel + 0x708 + (uint32_t)i * 0x30);
            CALL(F_fn_80011CCC, joints + (uint32_t)i * 0x40, m, 0);
        }
        CALL(F_fn_80011CCC, base, place, 0);
        CALL(F_fn_8015D214, base, 0, 0);
        CALL(F_fn_80162468, body, joints, colour);
    }
    if (model_loaded(c, head)) {
        CALL(F_fn_80014538, m, skel + 0x198, skel + 0x858);
        CALL(F_fn_800134B4, m, m, place);
        CALL(F_fn_80011CCC, base, m, 0);
        CALL(F_fn_8015D214, base, 0, 0);
        CALL(F_fn_80162378, head, colour, 0);
    }
#undef CALL
    wr32(0x80385938u, check);
    *c = saved;
    return 1;
}

/* fn_80169524(model ID): the model registry search (101 hash buckets at 0x802FA458, each a search tree of
 * nodes {key, lower, higher, model}; 0x802FA5EC is the end marker). */
void rt_hook_80169524(Ctx *c) {
    static uint32_t trace_id = 1; /* SFA_TRACE_ID=<hex> (debugging): the guest call stack of each lookup of that ID */
    if (trace_id == 1) trace_id = getenv("SFA_TRACE_ID") ? (uint32_t)strtoul(getenv("SFA_TRACE_ID"), NULL, 16) : 0;
    if (trace_id && c->r[3] == trace_id) {
        static uint32_t seen[64];
        static int nseen;
        uint32_t key = c->lr, sp = c->r[1];
        char line[600];
        int n = snprintf(line, sizeof line, "[trace] lookup %08X: %s", trace_id, rt_func_containing(c->lr));
        for (int k = 0; k < 10 && sp && ppc_is_ram(sp); k++) {
            uint32_t next = rd32(sp);
            if (!ppc_is_ram(next) || next <= sp) break;
            uint32_t ra = rd32(next + 4);
            key = key * 31 + ra;
            if (n < (int)sizeof line - 80) n += snprintf(line + n, sizeof line - (size_t)n, " < %s (%08X)", rt_func_containing(ra), ra);
            sp = next;
        }
        int known = 0;
        for (int i = 0; i < nseen; i++) known |= seen[i] == key;
        if (!known && nseen < 64) { seen[nseen++] = key; printf("%s\n", line); fflush(stdout); }
    }
}

/* GXInitTexObj(obj, image, w, h, format, ...): SFA_TRACE_TEX=<hex image address> (debugging): the guest
 * call stack of each distinct place that sets up a texture object for that image */
void rt_hook_80159B4C(Ctx *c) {
    static uint32_t want = 1;
    if (want == 1) want = getenv("SFA_TRACE_TEX") ? (uint32_t)strtoul(getenv("SFA_TRACE_TEX"), NULL, 16) : 0;
    if (!want || c->r[4] != want) return;
    static uint32_t seen[64];
    static int nseen;
    uint32_t key = c->lr, sp = c->r[1];
    char line[700];
    int n = snprintf(line, sizeof line, "[trace] texture %08X set up: %s (%08X)", want, rt_func_containing(c->lr), c->lr);
    for (int k = 0; k < 12 && sp && ppc_is_ram(sp); k++) {
        uint32_t next = rd32(sp);
        if (!ppc_is_ram(next) || next <= sp) break;
        uint32_t ra = rd32(next + 4);
        key = key * 31 + ra;
        if (n < (int)sizeof line - 80) n += snprintf(line + n, sizeof line - (size_t)n, " < %s (%08X)", rt_func_containing(ra), ra);
        sp = next;
    }
    for (int i = 0; i < nseen; i++) if (seen[i] == key) return;
    if (nseen < 64) seen[nseen++] = key;
    printf("%s\n", line);
    fflush(stdout);
}

/* Widescreen camera (see hle_overrides.txt, fn_8015F068). The camera setup fn_800182F0 keeps the view's
 * horizontal field of view (binary angle, camera +0x14) and height / width (+0x20); everything else is
 * derived from them right after: the projection, and the half-angle sine/cosine the game culls objects
 * against (+0x94..+0xA0, used by many draw functions). A view over the whole screen is shown 4/3 as wide
 * in widescreen, so here it gets the field of view that really covers (tan * 4/3) and height / width
 * * 3/4: the vertical view, and so the picture, stay the same, the projection is already wide (gx.c
 * then leaves it alone), and objects at the sides are no longer culled as off screen. In a VS match
 * (state 22) the split screen's views are shown 4/3 as wide too, so they're widened the same way (2
 * players: 640 x 222 each, 3-4: 318 x 222); the bots' hidden views (64 wide, see bots.c) and narrower
 * views elsewhere keep theirs. SFA_WIDE_CAMERA=0 (testing): the game's own 4:3 camera. */
static int wide_view(uint32_t cam) {
    if (!ppc_is_ram(cam)) return 0;
    extern int g_net_solo;
    if (g_net_solo && g_game_state == 22) return 1; /* netplay, a view each: every view alike (bots.c) */
    float w = u2f(rd32(cam + 0x18));
    extern uint32_t g_coop_p2; /* story co-op (coop.c): its split screen's views too */
    return w >= 632.0f || ((g_game_state == 22 || (g_coop_p2 && g_game_state == 16)) && w >= 300.0f);
}

/* Culling margin. The draw functions cull an object when its bounding sphere is wholly outside the
 * camera's side planes (fn_80068C7C and its like: half-angle sine and cosine at +0x94/+0x98, negated at
 * +0x9C/+0xA0, the height's share at +0x20), and many spheres are smaller than their models, so things
 * vanished and reappeared at the edges of the picture as the camera turned (on the console too; more
 * noticeable in widescreen and VS). fn_800182F0 stores those values, then calls fn_8015F068 again
 * (returning to 0x800184C8) for the projection: there they're rewritten for a half-angle SFA_CULL_MARGIN
 * degrees wider (default 25, at most 85; 0 = the game's own). The picture and projection don't change;
 * only objects just off screen are drawn as well. */
static void cull_margin(Ctx *c) {
    static double margin = -10000;
    if (margin < -1000) margin = getenv("SFA_CULL_MARGIN") ? atof(getenv("SFA_CULL_MARGIN")) : 25.0;
    uint32_t cam = c->r[29];
    if (margin == 0 || !ppc_is_ram(cam)) return;
    int fov = (int16_t)rd16(cam + 0x14);
    if (fov <= 1 || fov >= 0x7FFF) return;
    const double pi = 3.14159265358979323846;
    double half = fov * 0.5 * pi / 32768.0 + margin * pi / 180.0;
    if (half > 85.0 * pi / 180.0) half = 85.0 * pi / 180.0;
    if (half < 0.02) half = 0.02;
    float sn = (float)sin(half), cs = (float)cos(half);
    wr32(cam + 0x94, f2u(sn));
    wr32(cam + 0x98, f2u(cs));
    wr32(cam + 0x9C, f2u(-sn));
    wr32(cam + 0xA0, f2u(-cs));
}

/* Draw distance. The draw functions also cull an object whose bounding sphere is farther from the camera
 * than the cull distance at 0x80385DD4 (fn_80068C7C: x^2+y^2+z^2 against (that + the radius)^2); an object
 * not drawn can't be locked onto either. fn_80072930 copies that distance from the view's entry in a table
 * (0x802BD060, per port; fn_80071E58 fills it with the stage's view distance times the scale at 0x80385B00:
 * ~535-604 in Mission 2's first part) just before each view is drawn. Here it's multiplied afterwards by
 * g_draw_distance (SFA_DRAW_DISTANCE=<factor>; 1 = the game's own). */
double g_draw_distance = 1.0;
int rt_skip_80072930(Ctx *c) {
    static int inside, env = -1;
    if (env < 0) {
        env = getenv("SFA_DRAW_DISTANCE") != NULL;
        if (env) g_draw_distance = atof(getenv("SFA_DRAW_DISTANCE"));
    }
    if (inside || !(g_draw_distance > 1.0)) return 0;
    inside = 1;
    rt_call(c, 0x80072930u);
    inside = 0;
    wr32(0x80385DD4u, f2u((float)(u2f(rd32(0x80385DD4u)) * g_draw_distance)));
    return 1;
}

/* (testing) SFA_DRAW_DISTANCE_LOG=1: every 5 s, how many culling tests (fn_80068C7C: r3 the position, f1 the
 * radius; the camera at 0x80385190, its position at +0x50) had the object farther than the cull distance in
 * use, and how many of those would be within the game's own one times 3. */
void rt_hook_80068C7C(Ctx *c) {
    static int on = -1;
    static unsigned long tests, far, far3;
    static uint64_t next;
    if (on < 0) on = getenv("SFA_DRAW_DISTANCE_LOG") != NULL;
    if (!on || !ppc_is_ram(c->r[3])) return;
    uint32_t cam = rd32(0x80385190u);
    if (!ppc_is_ram(cam)) return;
    double dx = u2f(rd32(c->r[3])) - u2f(rd32(cam + 0x50)), dy = u2f(rd32(c->r[3] + 4)) - u2f(rd32(cam + 0x54)),
           dz = u2f(rd32(c->r[3] + 8)) - u2f(rd32(cam + 0x58));
    double d = sqrt(dx * dx + dy * dy + dz * dz) - c->f[1].ps0, lim = u2f(rd32(0x80385DD4u));
    double own = lim / (g_draw_distance > 1.0 ? g_draw_distance : 1.0);
    tests++;
    if (d > own) { far++; if (d <= own * 3) far3++; }
    if (rt_timebase() >= next) {
        if (next) printf("[draw] %lu culling tests: %lu beyond the game's draw distance (%.0f), %lu of them within 3x; "
                         "in use %.0f\n", tests, far, own, far3, lim);
        fflush(stdout);
        tests = far = far3 = 0;
        next = rt_timebase() + 5ull * 40500000ull;
    }
}

void rt_hook_8015F068(Ctx *c) {
    if (c->lr == 0x800184C8u) { cull_margin(c); return; }
    static int on = -1;
    if (on < 0) on = !getenv("SFA_WIDE_CAMERA") || atoi(getenv("SFA_WIDE_CAMERA")) != 0;
    if (!g_widescreen || !on || c->lr != 0x80018408u) return;
    uint32_t cam = c->r[29];
    if (!wide_view(cam)) return;
    int fov = (int16_t)rd16(cam + 0x14);
    if (fov <= 1 || fov >= 0x7FFF) return;
    const double unit = 3.14159265358979323846 / 32768.0; /* radians per binary-angle step */
    double half = atan(tan(fov * 0.5 * unit) * (4.0 / 3.0));
    int wide = (int)(half * 2.0 / unit + 0.5);
    if (wide > 0x7FF0) wide = 0x7FF0;
    wr16(cam + 0x14, (uint16_t)wide);
    c->r[3] = (uint32_t)(wide >> 1); /* the call's argument, already loaded from +0x14 */
    wr32(cam + 0x20, f2u(u2f(rd32(cam + 0x20)) * 0.75f));
}

/* Widescreen projection (see hle_overrides.txt, fn_801803D0 and fn_80180598). The graphics library's 3D
 * projection gets the horizontal field of view (r3, a binary angle) and the height's share (f1: the matrix's
 * y scale is the x scale times f1). For the gameplay camera (fn_8003D9D4) and the cutscene camera
 * (fn_800ACF04, which also uses the lens-shifted variant fn_80180598), when they fill the screen (or are a VS
 * view, see wide_view), the angle is
 * widened so the view covers the 16:9 picture and f1 grows by 4/3 so the vertical view stays the same. The game
 * then draws and culls for the whole picture (gx.c no longer stretches it). */
static void widen_projection(Ctx *c) {
    static int on = -1;
    if (on < 0) on = !getenv("SFA_WIDE_CAMERA") || atoi(getenv("SFA_WIDE_CAMERA")) != 0;
    if (!g_widescreen || !on) return;
    uint32_t cam = rd32(0x80385190u);
    if (!wide_view(cam)) return;
    int fov = (int)(int32_t)c->r[3];
    if (fov <= 1 || fov >= 0x7FFF) return;
    const double unit = 3.14159265358979323846 / 32768.0;
    double half = atan(tan(fov * 0.5 * unit) * (4.0 / 3.0));
    int wide = (int)(half * 2.0 / unit + 0.5);
    if (wide > 0x7FF0) wide = 0x7FF0;
    double sy = tan(fov * 0.5 * unit) / tan(half); /* keeps cot(angle/2) * f1 (the y scale) as it was */
    c->r[3] = (uint32_t)wide;
    c->f[1].ps0 = c->f[1].ps0 / sy;
}

static void proj_debug(Ctx *c, const char *which) {
    static int dbg = -1; static uint32_t seen[64]; static int n;
    if (dbg < 0) dbg = getenv("SFA_PROJ_DEBUG") != NULL;
    if (!dbg || (g_game_state != 22 && g_game_state != 16)) return;
    uint32_t key = c->lr ^ ((uint32_t)which[0] << 24);
    for (int i = 0; i < n; i++) if (seen[i] == key) return;
    if (n < 64) seen[n++] = key;
    uint32_t cam = rd32(0x80385190u);
    printf("[proj] %s from %08x fov %d f1 %.3f near %.2f far %.0f cam w %.0f%s", which, c->lr, (int)(int32_t)c->r[3],
           c->f[1].ps0, c->f[2].ps0, c->f[3].ps0, ppc_is_ram(cam) ? u2f(rd32(cam + 0x18)) : -1.0f, "\n");
    fflush(stdout);
}
void rt_hook_801803D0(Ctx *c) {
    proj_debug(c, "proj");
    if (c->lr == 0x8003DA40u || c->lr == 0x800AEB4Cu || c->lr == 0x800AEA50u) widen_projection(c);
}

void rt_hook_80180598(Ctx *c) {
    proj_debug(c, "lens");
    if (c->lr >= 0x800ACF04u && c->lr < 0x800AF724u) widen_projection(c); /* only the cutscene camera calls it */
}

/* The graphics library's cull planes. fn_801803D0 (the 3D projection) ends by building, at 0x802FA0F0, the four
 * side planes of the view (through the eye; plane k is column k: x row 0, y row 1, z row 2) from the projection,
 * then calls fn_80174E28 (returning to 0x80180564). The library drops each model part whose bounding sphere is
 * wholly outside one of them (fn_801626CC and its like), and big models such as the Great Fox have parts whose
 * spheres are smaller than the part: on the Great Fox VS map whole hull sections vanished while still on screen
 * at the sides as the camera turned. So the planes are turned outwards here by SFA_CULL_MARGIN degrees too
 * (default 25; the view itself is unchanged), and only parts well off screen are dropped. SFA_PROJ_DEBUG=1
 * logs the planes in a match. */
void rt_hook_80174E28(Ctx *c) {
    if (c->lr != 0x80180564u) return;
    static double margin = -10000;
    if (margin < -1000) margin = getenv("SFA_CULL_MARGIN") ? atof(getenv("SFA_CULL_MARGIN")) : 25.0;
    static int dbg = -1, n;
    if (dbg < 0) dbg = getenv("SFA_PROJ_DEBUG") != NULL;
    if (margin != 0) {
        const double pi = 3.14159265358979323846, add = margin * pi / 180.0;
        for (int k = 0; k < 4; k++) {
            uint32_t ax = 0x802FA0F0u + 4 * (uint32_t)k + (k & 1 ? 16u : 0u); /* x (planes 0, 2) or y (1, 3) */
            uint32_t az = 0x802FA0F0u + 32 + 4 * (uint32_t)k;
            double nx = u2f(rd32(ax)), nz = u2f(rd32(az)), len = sqrt(nx * nx + nz * nz);
            if (len < 1e-6) continue;
            /* the normal (nx, nz) = len * (cos h, sin h) for a half-angle h: make it h + margin */
            double h = atan2(nz, fabs(nx)) + add;
            if (h > 89.0 * pi / 180.0) h = 89.0 * pi / 180.0;
            wr32(ax, f2u((float)(len * cos(h) * (nx < 0 ? -1.0 : 1.0))));
            wr32(az, f2u((float)(len * sin(h))));
        }
    }
    if (dbg && g_game_state == 22 && n < 4) {
        n++;
        for (int r = 0; r < 4; r++)
            printf("[planes]   %.4f %.4f %.4f %.4f\n", u2f(rd32(0x802FA0F0u + 16 * r)), u2f(rd32(0x802FA0F4u + 16 * r)),
                   u2f(rd32(0x802FA0F8u + 16 * r)), u2f(rd32(0x802FA0FCu + 16 * r)));
        fflush(stdout);
    }
}
