/* magiceyes Unicorn engine — native host threads.
 *
 * Each guest thread runs on its own host thread with its own uc_engine over the shared
 * (host-backed, uc_mem_map_ptr) guest RAM. A big-engine lock serialises the syscall +
 * device layer; CPU execution (uc_emu_start) runs in parallel. Pre-ARMv6 GP2X has no
 * ldrex/strex, so the one atomic primitive is the kuser cmpxchg, done host-atomically
 * (see the 0xfff0 case in syscalls.c). This replaces the old cooperative scheduler. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* sched_setaffinity / sched_getcpu (me_one_cpu) */
#endif
#include "engine.h"
#include "arch.h"

pthread_mutex_t g_biglock = PTHREAD_MUTEX_INITIALIZER;   /* syscall + device layer lock */
__thread int g_holds_biglock = 0;    /* this thread holds g_biglock (for the crash guard) */
__thread uc_engine *g_uc;            /* the calling host thread's uc */
__thread struct thread *g_self;      /* the calling host thread's guest-thread record */

struct thread g_th[MAXTH];
int g_nth = 0, g_next_tid = 100;
static int g_threads_initialized = 0;
int g_threaddump = 0;

/* defined below; forward-declared so thread_entry's crash path can wake a sigsuspended thread */
static pthread_mutex_t g_sigm;
static pthread_cond_t  g_sigc;

/* process-wide signal disposition (shared across threads) */
struct sigact g_sigact[65];
int g_send_code;

/* ---- temporary: watch writes to up to 4 guest addresses (ME_WATCH=0xA,0xB,..) ---- */
static uint32_t g_watch[4]; static int g_nwatch = 0;
static void watch_cb(uc_engine *uc, uc_mem_type type, uint64_t addr, int size,
                     int64_t value, void *user) {
    (void)uc; (void)type; (void)size; (void)user;
    fprintf(stderr, "WATCH %08x <- %08llx tid=%d pc=%08x\n", (uint32_t)addr,
            (unsigned long long)value, g_self ? g_self->tid : -1, gread(UC_ARM_REG_PC));
}

/* ---- temporary: log when any thread first executes ME_PCHOOK=0xADDR ---- */
static uint32_t g_pchook = 0;
static void pchook_cb(uc_engine *uc, uint64_t addr, uint32_t size, void *user) {
    (void)uc; (void)size; (void)user;
    static unsigned long n = 0;
    /* ME_PCHOOK_EQ: only fire when r0==r4 (the Lock() assert-fail condition); logs the
       caller + which thread owns the lock. Lets us catch just the failing re-entry. */
    if (getenv("ME_PCHOOK_EQ") && gread(UC_ARM_REG_R0) != gread(UC_ARM_REG_R4)) return;
    if (++n <= 12) {
        static const int rr[13] = {UC_ARM_REG_R0,UC_ARM_REG_R1,UC_ARM_REG_R2,UC_ARM_REG_R3,
            UC_ARM_REG_R4,UC_ARM_REG_R5,UC_ARM_REG_R6,UC_ARM_REG_R7,UC_ARM_REG_R8,
            UC_ARM_REG_R9,UC_ARM_REG_R10,UC_ARM_REG_R11,UC_ARM_REG_R12};
        char buf[256]; int o = snprintf(buf, sizeof buf, "PCHOOK %08x #%lu tid=%d lr=%08x sp=%08x",
            (uint32_t)addr, n, g_self ? g_self->tid : -1, gread(UC_ARM_REG_LR), gread(UC_ARM_REG_SP));
        for (int i = 0; i < 13; i++) o += snprintf(buf+o, sizeof buf-o, " r%d=%08x", i, gread(rr[i]));
        fprintf(stderr, "%s\n", buf);   /* single fprintf so threads don't interleave */
        /* ME_PCHOOK_STACK: also the words on the stack that point into code (the callers) */
        if (getenv("ME_PCHOOK_STACK")) {
            uint32_t sp = gread(UC_ARM_REG_SP); int want = atoi(getenv("ME_PCHOOK_STACK"));
            if (want < 24) want = 24;
            if (want > 200) want = 200;
            char big[2048]; char *buf = big; size_t bsz = sizeof big;   /* the value: how many words */
            o = snprintf(buf, bsz, "PCHOOK stack:");
            for (int k = 0, shown = 0; k < 4096 && shown < want; k++) {
                uint32_t w = 0;
                if (uc_mem_read(uc, sp + k * 4, &w, 4) != UC_ERR_OK) break;
                if ((w >= 0x8000 && w < 0x1000000) || (w >= 0x40000000 && w < 0x50000000)) {
                    o += snprintf(buf + o, bsz - o, " %08x", w); shown++; }
            }
            fprintf(stderr, "%s\n", buf);
        }
    }
}

/* ---- ME_LOOPPC: histogram of executed block PCs once frame_seq freezes, to pin a hang's loop body. */
#define NLOOPPC 512
static struct { uint32_t pc; unsigned long n; } g_looppc[NLOOPPC];
static int g_looppc_on = 0;
static uint32_t g_looppc_from = 0;
/* ME_WAITDUMP: at unload, every live guest thread's syscall in flight (a hang's waits: which
   futex, which fd) and the code addresses on its stack, to name the waiting functions */
static void bprof_dump(void);
static void wait_dump(void) {
    if (!getenv("ME_WAITDUMP")) return;
    fprintf(stderr, "== threads at unload ==\n");
    bprof_dump();
    if (getenv("ME_UNLOADDUMP")) fshare_dump(getenv("ME_UNLOADDUMP"));   /* diag: the shared file maps still held, to files */
    for (int i = 0; i < g_nth; i++) {
        struct thread *t = &g_th[i];
        if (!t->uc || t->state == TH_DEAD) continue;
        uint32_t sp = 0, lr = 0, pc = 0;
        uc_reg_read(t->uc, g_reg_sp, &sp);
        uc_reg_read(t->uc, g_reg_lr, &lr);
        uc_reg_read(t->uc, g_reg_pc, &pc);
        fprintf(stderr, "  t%d %s nr=%u(%08x,%08x,%08x,%08x) pc=%08x lr=%08x sp=%08x\n   stack:",
                t->tid, t->sc_active ? "in syscall" : "running", t->sc_nr, t->sc_arg[0], t->sc_arg[1],
                t->sc_arg[2], t->sc_arg[3], pc, lr, sp);
        for (int k = 0, shown = 0; k < 512 && shown < 32; k++) {
            uint32_t w = 0;
            if (uc_mem_read(t->uc, sp + k * 4, &w, 4) != UC_ERR_OK) break;
            if ((w >= 0x8000 && w < 0x200000) || (w >= 0x40000000 && w < 0x42000000) ||
                (w >= 0x71000000 && w < 0x71100000)) { fprintf(stderr, " %08x", w); shown++; }
        }
        fprintf(stderr, "\n");
        if (t->sc_nr == 240) {   /* a futex: the word and, for a mutex, its count and owner tid */
            uint32_t m[3] = {0, 0, 0};
            uc_mem_read(t->uc, t->sc_arg[0], m, 12);
            fprintf(stderr, "   futex %08x: lock=%u count=%u owner=%u\n", t->sc_arg[0], m[0], m[1], m[2]);
        }
    }
}
void looppc_dump(void) {
    wait_dump();
    if (!g_looppc_on) return;
    /* simple selection of the top 16 by count */
    fprintf(stderr, "== LOOPPC histogram (top block PCs while frozen) ==\n");
    for (int top = 0; top < 40; top++) {
        int best = -1; unsigned long bn = 0;
        for (int i = 0; i < NLOOPPC; i++) if (g_looppc[i].n > bn) { bn = g_looppc[i].n; best = i; }
        if (best < 0) break;
        fprintf(stderr, "  %08x  %lu\n", g_looppc[best].pc, g_looppc[best].n);
        g_looppc[best].n = 0;   /* consume so the next pass finds the next-highest */
    }
}
/* ME_LOOPPC_CLEAR=N (libretro): forget the counts at retro_run N, so the histogram holds only
   what ran after the boot (a title whose own frame counter never moves) */
void looppc_clear(void) { for (int i = 0; i < NLOOPPC; i++) g_looppc[i].n = 0; }
static void looppc_cb(uc_engine *uc, uint64_t addr, uint32_t size, void *user) {
    (void)uc; (void)size; (void)user;
    extern gp2x_shm_t *g_shm;
    if (!g_shm || g_shm->frame_seq < g_looppc_from) return;
    uint32_t pc = (uint32_t)addr;
    int h = (pc >> 2) & (NLOOPPC - 1);
    for (int i = 0; i < NLOOPPC; i++) {
        int j = (h + i) & (NLOOPPC - 1);
        if (g_looppc[j].n == 0 || g_looppc[j].pc == pc) { g_looppc[j].pc = pc; g_looppc[j].n++; return; }
    }
}

/* ME_MUTEXWATCH=0xADDR: trace pthread_mutex_init/lock/unlock of one mutex + caller, to find a
   missing-unlock / double-lock. Addresses are the EABI libpthread's (base 0x40020000). */
static uint32_t g_mutexwatch = 0;
static void mutex_cb(uc_engine *uc, uint64_t addr, uint32_t size, void *user) {
    (void)size; (void)user;
    if (gread(UC_ARM_REG_R0) != g_mutexwatch) return;
    uint32_t pc = (uint32_t)addr, sp = gread(UC_ARM_REG_SP);
    const char *op = pc == 0x40028624u ? "LOCK" : pc == 0x4002a1f4u ? "UNLOCK"
                   : pc == 0x40028930u ? "TRYLOCK" : pc == 0x40027e24u ? "INIT" : "?";
    char bt[160]; int o = 0;
    for (int k = 0; k < 120 && o < 130; k++) {   /* bl-validated guest return addresses */
        uint32_t w = 0; uc_mem_read(uc, sp + k * 4, &w, 4);
        if (!(w & 3) && w >= 0x8000 && w < 0x19bc00) {
            uint32_t ins = 0;
            if (uc_mem_read(uc, w - 4, &ins, 4) == UC_ERR_OK && (ins >> 24) == 0xeb)
                o += snprintf(bt + o, sizeof bt - o, " %08x", w);
        }
    }
    fprintf(stderr, "MUTEX %-6s %08x tid=%d lr=%08x bt:%s\n",
            op, g_mutexwatch, g_self ? g_self->tid : -1, gread(UC_ARM_REG_LR), bt);
}

/* ---- per-uc hooks + factory ------------------------------------------------ */
/* ME_BLOCKPROF=1: guest instructions run, counted per 4 KiB page of code (a block's size / 4
   each time it runs), listed at unload: where a guest spends its time. Slows everything down. */
static uint32_t *g_bprof; static int g_bprof_tid; static uint64_t g_bprof_bytid[512];
static void bprof_cb(uc_engine *uc, uint64_t a, uint32_t size, void *ud) {
    (void)uc; (void)ud;
    int tid = g_self ? g_self->tid : 0;
    __atomic_add_fetch(&g_bprof_bytid[tid & 511], size / 4 + 1, __ATOMIC_RELAXED);
    if (g_bprof_tid > 1 && tid != g_bprof_tid) return;   /* ME_BLOCKPROF=<tid>: that thread's pages only */
    __atomic_add_fetch(&g_bprof[(uint32_t)a >> 12], size / 4 + 1, __ATOMIC_RELAXED);
}
static void bprof_dump(void) {
    if (!g_bprof) return;
    uint64_t tot = 0; for (uint32_t i = 0; i < (1u << 20); i++) tot += g_bprof[i];
    fprintf(stderr, "== block profile: %llu instructions ==\n", (unsigned long long)tot);
    for (int i = 0; i < 512; i++) if (g_bprof_bytid[i]) fprintf(stderr, "  t%d: %llu\n", i, (unsigned long long)g_bprof_bytid[i]);
    for (int k = 0; k < 40; k++) {
        uint32_t best = 0, bi = 0;
        for (uint32_t i = 0; i < (1u << 20); i++) if (g_bprof[i] > best) { best = g_bprof[i]; bi = i; }
        if (!best) break;
        fprintf(stderr, "  %08x %5.1f%%\n", bi << 12, tot ? 100.0 * best / tot : 0.0);
        g_bprof[bi] = 0;
    }
}
void uc_hook_std(uc_engine *u) {
    uc_hook h;
    uc_hook_add(u, &h, UC_HOOK_INTR, intr_cb, NULL, 1, 0);
    if (!g_mutexwatch) { const char *e = getenv("ME_MUTEXWATCH"); if (e) g_mutexwatch = strtoul(e, NULL, 0); }
    if (g_mutexwatch) for (uint32_t a = 0; a < 4; a++) {
        uint32_t pcs[] = {0x40027e24u, 0x40028624u, 0x40028930u, 0x4002a1f4u};
        uc_hook_add(u, &h, UC_HOOK_CODE, mutex_cb, NULL, pcs[a], pcs[a]);
    }
    if (g_arch == ME_ARCH_MIPS) mips_hooks(u);
    if (g_arch == ME_ARCH_ARM) {
        uc_hook_add(u, &h, UC_HOOK_INSN_INVALID, fpa_invalid_cb, NULL, 1, 0);  /* FPA float emulation */
        oabi_libm_register(u);                                                 /* OABI libm f0-return shim (bx lr + hook) */
    }
    if (!g_pchook) { const char *e = getenv("ME_PCHOOK"); if (e) g_pchook = strtoul(e, NULL, 0); }
    if (g_pchook) uc_hook_add(u, &h, UC_HOOK_CODE, pchook_cb, NULL, g_pchook, g_pchook);
    zaurus_qapp_hook(u);   /* syscalls.c: Qt/E apps are their own server on the Zaurus */
    if (!g_looppc_on) { const char *e = getenv("ME_LOOPPC"); if (e) { g_looppc_on = 1; g_looppc_from = strtoul(e, NULL, 0); } }
    if (g_looppc_on) uc_hook_add(u, &h, UC_HOOK_BLOCK, looppc_cb, NULL, 1, 0);
    if (!g_bprof && getenv("ME_BLOCKPROF")) { g_bprof = calloc(1u << 20, sizeof *g_bprof); g_bprof_tid = atoi(getenv("ME_BLOCKPROF")); }
    if (g_bprof) uc_hook_add(u, &h, UC_HOOK_BLOCK, bprof_cb, NULL, 1, 0);
    uc_hook_add(u, &h, UC_HOOK_MEM_READ_UNMAPPED | UC_HOOK_MEM_WRITE_UNMAPPED
                | UC_HOOK_MEM_FETCH_UNMAPPED, mem_invalid_cb, NULL, 1, 0);
    if (!g_nwatch) { const char *e = getenv("ME_WATCH");
        for (char *s = e ? strdup(e) : NULL, *p = s ? strtok(s, ",") : NULL;
             p && g_nwatch < 4; p = strtok(NULL, ",")) g_watch[g_nwatch++] = strtoul(p, NULL, 0); }
    for (int i = 0; i < g_nwatch; i++)
        uc_hook_add(u, &h, UC_HOOK_MEM_WRITE, watch_cb, NULL, g_watch[i], g_watch[i] + 3);
    /* Give a newly created CPU the current breakpoint/watchpoint set, so a thread cloned while
       breakpoints are armed inherits them. Safe by construction: nobody is running this uc yet. */
    dbg_hooks_install(u);
}

uc_engine *uc_new_thread(void) {
    uc_engine *u;
    if (me_uc_open(&u)) die("uc_open(thread)", UC_ERR_OK);
    uc_map_all(u);          /* share all guest RAM (same host backing) */
    uc_hook_std(u);
    return u;
}

/* host thread body: run the guest thread to completion. */
/* One host CPU for every guest thread (the LeapFrog Didj). Its libraries were written for the
   single-core ARM9 and race when their threads really run at once: on several host cores the
   Brio stdio lock ended up taken with nobody owning it, three threads waited on it and the
   boot stopped at the copyright screen; pinned to one core it reaches the setup menu. */
static int g_one_cpu = -1;              /* the CPU, or -1: free */
#if defined(__linux__)
#include <sched.h>
static cpu_set_t g_all_cpus; static int g_all_saved;
static void pin_self(int cpu) {
    if (!g_all_saved) { sched_getaffinity(0, sizeof g_all_cpus, &g_all_cpus); g_all_saved = 1; }
    if (cpu < 0) { sched_setaffinity(0, sizeof g_all_cpus, &g_all_cpus); return; }
    cpu_set_t one; CPU_ZERO(&one); CPU_SET(cpu, &one);
    sched_setaffinity(0, sizeof one, &one);
}
static int cur_cpu(void) { int c = sched_getcpu(); return c < 0 ? 0 : c; }
#elif defined(_WIN32)
#include <windows.h>
static void pin_self(int cpu) {
    DWORD_PTR proc = 0, sys = 0; GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys);
    SetThreadAffinityMask(GetCurrentThread(), cpu < 0 ? proc : ((DWORD_PTR)1 << cpu));
}
static int cur_cpu(void) { return (int)GetCurrentProcessorNumber(); }
#else
static void pin_self(int cpu) { (void)cpu; }
static int cur_cpu(void) { return 0; }
#endif
/* Called on the main guest thread's host thread at every load: on = pin it (and every thread it
   spawns) to the CPU it runs on now; off = undo a previous title's pin. */
void me_one_cpu(int on) {
    if (on && getenv("ME_NO_ONECPU")) on = 0;     /* test: the threads free on every core */
    if (on) { g_one_cpu = cur_cpu(); pin_self(g_one_cpu); }
    else if (g_one_cpu >= 0) { g_one_cpu = -1; pin_self(-1); }
}
void *thread_entry(void *arg) {
    struct thread *t = arg;
    if (g_one_cpu >= 0) pin_self(g_one_cpu);
    g_self = t;
    g_uc = t->uc;
    if (g_arch == ME_ARCH_ARM) {   /* this thread's kuser TLS slot, and TPIDRURO for ARMv7 code */
        uc_mem_write(g_uc, 0xffff0ff0u, &t->tls, 4);
        uc_reg_write(g_uc, UC_ARM_REG_C13_C0_3, &t->tls);
    }
    else uc_reg_write(g_uc, UC_MIPS_REG_CP0_USERLOCAL, &t->tls);   /* MIPS: the thread pointer rdhwr $29 reads */
    struct me_fault flt = {0};
    if (g_trace) fprintf(stderr, "  [t%d] starts at %08x sp=%08x tls=%08x\n", t->tid, t->entry_pc, t->sp, t->tls);
    int rc = guarded_emu_start(g_uc, t->entry_pc, &flt);    /* run to completion (or catch a host fault) */
    if (g_trace || (rc && !g_exit)) {
        uint32_t pc = 0; uc_reg_read(g_uc, g_arch == ME_ARCH_ARM ? UC_ARM_REG_PC : UC_MIPS_REG_PC, &pc);
        fprintf(stderr, "  [t%d] ends: %s (%d) pc=%08x state=%d\n", t->tid, rc ? uc_strerror((uc_err)rc) : "ok", rc, pc, (int)t->state);
    }
    if (flt.faulted) {       /* a worker host fault: flag the crash + tear the whole game down */
        fprintf(stderr, "portux: GAME CRASHED (worker host fault) pc=%p addr=%p in %s\n",
                (void *)flt.pc, (void *)flt.addr, g_cur_game[0] ? g_cur_game : "(unknown)");
        g_fault_addr = flt.addr; g_fault_pending = 1;   /* viewer pops a MessageBox */
        /* We can't engine_stop_all_threads() here (it would join ourselves). Instead kick the
           main thread out of uc_emu_start so the main loop runs the standard teardown -> idle. */
        BIGLOCK_LOCK();
        g_exit = 1;
        if (g_th[0].uc) uc_emu_stop(g_th[0].uc);
        BIGLOCK_UNLOCK();
        futex_wake_all();
        pthread_mutex_lock(&g_sigm); pthread_cond_broadcast(&g_sigc); pthread_mutex_unlock(&g_sigm);
    }
    BIGLOCK_LOCK();
    t->state = TH_DEAD;
    if (t->ctid) {                                  /* CLONE_CHILD_CLEARTID: clear + wake */
        uint32_t z = 0; uc_mem_write(g_uc, t->ctid, &z, 4);
        futex_wake(t->ctid, INT_MAX);
    }
    BIGLOCK_UNLOCK();
    return NULL;
}

/* ---- futex: hashed table of wait queues ----------------------------------- */
#define NFXQ 128
static struct fxq { pthread_mutex_t m; pthread_cond_t c; } g_fxq[NFXQ];
static void fxq_init(void) {
    for (int i = 0; i < NFXQ; i++) {
        pthread_mutex_init(&g_fxq[i].m, NULL);
        pthread_cond_init(&g_fxq[i].c, NULL);
    }
}
static struct fxq *fxq_for(uint32_t a) { return &g_fxq[(a >> 2) % NFXQ]; }

/* FUTEX_WAIT: block iff *uaddr == val. Called holding g_biglock; releases it while
   blocked so other threads run, re-acquires on wake. `abstime` (CLOCK_REALTIME absolute, NULL =
   infinite) is the guest's timeout -- HONOURING it is essential: glibc's timed waits
   (pthread_cond_timedwait, adaptive/timed mutex) call FUTEX_WAIT[_BITSET] with a deadline and
   expect to wake and re-poll when it elapses. Ignoring it (always pthread_cond_wait) left a
   single-threaded guest blocked indefinitely on a timed wait -- it only progressed on stray
   hash-collision wakes, which is what made Rhythmos's GPAC movie init crawl for minutes.
   Returns 0 woken, -ETIMEDOUT on timeout, -EAGAIN if value mismatched. */
int futex_wait(uint32_t uaddr, uint32_t val, const struct timespec *abstime) {
    struct fxq *q = fxq_for(uaddr);
    pthread_mutex_lock(&q->m);
    uint32_t cur = 0; uc_mem_read(g_uc, uaddr, &cur, 4);
    if (cur != val) { pthread_mutex_unlock(&q->m); return -11; /* EAGAIN */ }
    /* A signal that can be delivered interrupts the wait (-EINTR), as in the kernel: glibc's
       setxid (setuid/setgid in a threaded program) signals every thread and waits until each has
       run the handler; a thread left asleep in a futex never did (N900 Tower Bloxx hung there). */
    struct thread *t = g_self;
    if (t && (t->sig_pending & ~t->sig_blocked)) { pthread_mutex_unlock(&q->m); return -4; }
    if (t) t->fx_wait = uaddr;
    BIGLOCK_UNLOCK();                           /* let others run while we block */
    int r = abstime ? pthread_cond_timedwait(&q->c, &q->m, abstime)
                    : pthread_cond_wait(&q->c, &q->m);   /* atomically releases q->m */
    pthread_mutex_unlock(&q->m);
    BIGLOCK_LOCK();
    if (t) {
        t->fx_wait = 0;
        if (r != ETIMEDOUT && (t->sig_pending & ~t->sig_blocked)) {
            /* woken for the signal, or a wake-up and a signal together: report the wake-up (0)
               when the word changed, so it is not lost; else EINTR */
            uint32_t now = 0; uc_mem_read(g_uc, uaddr, &now, 4);
            if (now == val) return -4;
        }
    }
    return (r == ETIMEDOUT) ? -110 /* -ETIMEDOUT: guest re-checks + re-polls */ : 0;
}
int futex_wake(uint32_t uaddr, int n) {
    struct fxq *q = fxq_for(uaddr);
    /* Always broadcast: a queue is shared by every address hashing to it, so a signal could
       wake a waiter on another address and leave this one's waiter asleep (a lost wake-up).
       Futex waiters re-check their word, so the extra wakes are harmless. */
    pthread_mutex_lock(&q->m);
    pthread_cond_broadcast(&q->c);
    pthread_mutex_unlock(&q->m);
    return n;
}
/* Broadcast every wait-queue: a teardown (reset/reload) must free threads blocked in
   futex_wait so they return, re-check g_exit, and fall out of uc_emu_start. */
void futex_wake_all(void) {
    for (int i = 0; i < NFXQ; i++) {
        pthread_mutex_lock(&g_fxq[i].m);
        pthread_cond_broadcast(&g_fxq[i].c);
        pthread_mutex_unlock(&g_fxq[i].m);
    }
}

/* ---- signals: per-thread sigsuspend wait + restart wake ------------------- */
static pthread_mutex_t g_sigm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_sigc = PTHREAD_COND_INITIALIZER;

/* Wake every sigsuspend waiter so it re-checks its predicate. The teardown paths inline this;
   exported so the debugger's pause can also free a signal-blocked thread to reach a park point. */
void engine_wake_sigwaiters(void) {
    pthread_mutex_lock(&g_sigm);
    pthread_cond_broadcast(&g_sigc);
    pthread_mutex_unlock(&g_sigm);
}

/* Translated code is dropped from another thread's uc by that thread, never from here: removing
   a block that uc is executing makes Unicorn longjmp to that thread's stack from this one, and
   glibc aborts ("longjmp causes uninitialized stack frame", Jeode's JIT on the Zaurus). */
static pthread_mutex_t g_invm = PTHREAD_MUTEX_INITIALIZER;
void tb_invalidate_all(uint32_t lo, uint32_t hi) {
    if (hi <= lo) return;
    for (int i = 0; i < g_nth; i++) {
        struct thread *t = &g_th[i];
        if (!t->uc || t->state == TH_DEAD) continue;
        if (t == g_self) { uc_ctl_remove_cache(t->uc, lo, hi); continue; }
        pthread_mutex_lock(&g_invm);
        if (!t->inv_pending) { t->inv_lo = lo; t->inv_hi = hi; }
        else { if (lo < t->inv_lo) t->inv_lo = lo; if (hi > t->inv_hi) t->inv_hi = hi; }
        t->inv_pending = 1;
        pthread_mutex_unlock(&g_invm);
    }
}
void tb_apply_pending(void) {
    struct thread *t = g_self;
    if (!t || !t->inv_pending || !g_uc) return;
    pthread_mutex_lock(&g_invm);
    uint32_t lo = t->inv_lo, hi = t->inv_hi; t->inv_pending = 0;
    pthread_mutex_unlock(&g_invm);
    uc_ctl_remove_cache(g_uc, lo, hi);
}

/* deliver `sig` to the thread whose tid==pid; wake it if it's sigsuspended. */
static int g_siglog = -1;
long send_sig(int pid, int sig) {
    if (g_siglog < 0) g_siglog = getenv("ME_SIGLOG") ? 1 : 0;
    if (sig <= 0 || sig > 64) return 0;
    for (int i = 0; i < g_nth; i++) {
        if (g_th[i].tid != pid || g_th[i].state == TH_DEAD) continue;
        g_th[i].sig_pending |= (1ULL << (sig - 1));
        g_th[i].sig_code[sig] = g_send_code;
        if (g_siglog) fprintf(stderr, "SIG send sig=%d -> tid=%d (from t%d) state=%d "
            "pend=%llx blk=%llx deliverable=%d\n", sig, pid, g_self ? g_self->tid : -1,
            g_th[i].state, (unsigned long long)g_th[i].sig_pending,
            (unsigned long long)g_th[i].sig_blocked,
            (int)!!(g_th[i].sig_pending & ~g_th[i].sig_blocked & (1ULL << (sig - 1))));
        pthread_mutex_lock(&g_sigm);
        pthread_cond_broadcast(&g_sigc);    /* wake any sigsuspended thread to re-check */
        pthread_mutex_unlock(&g_sigm);
        uint32_t fw = g_th[i].fx_wait;       /* and one blocked in FUTEX_WAIT (it returns EINTR) */
        if (fw && !(g_th[i].sig_blocked & (1ULL << (sig - 1)))) futex_wake(fw, INT_MAX);
        return 0;
    }
    if (g_siglog) fprintf(stderr, "SIG send sig=%d -> tid=%d (from t%d): NO MATCH/dead\n",
                          sig, pid, g_self ? g_self->tid : -1);
    return 0;
}

/* A process-directed signal goes to a thread waiting for it in sigwait, else to one that does
   not block it, else to the first thread (where it stays pending), as the kernel picks. */
long send_sig_process(int sig) {
    if (sig <= 0 || sig > 64) return 0;
    uint64_t bit = 1ULL << (sig - 1); int pick = -1;
    for (int i = 0; i < g_nth && pick < 0; i++)
        if (g_th[i].state != TH_DEAD && (g_th[i].sigwait_set & bit)) pick = i;
    for (int i = 0; i < g_nth && pick < 0; i++)
        if (g_th[i].state != TH_DEAD && !(g_th[i].sig_blocked & bit)) pick = i;
    for (int i = 0; i < g_nth && pick < 0; i++)
        if (g_th[i].state != TH_DEAD) pick = i;
    return pick < 0 ? 0 : send_sig(g_th[pick].tid, sig);
}

/* rt_sigtimedwait: take a pending signal of `set` (blocked ones too), waiting up to the
   deadline (host µs of guest_timeofday, 0 = forever). Polls the POSIX timers while it waits:
   their signals may be what it waits for, and nothing else may make a syscall meanwhile. */
long sigwait_for(uint64_t set, uint64_t deadline_us) {
    struct thread *t = g_self;
    for (;;) {
        ptimers_poll();
        uint64_t got = t->sig_pending & set;
        if (got) {
            int sig = 1; while (!(got & (1ULL << (sig - 1)))) sig++;
            t->sig_pending &= ~(1ULL << (sig - 1)); t->sigwait_set = 0;
            return sig;
        }
        if (g_exit) { t->sigwait_set = 0; return -4; }
        if (deadline_us) { struct timeval tv; guest_timeofday(&tv);
            if ((uint64_t)tv.tv_sec * 1000000 + tv.tv_usec >= deadline_us) { t->sigwait_set = 0; return -11; } }
        t->sigwait_set = set;
        pthread_mutex_lock(&g_sigm);
        BIGLOCK_UNLOCK();
        dbg_wait_enter();
        if (!(t->sig_pending & set) && !g_exit) {
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 2000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
            pthread_cond_timedwait(&g_sigc, &g_sigm, &ts);
        }
        dbg_wait_exit();
        pthread_mutex_unlock(&g_sigm);
        BIGLOCK_LOCK();
    }
}

/* If the current thread has a pending, unblocked signal with a handler, enter it.
   Saves the pre-handler registers so (rt_)sigreturn can resume. */
void deliver_signals(void) {
    struct thread *t = g_self;
    if (g_siglog < 0) g_siglog = getenv("ME_SIGLOG") ? 1 : 0;
    if (g_siglog && t) fprintf(stderr, "SIG t%d deliver: has_sigsave=%d pend=%llx blk=%llx deliv=%llx\n",
        t->tid, t->has_sigsave, (unsigned long long)t->sig_pending,
        (unsigned long long)t->sig_blocked,
        (unsigned long long)(t->sig_pending & ~t->sig_blocked));
    if (!t || t->has_sigsave >= ME_SIGFRAMES) return;
    uint64_t deliv = t->sig_pending & ~t->sig_blocked;
    if (!deliv) return;
    int sig = 0;
    for (int s = 1; s <= 64; s++) if (deliv & (1ULL << (s - 1))) { sig = s; break; }
    t->sig_pending &= ~(1ULL << (sig - 1));
    uint32_t h = g_sigact[sig].handler;
    if (g_siglog) fprintf(stderr, "SIG t%d deliver sig=%d handler=%08x%s\n",
        t->tid, sig, h, (h == 0 || h == 1) ? " -> DROP (SIG_DFL/IGN)" : "");
    if (h == 0 || h == 1) return;               /* SIG_DFL / SIG_IGN: drop */
    int d = t->has_sigsave;
    for (int i = 0; i < g_nsregs; i++) t->sigsave[d][i] = gread(g_sregs[i]);
    /* the frame keeps the mask to restore (sigsuspend's own while it waited); the handler runs
       with the signal and its sa_mask blocked, as the kernel does */
    if (t->susp_active) { t->sigmask_frame[d] = t->susp_oldmask; t->susp_active = 0; }
    else t->sigmask_frame[d] = t->sig_blocked;
    t->sigmask_valid[d] = 1;
    t->sig_blocked |= g_sigact[sig].mask;
    if (!(g_sigact[sig].flags & 0x40000000u /* SA_NODEFER */)) t->sig_blocked |= 1ULL << (sig - 1);
    t->sig_blocked &= ~((1ULL << 8) | (1ULL << 18));   /* SIGKILL, SIGSTOP */
    t->has_sigsave = d + 1;
    if (g_arch == ME_ARCH_MIPS) mips_enter_handler(h, sig);
    else {
        gwrite(UC_ARM_REG_R0, (uint32_t)sig);
        if (g_sigact[sig].flags & 4 /* SA_SIGINFO */) {
            /* handler(sig, siginfo_t *, ucontext *): a siginfo (who sent it, how) and an empty
               ucontext on the stack below the interrupted frame; sigreturn restores sp. glibc's
               setxid handler acts only on SI_TKILL from its own process. */
            uint32_t sp = gread(UC_ARM_REG_SP);
            sp = (sp - 1024 - 128) & ~7u;
            uint8_t z[1152] = { 0 };
            int32_t si[5] = { sig, 0, t->sig_code[sig], g_nth ? g_th[0].tid : 100, 0 };
            memcpy(z, si, sizeof si);
            uc_mem_write(g_uc, sp, z, sizeof z);
            gwrite(UC_ARM_REG_R1, sp);
            gwrite(UC_ARM_REG_R2, sp + 128);
            gwrite(UC_ARM_REG_SP, sp);
        }
        gwrite(UC_ARM_REG_LR, SIG_TRAMP);
        gwrite(UC_ARM_REG_PC, h);
    }
    if (g_trace) fprintf(stderr, "  [signal %d -> handler %08x in tid %d]\n", sig, h, t->tid);
}

/* sigsuspend/pause: block (releasing g_biglock) until a deliverable signal arrives. */
void sigsuspend_wait(void) {
    if (g_siglog < 0) g_siglog = getenv("ME_SIGLOG") ? 1 : 0;
    if (g_siglog) fprintf(stderr, "SIG t%d sigsuspend_wait ENTER pend=%llx blk=%llx\n",
        g_self->tid, (unsigned long long)g_self->sig_pending,
        (unsigned long long)g_self->sig_blocked);
    pthread_mutex_lock(&g_sigm);
    BIGLOCK_UNLOCK();
    /* Mark the wait rather than interrupt it. sigsuspend is the one blocker here that a
       broadcast cannot release (waking it does not satisfy its predicate, so the caller loop
       re-enters), which used to mean a stop-the-world could never converge on a title with a
       LinuxThreads worker parked in __pthread_wait_for_restart_signal -- i.e. most of them.

       The thread is genuinely off-CPU here and its registers are stable, so a stop-the-world can
       simply COUNT it as quiesced. An earlier attempt made it rewind PC and restore its mask so
       it would re-execute the SVC, and that was wrong: mutating live guest CPU state and signal
       masks from inside a syscall handler races signal delivery, and corrupted the guest about
       one pause in eight. A savestate gets the restart it needs by writing the rewound PC into
       the FILE instead (state.c), leaving the running machine untouched. */
    dbg_wait_enter();
    while (!(g_self->sig_pending & ~g_self->sig_blocked) && !g_exit)
        pthread_cond_wait(&g_sigc, &g_sigm);   /* g_exit: a teardown woke us to bail out */
    dbg_wait_exit();
    pthread_mutex_unlock(&g_sigm);
    BIGLOCK_LOCK();
    if (g_siglog) fprintf(stderr, "SIG t%d sigsuspend_wait WAKE pend=%llx\n",
        g_self->tid, (unsigned long long)g_self->sig_pending);
}

void threads_init(void) {
    if (!g_threads_initialized) { fxq_init(); g_threads_initialized = 1; }
}

/* Stop + join every guest WORKER thread (i>=1). Called on the engine main thread while NOT
   holding g_biglock, by the reset/reload primitive. CPU-bound workers are forced out of
   uc_emu_start by uc_emu_stop; blocked ones are freed by the futex/sig broadcasts and then
   bail on g_exit. The main thread (g_th[0]) is the caller and has already left its own
   uc_emu_start, so it is neither stopped nor joined here. */
void engine_stop_all_threads(void) {
    /* Release any parked thread FIRST: a debugger pause left mid-teardown would otherwise wedge
       the join loop below forever, since a parked thread never returns from uc_emu_start. */
    dbg_force_resume();
    BIGLOCK_LOCK();
    g_exit = 1;
    for (int i = 1; i < g_nth; i++)
        if (g_th[i].uc && g_th[i].state != TH_DEAD) uc_emu_stop(g_th[i].uc);
    BIGLOCK_UNLOCK();
    if (g_threads_initialized) futex_wake_all();
    pthread_mutex_lock(&g_sigm); pthread_cond_broadcast(&g_sigc); pthread_mutex_unlock(&g_sigm);
    me_mq_wake_all();
    /* TWO passes, deliberately: (1) JOIN every worker, THEN (2) close every uc. uc_close mutates
       process-global qemu state (address-space teardown, etc.); doing it interleaved -- close
       worker i while workers i+1.. are STILL EXECUTING TCG (not yet joined) -- raced that global
       state against their memory accesses and corrupted a uc's internal pointers, which then
       crashed in a later free() inside arm_release. After pass 1 NO guest thread is running, so
       pass 2's closes touch no live state. (The multi-reload hard-crash: gp2x-static-titles-and-
       reload-crash.) */
    for (int i = 1; i < g_nth; i++)
        if (g_th[i].th) { pthread_join(g_th[i].th, NULL); g_th[i].th = 0; }
    /* Close each DISTINCT worker uc exactly once. If a uc pointer is aliased across slots (two
       g_th[] entries, or a worker slot equal to the main g_th[0].uc), closing it twice double-frees
       its TCGContext -- a later uc_close/arm_release then walks freed memory and faults in
       qht_destroy (the multi-reload hard-crash, gp2x-static-titles-and-reload-crash; confirmed
       under PageHeap+cdb as a UAF of the malloc'd tcg_ctx). Dedup here, and clear g_th[0].uc too
       if it aliases a worker so the main-uc close skips it.
       Close UNDER g_biglock: engine_request_reload (viewer/File->Open) scans g_th[].uc calling
       uc_emu_stop under g_biglock, so a reload request mid-teardown must not see a uc being closed. */
    uc_engine *closed[MAXTH]; int nclosed = 0;
    for (int i = 1; i < g_nth; i++) {
        uc_engine *u = g_th[i].uc;
        if (!u) continue;
        g_th[i].uc = NULL;
        if (g_th[0].uc == u) g_th[0].uc = NULL;          /* main aliases this worker -> skip later */
        int dup = 0; for (int j = 0; j < nclosed; j++) if (closed[j] == u) { dup = 1; break; }
        if (dup) continue;                                /* already closed this round */
        closed[nclosed++] = u;
        BIGLOCK_LOCK();
        uc_close(u);
        BIGLOCK_UNLOCK();
    }
}

/* Viewer thread (File->Open): request an in-process hot reload of host_path. Records the
   target, flags the bail, and kicks EVERY uc (incl. the main thread's) out of uc_emu_start so
   the main loop picks up g_reload_path and runs the reset+load. uc_emu_stop is thread-safe;
   g_biglock serialises against a syscall in flight. */
void engine_request_reload(const char *host_path) {
    if (!host_path || !*host_path) return;
    dbg_force_resume();   /* File->Open while paused must not deadlock the teardown */
    snprintf(g_reload_path, sizeof g_reload_path, "%s", host_path);
    g_reload_chdir = 1;   /* a new game from the picker -> run from its directory */
    BIGLOCK_LOCK();
    g_exit = 1;
    for (int i = 0; i < g_nth; i++) if (g_th[i].uc) uc_emu_stop(g_th[i].uc);
    BIGLOCK_UNLOCK();
    futex_wake_all();
    pthread_mutex_lock(&g_sigm); pthread_cond_broadcast(&g_sigc); pthread_mutex_unlock(&g_sigm);
}

void engine_request_shutdown(void) {
    dbg_force_resume();
    BIGLOCK_LOCK();
    g_shutdown = 1;
    g_exit = 1;
    for (int i = 0; i < g_nth; i++) if (g_th[i].uc) uc_emu_stop(g_th[i].uc);
    BIGLOCK_UNLOCK();
    if (g_shm) g_shm->quit = 1;
    if (g_threads_initialized) futex_wake_all();
    pthread_mutex_lock(&g_sigm); pthread_cond_broadcast(&g_sigc); pthread_mutex_unlock(&g_sigm);
    me_mq_wake_all();
}

/* Like engine_request_reload, but called from WITHIN a guest syscall (g_biglock already held, so
   it must NOT re-lock it). Kicks EVERY uc out -- not just the caller's -- because a chain-load
   (execve) can be issued from a worker thread (gp2xmenu launches the selected game off its main
   thread); stopping only the caller left the main thread spinning and the reload never ran. */
void engine_reload_in_syscall(const char *host_path) {
    if (!host_path || !*host_path) return;
    dbg_force_resume();   /* chain-load (execve/GPEComp re-exec) while paused */
    snprintf(g_reload_path, sizeof g_reload_path, "%s", host_path);
    g_reload_chdir = 1;
    g_exit = 1;
    for (int i = 0; i < g_nth; i++) if (g_th[i].uc) uc_emu_stop(g_th[i].uc);
    futex_wake_all();
    pthread_mutex_lock(&g_sigm); pthread_cond_broadcast(&g_sigc); pthread_mutex_unlock(&g_sigm);
}

/* allocate a thread slot; caller fills it + pthread_create. Returns index or -1. */
int thread_alloc(void) {
    for (int i = 0; i < g_nth; i++) if (g_th[i].state == TH_DEAD && !g_th[i].th) return i;
    if (g_nth >= MAXTH) return -1;
    return g_nth++;
}

/* ---- diagnostics ---------------------------------------------------------- */

/* PRECISE call chain: a stack word W is a real ARM return address only if the instruction at W-4
   is a bl (0xeb......) or blx-imm (0xfa/0xfb......). Filters out data that merely looks like a
   .text address. Scans both the main binary and the loaded libs. Extracted so the stderr dump and
   the JSON dump (and, later, the control channel) share ONE copy of the heuristic -- these games
   are mostly stripped statics, so this scan is frequently the only backtrace available. */
int th_backtrace(struct thread *t, uint32_t *out, int cap) {
    int n = 0;
    uint32_t sp = 0;
    if (!t || !t->uc || !out || cap <= 0) return 0;
    uc_reg_read(t->uc, g_reg_sp, &sp);
    for (int k = 0; k < 256 && n < cap; k++) {
        uint32_t w = 0;
        uc_mem_read(t->uc, sp + k * 4, &w, 4);
        if (!(w & 3) && w >= 0x8000 && w < 0x71000000) {      /* word-aligned, in the code arena */
            uint32_t insn = 0;
            if (uc_mem_read(t->uc, w - 4, &insn, 4) == UC_ERR_OK) {
                uint32_t top = insn >> 24;
                if (top == 0xeb || top == 0xfa || top == 0xfb) out[n++] = w;   /* bl / blx imm */
            }
        }
    }
    return n;
}

/* ME_THREADDUMP_JSON=<path>: the same snapshot dump_threads() prints, as machine-readable JSON so
   a harness/agent can reason about a hang (futex pile-ups, a worker stuck mid-syscall) instead of
   scraping stderr. Includes the FPA file, which is only readable cross-thread now that it lives in
   struct thread. Rewritten in full each time; best-effort, never aborts the run. */
void dump_threads_json(const char *path, const char *why) {
    FILE *f = fopen(path, "w");
    if (!f) return;
    static const char *sn[] = {"FREE","RUN","BLOCKED","SLEEPING","DEAD"};
    fprintf(f, "{\"why\":\"%s\",\"nth\":%d,\"threads\":[", why ? why : "", g_nth);
    for (int i = 0; i < g_nth; i++) {
        struct thread *t = &g_th[i];
        uint32_t rg[17] = {0};
        if (t->uc) for (int k = 0; k < 17; k++) uc_reg_read(t->uc, g_sregs[k], &rg[k]);
        /* sc_*: the syscall this thread is in the middle of, if any (intr_cb fills it). "parked
           in nr=240" is far more actionable than a bare PC when triaging a futex pile-up. */
        fprintf(f, "%s{\"i\":%d,\"tid\":%d,\"ppid\":%d,\"state\":\"%s\",\"last_pc\":%u,"
                   "\"sig_pending\":%llu,\"sig_blocked\":%llu,"
                   "\"sc_nr\":%u,\"sc_pc\":%u,\"sc_active\":%d,\"sc_args\":[",
                i ? "," : "", i, t->tid, t->ppid, sn[t->state & 7], t->last_pc,
                (unsigned long long)t->sig_pending, (unsigned long long)t->sig_blocked,
                t->sc_nr, t->sc_pc, t->sc_active);
        for (int k = 0; k < 6; k++) fprintf(f, "%s%u", k ? "," : "", t->sc_arg[k]);
        fprintf(f, "],\"regs\":[");
        for (int k = 0; k < 17; k++) fprintf(f, "%s%u", k ? "," : "", rg[k]);
        fprintf(f, "],\"fpa\":[");
        for (int k = 0; k < 8; k++) fprintf(f, "%s%.17g", k ? "," : "", t->fpa[k]);
        fprintf(f, "],\"fpsr\":%u,\"ra\":[", t->fpsr);
        uint32_t ra[32];
        int n = th_backtrace(t, ra, 32);
        for (int k = 0; k < n; k++) fprintf(f, "%s%u", k ? "," : "", ra[k]);
        fprintf(f, "]}");
    }
    fprintf(f, "]}\n");
    fclose(f);
}

void dump_threads(const char *why) {
    static const char *sn[] = {"FREE","RUN","BLOCKED","SLEEPING","DEAD"};
    fprintf(stderr, "== threads (%s) nth=%d ==\n", why, g_nth);
    for (int i = 0; i < g_nth; i++) {
        struct thread *t = &g_th[i];
        uint32_t pc = 0, lr = 0, sp = 0;
        uint32_t r[5] = {0,0,0,0,0};
        if (t->uc) {
            uc_reg_read(t->uc, g_reg_pc, &pc); uc_reg_read(t->uc, g_reg_lr, &lr);
            uc_reg_read(t->uc, g_reg_sp, &sp);
            uc_reg_read(t->uc, UC_ARM_REG_R0, &r[0]); uc_reg_read(t->uc, UC_ARM_REG_R1, &r[1]);
            uc_reg_read(t->uc, UC_ARM_REG_R2, &r[2]); uc_reg_read(t->uc, UC_ARM_REG_R3, &r[3]);
            uc_reg_read(t->uc, UC_ARM_REG_R4, &r[4]);
        }
        fprintf(stderr, "  [%d] tid=%d %-8s livePC=%08x lr=%08x lastSC=%08x sigP=%llx sigB=%llx\n"
                        "      r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x sp=%08x\n      bt:",
                i, t->tid, sn[t->state & 7], pc, lr, t->last_pc,
                (unsigned long long)t->sig_pending, (unsigned long long)t->sig_blocked,
                r[0], r[1], r[2], r[3], r[4], sp);
        for (int k = 0; t->uc && k < 160; k++) {           /* scan stack for .text ret-addrs */
            uint32_t w = 0; uc_mem_read(t->uc, sp + k * 4, &w, 4);
            if (w >= 0x8100 && w < 0x19bc00) fprintf(stderr, " %08x", w);
        }
        fprintf(stderr, "\n      ra:");   /* bl/blx-validated call chain -- see th_backtrace() */
        uint32_t ra[64];
        int nra = th_backtrace(t, ra, 64);
        for (int k = 0; k < nra; k++) fprintf(stderr, " %08x", ra[k]);
        fprintf(stderr, "\n");
    }
    looppc_dump();   /* ME_LOOPPC: hot block PCs since the last dump (the frozen loop body) */
}
