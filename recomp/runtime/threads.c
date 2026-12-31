/* threads.c - guest threads, context switching and interrupt delivery.
 *
 * THREADS. The Dolphin OS scheduler (recompiled as-is) switches threads in SelectThread():
 *     if (!(cur->context.state & EXC) && OSSaveContext(&cur->context)) return;  // resumed later
 *     ... pick next ...
 *     OSLoadContext(&next->context);                                          // never returns
 * Compiled code cannot swap stacks, so every guest thread runs on its own host thread with its own
 * CPU state (Ctx), and a baton makes sure exactly one of them runs at a time, like the single
 * Gekko core. OSSaveContext() records which guest OSContext the calling host thread owns;
 * OSLoadContext() hands the baton to the host thread owning that context (starting a new host
 * thread the first time a context created by OSCreateThread() is loaded) and parks the caller
 * until its own context is loaded again. When the caller resumes, OSLoadContext() simply returns,
 * which leaves SelectThread() exactly as "OSSaveContext() returned 1" would have.
 *
 * INTERRUPTS. Generated code calls RT_SAFEPOINT at every loop back-edge. Every few thousand
 * safepoints the runtime checks its device timers; if an interrupt is due and the running
 * thread has MSR[EE] set, it performs what the exception vector + __OSDispatchInterrupt would:
 * save the registers into the current OSContext (marked EXC), call the SDK's registered handler
 * from the table at 0x80003040 with the scheduler disabled, then __OSReschedule().
 */
#include <stdio.h>
#include <stdlib.h>
#include <setjmp.h>
#include <time.h>
#include "funcs.h"
#include "runtime.h"
#include "gx.h"

#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
typedef SRWLOCK Mutex;
typedef CONDITION_VARIABLE Cond;
#define MUTEX_INIT SRWLOCK_INIT
#define COND_INIT CONDITION_VARIABLE_INIT
static void lock(Mutex *m) { AcquireSRWLockExclusive(m); }
static void unlock(Mutex *m) { ReleaseSRWLockExclusive(m); }
static void wait(Cond *cv, Mutex *m) { SleepConditionVariableSRW(cv, m, INFINITE, 0); }
static void broadcast(Cond *cv) { WakeAllConditionVariable(cv); }
#define THREAD_LOCAL __declspec(thread)
#else
#include <pthread.h>
typedef pthread_mutex_t Mutex;
typedef pthread_cond_t Cond;
#define MUTEX_INIT PTHREAD_MUTEX_INITIALIZER
#define COND_INIT PTHREAD_COND_INITIALIZER
static void lock(Mutex *m) { pthread_mutex_lock(m); }
static void unlock(Mutex *m) { pthread_mutex_unlock(m); }
static void wait(Cond *cv, Mutex *m) { pthread_cond_wait(cv, m); }
static void broadcast(Cond *cv) { pthread_cond_broadcast(cv); }
#define THREAD_LOCAL _Thread_local
#endif

/* ---- guest OS layout ------------------------------------------------------------------------- */

#define OS_CURRENT_CONTEXT 0x800000D4u  /* OSContext* of the running thread / exception */
#define OS_CURRENT_THREAD 0x800000E4u   /* OSThread* */
#define OS_HANDLER_TABLE 0x80003040u    /* __OSInterruptHandler[32] */
#define MSR_EE 0x8000u
#define CTX_STATE 0x1A2u
#define CTX_STATE_EXC 0x02u

/* ---- host threads ---------------------------------------------------------------------------- */

typedef struct HThread {
    Ctx *c;
    uint32_t saved_ctx;    /* guest OSContext this thread parked itself in (OSSaveContext) */
    uint32_t irq_ctx[8];   /* contexts saved on exception entry, innermost last */
    jmp_buf irq_jmp[8];    /* where "return from exception" (loading irq_ctx[i]) lands */
    int irq_depth;
    uint32_t resume_ctx;   /* the context whose loading woke this thread */
    int exiting;           /* thread function returned; it is running OSExitThread */
    uint32_t start_pc, exit_pc;
    int id;
#ifdef _WIN32
    HANDLE os;             /* the host thread (SFA_PROFILE_NATIVE samples it) */
#endif
} HThread;

#define MAX_THREADS 64
static HThread *g_threads[MAX_THREADS];
static int g_thread_count;
static int g_next_thread_id = 1; /* ids for log lines; 0 is the main thread */
static HThread *g_running;
static Mutex g_lock = MUTEX_INIT;
static Cond g_cv = COND_INIT;
static THREAD_LOCAL HThread *t_self;

int g_safepoint_budget = 4096;

/* ---- deterministic time (netplay) ------------------------------------------------------------------
 * Normally the guest's time base (mftb, OSGetTime), the decrementer, the retrace and the audio DMA follow
 * the host's clock, so the same input can play out a little differently from run to run. With g_det set
 * (netplay, or SFA_DETERMINISTIC=1) the guest gets a virtual time base instead, g_vtime: it advances by a
 * fixed amount per loop back-edge the guest executes (counted through the safepoint budget) and, when no
 * guest thread is runnable, jumps to the next timed event (retrace, decrementer, audio DMA). Every
 * interrupt then lands at the same point of the guest's execution in every run. The host only paces it:
 * at safepoints it sleeps while g_vtime is ahead of the real clock. */
int g_det;
uint64_t g_vtime;
#define DET_TICKS_PER_BACKEDGE 3u /* time base ticks (1/40.5 MHz) per loop iteration: about 36 CPU cycles */
static int g_budget_start = 4096;
/* Drawing takes no game time (netplay). Each machine draws less of the other players' views than of its own, and a
 * slow one leaves out some pictures (bots.c), so the back-edges spent on drawing differ from machine to machine:
 * between rt_time_freeze(1) and (0) they aren't counted, and an interrupt raised meanwhile waits for the end. */
static int g_frozen, g_frozen_raise, g_frozen_left;
static void set_budget(int v) {
    if (g_frozen) { if (v == 0) g_frozen_raise = 1; return; }
    if (g_det) {
        int done = g_budget_start - g_safepoint_budget; /* back-edges since the budget was last set */
        if (done > 0) g_vtime += (uint64_t)done * DET_TICKS_PER_BACKEDGE;
    }
    g_safepoint_budget = v;
    g_budget_start = v;
}
/* the virtual time base now: what's banked plus the back-edges since (the guest reads it in tight loops,
 * e.g. AIInit timing the audio sample counter, so it has to move between safepoints too) */
uint64_t rt_vtime_now(void) {
    int done = g_budget_start - (g_frozen ? g_frozen_left : g_safepoint_budget);
    return g_vtime + (done > 0 ? (uint64_t)done * DET_TICKS_PER_BACKEDGE : 0);
}

void rt_time_freeze(int on) {
    if (!g_det) return;
    if (on) {
        if (g_frozen++) return;
        g_frozen_left = g_safepoint_budget;
        g_frozen_raise = 0;
        g_safepoint_budget = 0x7FFFFFFF;
    } else {
        if (!g_frozen || --g_frozen) return;
        g_safepoint_budget = g_frozen_left;
        if (g_frozen_raise) set_budget(0);
    }
}

Ctx *rt_current_ctx(void) { return t_self ? t_self->c : NULL; }

static void save_to_guest(Ctx *c, uint32_t ctx) {
    for (int i = 0; i < 32; i++) wr32(ctx + i * 4, c->r[i]);
    wr32(ctx + 0x80, c->cr);
    wr32(ctx + 0x84, c->lr);
    wr32(ctx + 0x88, c->ctr);
    wr32(ctx + 0x8C, (c->xer_so << 31) | (c->xer_ca << 29));
    wr32(ctx + 0x19C, c->msr);
}

static void load_from_guest(Ctx *c, uint32_t ctx) {
    for (int i = 0; i < 32; i++) c->r[i] = rd32(ctx + i * 4);
    c->cr = rd32(ctx + 0x80);
    c->lr = rd32(ctx + 0x84);
    c->ctr = rd32(ctx + 0x88);
    uint32_t xer = rd32(ctx + 0x8C);
    c->xer_so = xer >> 31;
    c->xer_ca = (xer >> 29) & 1;
    for (int i = 0; i < 32; i++) {
        c->f[i].ps0 = u2d(rd64(ctx + 0x90 + i * 8));
        c->f[i].ps1 = u2d(rd64(ctx + 0x1C8 + i * 8));
    }
    c->fpscr = rd32(ctx + 0x194);
    c->msr = rd32(ctx + 0x19C);
    for (int i = 0; i < 8; i++) c->gqr[i] = rd32(ctx + 0x1A4 + i * 4);
}

static int owns(HThread *t, uint32_t ctx) {
    if (t->saved_ctx == ctx) return 1;
    for (int i = 0; i < t->irq_depth; i++)
        if (t->irq_ctx[i] == ctx) return 1;
    return 0;
}

/* Give the CPU to `next` and block until someone gives it back to `self`. */
static void hand_off(HThread *self, HThread *next) {
    lock(&g_lock);
    g_running = next;
    broadcast(&g_cv);
    while (g_running != self) wait(&g_cv, &g_lock);
    unlock(&g_lock);
    t_self = self;
}

#ifdef _WIN32
static DWORD WINAPI thread_main(LPVOID arg)
#else
static void *thread_main(void *arg)
#endif
{
    HThread *t = arg;
    lock(&g_lock);
    while (g_running != t) wait(&g_cv, &g_lock);
    unlock(&g_lock);
    t_self = t;
    rt_fp_apply_mode(); /* the FPU's non-IEEE (flush-to-zero) mode is per host thread */
    printf("[recomp] thread %d starts at %08X %s (sp=%08X)\n", t->id, t->start_pc, rt_func_name(t->start_pc), t->c->r[1]);
    rt_call(t->c, t->start_pc);
    /* The thread function returned: continue at the LR OSCreateThread set up (OSExitThread). */
    t->exiting = 1;
    rt_call(t->c, t->exit_pc);
    rt_fatal("guest thread %d returned from its exit function", t->id);
    return 0;
}

static HThread *new_thread(uint32_t ctx) {
    if (g_thread_count == MAX_THREADS) rt_fatal("too many guest threads");
    HThread *t = calloc(1, sizeof *t);
    t->c = calloc(1, sizeof(Ctx));
    load_from_guest(t->c, ctx);
    t->saved_ctx = ctx;
    t->start_pc = rd32(ctx + 0x198); /* srr0 */
    t->exit_pc = t->c->lr;
    t->id = g_next_thread_id++;
    g_threads[g_thread_count++] = t;
#ifdef _WIN32
    HANDLE h = CreateThread(NULL, 8 << 20, thread_main, t, 0, NULL);
    if (!h) rt_fatal("CreateThread failed");
    t->os = h; /* kept for SFA_PROFILE_NATIVE */
#else
    pthread_t pt;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8 << 20);
    if (pthread_create(&pt, &attr, thread_main, t)) rt_fatal("pthread_create failed");
    pthread_detach(pt);
#endif
    return t;
}

/* ---- sampling profiler (SFA_PROFILE=1) ------------------------------------------------------------
 * Every millisecond, note the guest function entered most recently (and whether the CPU idles);
 * every 10 s print the hottest. Host work (GX decoding, HLE) is charged to the guest caller. */
#define PROF_SLOTS 8192
static uint32_t g_prof_addr[PROF_SLOTS], g_prof_hits[PROF_SLOTS];
static unsigned long g_prof_total, g_prof_idle;

/* the last 1024 samples (time, function, guest thread or 0 when idle), for rt_prof_stall */
#define STALL_RING 1024
static struct { uint32_t ms, addr, prev, thread; } g_stall_ring[STALL_RING]; /* prev: the guest's lr (return address) */
static volatile uint32_t g_stall_pos;

static void prof_sample(void) {
    g_prof_total++;
    uint32_t cur = rd32(OS_CURRENT_THREAD);
    uint32_t a = g_trace_ring[(g_trace_pos - 1) & (RT_TRACE_RING - 1)];
    uint32_t sp = g_stall_pos & (STALL_RING - 1);
    g_stall_ring[sp].ms = (uint32_t)(rt_timebase() / 40500u);
    g_stall_ring[sp].addr = a;
    HThread *run = g_running; /* the guest's link register: where the current function returns to */
    g_stall_ring[sp].prev = run && run->c ? run->c->lr : 0;
    g_stall_ring[sp].thread = cur;
    g_stall_pos++;
    if (cur == 0) { g_prof_idle++; return; }
    uint32_t h = (a * 2654435761u) >> 19;
    for (int p = 0; p < 64; p++) {
        uint32_t k = (h + (uint32_t)p) & (PROF_SLOTS - 1);
        if (g_prof_addr[k] == a || !g_prof_addr[k]) { g_prof_addr[k] = a; g_prof_hits[k]++; return; }
    }
}

/* SFA_PROFILE: called when a presented frame came `gap_ms` late; prints what the guest ran in that time */
void rt_prof_stall(uint32_t gap_ms) {
    static int on = -1;
    if (on < 0) on = getenv("SFA_PROFILE") != NULL;
    if (!on) return;
    uint32_t now = (uint32_t)(rt_timebase() / 40500u), end = g_stall_pos;
    uint32_t addr[32], prv[32], hits[32], thr[32], n = 0, total = 0, idle = 0;
    for (uint32_t i = 1; i <= STALL_RING; i++) {
        uint32_t k = (end - i) & (STALL_RING - 1);
        if (now - g_stall_ring[k].ms > gap_ms || !g_stall_ring[k].ms) break;
        total++;
        if (!g_stall_ring[k].thread) { idle++; continue; }
        uint32_t j = 0;
        while (j < n && (addr[j] != g_stall_ring[k].addr || prv[j] != g_stall_ring[k].prev || thr[j] != g_stall_ring[k].thread)) j++;
        if (j == n && n < 32) { addr[n] = g_stall_ring[k].addr; prv[n] = g_stall_ring[k].prev; thr[n] = g_stall_ring[k].thread; hits[n++] = 0; }
        if (j < n) hits[j]++;
    }
    printf("[stall] %u ms frame gap: %u samples, %u idle;", gap_ms, total, idle);
    for (int shown = 0; shown < 6; shown++) {
        uint32_t best = 0, bi = n;
        for (uint32_t j = 0; j < n; j++) if (hits[j] > best) best = hits[j], bi = j;
        if (bi == n) break;
        printf(" %s (lr in %s)@%08X x%u;", rt_func_name(addr[bi]), prv[bi] ? rt_func_containing(prv[bi]) : "-", thr[bi], hits[bi]);
        hits[bi] = 0;
    }
    printf("\n");
    fflush(stdout);
}

static void prof_report(void) {
    uint32_t idx[PROF_SLOTS];
    unsigned n = 0;
    for (unsigned k = 0; k < PROF_SLOTS; k++) if (g_prof_hits[k]) idx[n++] = k;
    for (unsigned i = 0; i < n && i < 25; i++) /* partial selection sort: top 25 */
        for (unsigned j = i + 1; j < n; j++)
            if (g_prof_hits[idx[j]] > g_prof_hits[idx[i]]) { uint32_t t = idx[i]; idx[i] = idx[j]; idx[j] = t; }
    printf("[prof] %lu samples, %.1f%% idle; hottest guest functions (last entered):\n", g_prof_total,
           g_prof_total ? 100.0 * g_prof_idle / g_prof_total : 0.0);
    for (unsigned i = 0; i < n && i < 25; i++)
        printf("[prof] %5.1f%%  %08X %s\n", 100.0 * g_prof_hits[idx[i]] / g_prof_total, g_prof_addr[idx[i]],
               rt_func_name(g_prof_addr[idx[i]]));
    fflush(stdout);
    memset(g_prof_hits, 0, sizeof g_prof_hits);
    memset(g_prof_addr, 0, sizeof g_prof_addr);
    g_prof_total = g_prof_idle = 0;
}


#ifdef _WIN32
/* ---- native sampling profiler (SFA_PROFILE_NATIVE=1, Windows) ------------------------------------
 * Every millisecond, briefly suspend the host thread running guest code and note its instruction
 * pointer; every 10 s print the hottest source lines (via the build's debug info and DbgHelp). Each
 * line of generated code is one guest instruction, so this shows which kinds of operations cost the
 * most. Inlined helpers (rd32, set_single, ...) show as their ppc.h lines. */
#include <dbghelp.h>
#define NAT_SLOTS 65536
static uint64_t g_nat_ip[NAT_SLOTS];
static uint32_t g_nat_hits[NAT_SLOTS];
static unsigned long g_nat_total;

static void native_sample(void) {
    HThread *t = g_running;
    if (!t || !t->os || rd32(OS_CURRENT_THREAD) == 0) return;
    if (SuspendThread(t->os) == (DWORD)-1) return;
    CONTEXT ctx;
    ctx.ContextFlags = CONTEXT_CONTROL;
    uint64_t ip = GetThreadContext(t->os, &ctx) ? ctx.Rip : 0;
    ResumeThread(t->os);
    if (!ip) return;
    g_nat_total++;
    uint32_t h = (uint32_t)((ip * 0x9E3779B97F4A7C15ull) >> 48);
    for (int p = 0; p < 64; p++) {
        uint32_t k = (h + (uint32_t)p) & (NAT_SLOTS - 1);
        if (g_nat_ip[k] == ip || !g_nat_ip[k]) { g_nat_ip[k] = ip; g_nat_hits[k]++; return; }
    }
}

typedef struct { char key[300]; uint32_t hits; } NatLine;
static int nat_cmp(const void *a, const void *b) { return (int)((const NatLine *)b)->hits - (int)((const NatLine *)a)->hits; }

/* the text of a source line; files are read once and kept, split into lines */
typedef struct { char path[300]; char *data; char **line; unsigned nlines; } SrcFile;
static SrcFile g_src[256];
static unsigned g_nsrc;

static void line_text(const char *file, DWORD line, char *out, size_t n) {
    out[0] = 0;
    SrcFile *sf = NULL;
    for (unsigned i = 0; i < g_nsrc && !sf; i++)
        if (!strcmp(g_src[i].path, file)) sf = &g_src[i];
    if (!sf) {
        if (g_nsrc == 256) return;
        sf = &g_src[g_nsrc++];
        snprintf(sf->path, sizeof sf->path, "%s", file);
        FILE *f = fopen(file, "rb");
        if (!f) return;
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        sf->data = malloc((size_t)size + 1);
        if (!sf->data || fread(sf->data, 1, (size_t)size, f) != (size_t)size) { fclose(f); free(sf->data); sf->data = NULL; return; }
        fclose(f);
        sf->data[size] = 0;
        unsigned cap = 1024;
        sf->line = malloc(sizeof *sf->line * cap);
        sf->line[sf->nlines++] = sf->data;
        for (char *p = sf->data; *p; p++)
            if (*p == '\n') {
                *p = 0;
                if (sf->nlines == cap) { cap *= 2; sf->line = realloc(sf->line, sizeof *sf->line * cap); }
                sf->line[sf->nlines++] = p + 1;
            }
    }
    if (!sf->data || line < 1 || line > sf->nlines) return;
    const char *s = sf->line[line - 1];
    while (*s == ' ') s++;
    snprintf(out, n, "%s", s);
    out[strcspn(out, "\r")] = 0;
}

static void native_report(void) {
    static int sym_ready;
    HANDLE proc = GetCurrentProcess();
    if (!sym_ready) {
        SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_DEFERRED_LOADS);
        sym_ready = SymInitialize(proc, NULL, TRUE) ? 1 : -1;
    }
    if (sym_ready < 0 || !g_nat_total) return;
    /* by source line, and by kind: which file (generated code or a runtime file) */
    static NatLine lines[8192];
    unsigned nl = 0;
    char kinds[16][64];
    uint32_t khits[16] = {0};
    unsigned nk = 0;
    for (unsigned k = 0; k < NAT_SLOTS; k++) {
        if (!g_nat_hits[k]) continue;
        IMAGEHLP_LINE64 li = {sizeof li};
        DWORD disp = 0;
        char key[300], kind[64] = "?";
        if (SymGetLineFromAddr64(proc, g_nat_ip[k], &disp, &li)) {
            const char *base = strrchr(li.FileName, '\\');
            base = base ? base + 1 : li.FileName;
            snprintf(key, sizeof key, "%s:%lu", li.FileName, (unsigned long)li.LineNumber);
            snprintf(kind, sizeof kind, "%s", strncmp(base, "recomp_", 7) ? base : "generated code");
        } else {
            char sb[sizeof(SYMBOL_INFO) + 256];
            SYMBOL_INFO *si = (SYMBOL_INFO *)sb;
            si->SizeOfStruct = sizeof(SYMBOL_INFO);
            si->MaxNameLen = 255;
            DWORD64 d64;
            if (SymFromAddr(proc, g_nat_ip[k], &d64, si)) snprintf(key, sizeof key, "[%s]", si->Name);
            else snprintf(key, sizeof key, "[%llx]", (unsigned long long)g_nat_ip[k]);
            snprintf(kind, sizeof kind, "outside the program (%s)", key);
            if (strlen(kind) > 60) kind[60] = 0;
        }
        unsigned j = 0;
        while (j < nk && strcmp(kinds[j], kind)) j++;
        if (j == nk && nk < 16) { snprintf(kinds[nk], sizeof kinds[nk], "%s", kind); nk++; }
        if (j < nk) khits[j] += g_nat_hits[k];
        unsigned i = 0;
        while (i < nl && strcmp(lines[i].key, key)) i++;
        if (i == nl && nl < 8192) { snprintf(lines[nl].key, sizeof lines[nl].key, "%s", key); lines[nl].hits = 0; nl++; }
        if (i < nl) lines[i].hits += g_nat_hits[k];
    }
    printf("[native] %lu samples of guest code; by file:", g_nat_total);
    for (unsigned j = 0; j < nk; j++) printf(" %s %.1f%%;", kinds[j], 100.0 * khits[j] / g_nat_total);
    printf("\n");
    qsort(lines, nl, sizeof *lines, nat_cmp);
    /* generated code by kind of guest operation, from each sampled line's text */
    static const char *const cls_name[] = {"loads", "stores", "paired-single load/store", "compares and CR",
                                           "branches", "calls", "float ops", "integer ops", "loop safepoints",
                                           "compiler-made code (line 0)", "other"};
    enum { C_LD, C_ST, C_PSQ, C_CMP, C_BR, C_CALL, C_FP, C_INT, C_SP, C_ZERO, C_OTHER, C_N };
    uint32_t cls[C_N] = {0}, gen_total = 0;
    for (unsigned i = 0; i < nl; i++) {
        const char *bs = strrchr(lines[i].key, '\\');
        if (!bs || strncmp(bs + 1, "recomp_", 7) && strncmp(bs + 1, "rel_", 4)) continue;
        gen_total += lines[i].hits;
        char file[300], text[400] = "";
        snprintf(file, sizeof file, "%s", lines[i].key);
        char *colon = strrchr(file, ':');
        long ln = colon ? atol(colon + 1) : 0;
        int c;
        if (ln == 0) c = C_ZERO;
        else {
            *colon = 0;
            line_text(file, (DWORD)ln, text, sizeof text);
            const char *code = strstr(text, "*/");
            code = code ? code + 2 : text;
            if (strstr(code, "psq_")) c = C_PSQ;
            else if (strstr(code, "RT_SAFEPOINT")) c = C_SP;
            else if (strstr(code, "cmp_") || strstr(code, "cr_")) c = (strstr(code, "goto") ? C_BR : C_CMP);
            else if (strstr(code, "goto") || strstr(code, "return")) c = C_BR;
            else if (strstr(code, " f_") || strstr(code, "rt_call") || strstr(code, "RT_ENTER")) c = C_CALL;
            else if (strstr(code, "wr8(") || strstr(code, "wr16(") || strstr(code, "wr32(") || strstr(code, "wr64(")) c = C_ST;
            else if (strstr(code, "rd8(") || strstr(code, "rd16(") || strstr(code, "rd32(") || strstr(code, "rd64(")) c = C_LD;
            else if (strstr(code, "c->f[") || strstr(code, "set_single")) c = C_FP;
            else if (strstr(code, "c->r[")) c = C_INT;
            else c = C_OTHER;
        }
        cls[c] += lines[i].hits;
    }
    if (gen_total) {
        printf("[native] generated code by kind:");
        for (int c = 0; c < C_N; c++) printf(" %s %.1f%%;", cls_name[c], 100.0 * cls[c] / gen_total);
        printf("\n");
    }
    for (unsigned i = 0; i < nl && i < 40; i++) {
        char text[200] = "";
        char file[300];
        snprintf(file, sizeof file, "%s", lines[i].key);
        char *colon = strrchr(file, ':');
        if (colon && file[0] != '[') {
            *colon = 0;
            line_text(file, (DWORD)atol(colon + 1), text, sizeof text);
        }
        const char *base = strrchr(lines[i].key, '\\');
        printf("[native] %5.2f%%  %-28s %s\n", 100.0 * lines[i].hits / g_nat_total, base ? base + 1 : lines[i].key, text);
    }
    fflush(stdout);
    memset(g_nat_hits, 0, sizeof g_nat_hits);
    memset(g_nat_ip, 0, sizeof g_nat_ip);
    g_nat_total = 0;
}
#endif

#ifdef _WIN32
static DWORD WINAPI prof_thread(LPVOID arg)
#else
static void *prof_thread(void *arg)
#endif
{
    (void)arg;
    /* sample about every millisecond, report every 10 s of wall time (sleeps overshoot, so a fixed
     * number of samples would stretch the interval) */
    uint64_t next = rt_timebase() + 10ull * 40500000ull;
#ifdef _WIN32
    int native = getenv("SFA_PROFILE_NATIVE") != NULL;
#endif
    for (;;) {
        rt_sleep_us(1000);
        prof_sample();
#ifdef _WIN32
        if (native) native_sample();
#endif
        if (rt_timebase() >= next) {
            next += 10ull * 40500000ull;
            prof_report();
            gx_profile_report();
#ifdef _WIN32
            if (native) native_report();
#endif
        }
    }
    return 0;
}

void rt_threads_init(Ctx *main_ctx) {
    HThread *t = calloc(1, sizeof *t);
    t->c = main_ctx;
    t->id = 0;
#ifdef _WIN32
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &t->os, 0, FALSE, DUPLICATE_SAME_ACCESS);
#endif
    g_threads[g_thread_count++] = t;
    g_running = t;
    t_self = t;
    if (getenv("SFA_PROFILE")) {
#ifdef _WIN32
        timeBeginPeriod(1);
        CloseHandle(CreateThread(NULL, 0, prof_thread, NULL, 0, NULL));
#else
        pthread_t pt;
        pthread_create(&pt, NULL, prof_thread, NULL);
        pthread_detach(pt);
#endif
    }
}

/* u32 OSSaveContext(OSContext *context): returns 0 now; "returns 1" when the context is loaded. */
HLE(OSSaveContext) {
    t_self->saved_ctx = c->r[3];
    save_to_guest(c, c->r[3]);
    c->r[3] = 0;
}

/* Loading a context saved on exception entry = return from that exception: abandon the
 * handler's remaining host frames and land back in exception() (like rfi). */
static void return_from_exception_if_irq(HThread *self, uint32_t ctx) {
    for (int k = self->irq_depth - 1; k >= 0; k--) {
        if (self->irq_ctx[k] == ctx) {
            self->irq_depth = k + 1;
            longjmp(self->irq_jmp[k], 1);
        }
    }
}

/* void OSLoadContext(OSContext *context): never returns on hardware. */
HLE(OSLoadContext) {
    HThread *self = t_self;
    uint32_t ctx = c->r[3];
    wr16(ctx + CTX_STATE, rd16(ctx + CTX_STATE) & ~CTX_STATE_EXC);
    return_from_exception_if_irq(self, ctx);
    if (self->saved_ctx == ctx) return; /* SelectThread picked us again: "OSSaveContext returned 1" */
    if (self->exiting) self->saved_ctx = 0; /* a dead thread's context may be reused */
    HThread *target = NULL;
    for (int i = 0; i < g_thread_count; i++)
        if (g_threads[i] != self && owns(g_threads[i], ctx)) { target = g_threads[i]; break; }
    if (!target) target = new_thread(ctx);
    target->resume_ctx = ctx;
    if (self->exiting && self->id != 0 && self->irq_depth == 0) {
        /* OSExitThread switching away: this thread's context is never resumed, so release its slot
         * and end its host thread instead of parking it forever (the game starts threads, such as
         * its streaming workers, over and over). */
        lock(&g_lock);
        for (int i = 0; i < g_thread_count; i++)
            if (g_threads[i] == self) { g_threads[i] = g_threads[--g_thread_count]; break; }
        g_running = target;
        broadcast(&g_cv);
        unlock(&g_lock);
        t_self = NULL;
        free(self->c);
        free(self);
#ifdef _WIN32
        ExitThread(0);
#else
        pthread_exit(NULL);
#endif
    }
    hand_off(self, target);
    /* Someone loaded one of our contexts. If it was an interrupted one, resume there. */
    return_from_exception_if_irq(self, self->resume_ctx);
}

/* ---- interrupts ------------------------------------------------------------------------------ */

static uint32_t g_pending; /* bit n = interrupt n pending */
static double g_next_vi;
static const double VI_PERIOD = 1.0 / 59.94;

static double now_s(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq;
    LARGE_INTEGER t;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
#endif
}

void rt_raise_interrupt(int n) { g_pending |= 1u << n; set_budget(0); }

/* ---- decrementer: OSAlarm's time source ---------------------------------------------------------
 * DEC counts down at the timebase rate; the exception fires when it passes zero. */
static int g_dec_armed;
static uint64_t g_dec_deadline;

void rt_set_dec(Ctx *c, uint32_t value) {
    (void)c;
    g_dec_deadline = rt_timebase() + (uint64_t)(int64_t)(int32_t)value;
    g_dec_armed = 1;
    if ((int32_t)value <= 0) set_budget(0);
}

uint32_t rt_get_dec(Ctx *c) {
    (void)c;
    return (uint32_t)(int32_t)(int64_t)(g_dec_deadline - rt_timebase());
}

/* Exception entry, call `fn(code, context)`, exception return. Interrupts go through the
 * __OSDispatchInterrupt sequence (scheduler disabled around the handler, then reschedule). */
static void exception(Ctx *c, uint32_t fn, int code, int is_interrupt) {
    uint32_t ctx = rd32(OS_CURRENT_CONTEXT);
    if (!fn || !ctx) return;
    HThread *self = t_self;
    if (self->irq_depth == 8) rt_fatal("interrupts nested too deeply");

    /* exception entry: save state into the current context and mask external interrupts */
    static THREAD_LOCAL Ctx saved_regs[8];
    int depth = self->irq_depth;
    saved_regs[depth] = *c;
    save_to_guest(c, ctx);
    wr16(ctx + CTX_STATE, rd16(ctx + CTX_STATE) | CTX_STATE_EXC);
    self->irq_ctx[depth] = ctx;
    self->irq_depth = depth + 1;
    c->msr &= ~MSR_EE;

    if (!setjmp(self->irq_jmp[depth])) {
        if (is_interrupt) F_OSDisableScheduler(c);
        c->r[3] = (uint32_t)code;
        c->r[4] = ctx;
        rt_call(c, fn);
        if (is_interrupt) {
            F_OSEnableScheduler(c);
            F___OSReschedule(c);
        }
    }
    /* exception return: reached normally or by OSLoadContext(ctx) longjmp'ing here */
    self = t_self;
    self->irq_depth = depth;
    wr16(ctx + CTX_STATE, rd16(ctx + CTX_STATE) & ~CTX_STATE_EXC);
    *c = saved_regs[depth];
}

#define DET_VI_TICKS (40500000ull * 1001ull / 60000ull) /* one retrace at 59.94 Hz */
static uint64_t g_det_next_vi;
extern int g_det_fast; /* netplay.c: the seamless start runs as fast as it can */
static double ref_host; /* det_pace: g_vtime ref_v was real time ref_host */
static uint64_t ref_v;
/* netplay.c: the game just waited `s` seconds for the other players' input. Those are gone for good: don't run
 * the next frames faster to make them up, or this machine is soon ahead again and waits again (stutter). */
void det_pace_shift(double s) { if (ref_host != 0) ref_host += s; }
double g_det_slept; /* (netplay.c's log) seconds slept here: time this machine had to spare */
static void det_pace(void) { /* keep g_vtime from running ahead of the real clock */
    if (g_det_fast) { ref_host = 0; return; } /* (and the clock starts afresh after it) */
    double h = now_s();
    if (ref_host == 0) { ref_host = h; ref_v = g_vtime; return; }
    double target = ref_host + (double)(g_vtime - ref_v) / 40500000.0;
    if (target - h > 0.002) { rt_sleep_us((unsigned)((target - h) * 1e6)); g_det_slept += now_s() - h; }
    else if (h - target > 0.25) { ref_host = h; ref_v = g_vtime; } /* far behind (a slow stretch): don't rush */
}

void rt_safepoint(Ctx *c) {
    set_budget(4096);
    if (video_quit_requested()) { printf("[recomp] window closed\n"); exit(0); }
    double t = now_s();
    if (g_det) {
        if (!g_det_next_vi) g_det_next_vi = g_vtime + DET_VI_TICKS;
        if (g_vtime >= g_det_next_vi) {
            g_det_next_vi += DET_VI_TICKS;
            rt_vi_retrace();
            g_pending |= 1u << 24;
        }
        det_pace();
    } else if (t >= g_next_vi) {
        if (g_next_vi == 0) g_next_vi = t;
        g_next_vi += VI_PERIOD;
        if (g_next_vi < t) g_next_vi = t + VI_PERIOD; /* fell behind: don't burst */
        rt_vi_retrace();
        g_pending |= 1u << 24;
    }
    rt_ai_tick();
    if (!(c->msr & MSR_EE) || t_self->irq_depth != 0) return;
    if (g_dec_armed && rt_timebase() >= g_dec_deadline) {
        g_dec_armed = 0;
        exception(c, G_DecrementerExceptionCallback, 8 /* __OS_EXCEPTION_DECREMENTER */, 0);
    }
    if (g_pending) {
        uint32_t p = g_pending;
        g_pending = 0;
        for (int n = 0; n < 32; n++)
            if (p & (1u << n)) exception(c, rd32(OS_HANDLER_TABLE + n * 4), n, 1);
    } else if (rd32(OS_CURRENT_THREAD) == 0 && g_det) {
        /* idle: virtual time jumps to the next timed event (pacing sleeps until it's due) */
        uint64_t next = g_det_next_vi;
        if (g_dec_armed && g_dec_deadline < next) next = g_dec_deadline;
        uint64_t ai = rt_ai_next_deadline();
        if (ai && ai < next) next = ai;
        if (next > g_vtime) g_vtime = next;
        set_budget(0);
    } else if (rd32(OS_CURRENT_THREAD) == 0) {
        /* The scheduler is idling (no runnable thread): sleep until the next retrace. */
        double wait_s = g_next_vi - now_s();
        if (g_dec_armed) {
            double dec_s = (double)(int64_t)(g_dec_deadline - rt_timebase()) / 40500000.0;
            if (dec_s < wait_s) wait_s = dec_s;
        }
        uint64_t ai = rt_ai_next_deadline(); /* the audio DMA needs servicing every 5 ms */
        if (ai) {
            double ai_s = (double)(int64_t)(ai - rt_timebase()) / 40500000.0;
            if (ai_s < wait_s) wait_s = ai_s;
        }
        if (wait_s > 0.0005) rt_sleep_us((unsigned)(wait_s * 1e6));
        set_budget(0);
    }
}

/* Entry hook on OSExitThread: the current guest thread is ending (OSLoadContext then releases it). */
void rt_hook_801365AC(Ctx *c) {
    (void)c;
    if (t_self) t_self->exiting = 1;
}
