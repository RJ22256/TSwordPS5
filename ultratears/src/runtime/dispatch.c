// Guest address -> recompiled function lookup, and the host (HLE) function registry.
// Based on LASRecomp runtime/dispatch.c (MIT); TOTK: three modules linked statically into the executable.
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "hle.h"
#include "rt.h"

// Tables emitted by tools/lifter/gen.py for each module (<name>_table.c).
#if defined(__PROSPERO__)
// (TSword PS5) The lifted code is a library of its own on the console, tsgame.so, which the title loads before main
// (ps5/ut/gamecode.c: the PC's PS5 export builds it): its tables come from there by name.
const void *tsword_game_symbol(const char *name);
#else
#define GAME_TABLE(n) extern const uint64_t n##_fn_addrs[]; extern const GuestFn n##_fn_ptrs[]; extern const uint64_t n##_fn_count;
GAME_TABLE(main)
GAME_TABLE(subsdk0)
GAME_TABLE(sdk)
#endif

typedef struct { const uint64_t *addrs; const GuestFn *fns; uint64_t count, lo, hi; } FnTable;
static FnTable tables[MAX_MODULES];

// HLE stubs live at fake addresses HLE_BASE + 16*i
#define MAX_HLE 4096
typedef struct HleSlotS { const char *name; HostFn fn; void *native; char ret; } HleSlot;
static HleSlot hle_slots[MAX_HLE];
static int hle_count;

// Overrides of recompiled guest functions (by address)
#define MAX_OVERRIDE 1024
static struct { uint64_t addr; HostFn fn; const char *name; } overrides[MAX_OVERRIDE];
static int override_count;

// Host implementations registered by name (HLE_FUNC, hle.h)
#if defined(__linux__) || defined(__PROSPERO__)
extern const HleImplEntry __start_hle_impls[], __stop_hle_impls[];
#else
// PE/COFF: the linker sorts .hle$a < .hle$m (entries) < .hle$z by the text after '$'.
__attribute__((section(".hle$a"), used)) static const HleImplEntry __start_hle_impls[1];
__attribute__((section(".hle$z"), used)) static const HleImplEntry __stop_hle_impls[1];
#endif

static const HleImplEntry *hle_lookup_entry(const char *name) {
    const HleImplEntry *start = __start_hle_impls, *stop = __stop_hle_impls;
    __asm__("" : "+r"(start), "+r"(stop));  // separate objects: keep the compiler from reasoning about them
    for (const HleImplEntry *p = start; p < stop; p++)
        if (p->name && !strcmp(p->name, name)) return p;
    return NULL;
}
const void *hle_lookup_entry_public(const char *name) { return hle_lookup_entry(name); }
HostFn hle_lookup_impl(const char *name) {
    const HleImplEntry *e = hle_lookup_entry(name);
    return e ? e->fn : NULL;
}

/* (TSword PS5 0.5.9) What rt_dispatch keeps per thread - its dispatch cache, its preemption flag and the host call it
   is starting - lives in the guest thread's Cpu, in the padding between fpsr and v that lifted code never touches
   (cpu.h; guest_cpu_new zeroes it), instead of in thread-locals. The console's titles build with -femulated-tls, where
   a thread-local is a call to __emutls_get_address and pthread_getspecific: rt_dispatch read two on every indirect
   call of the game (the dispatch lookup measured 8.8-9.2 ns that way, 1.3-1.5 ns through the Cpu, on a Zen 2 PC with
   the console SDK's emutls.c), and every host call (NVN, SVCs' HLE functions) wrote and read three more. Cpu's
   layout, and so the game code id, is unchanged. */
#define DCACHE 4096
typedef struct { uint64_t addr; GuestFn fn; } DEnt;
typedef struct {
    volatile int *preempt;     // the thread's preemption request flag (threads.c), once it has one
    DEnt *cache;               // its dispatch cache (DCACHE entries), made at its first indirect call
    GuestFn hostfn;            // dispatch_slow -> hle_fn_thunk: the HLE function or override being entered
    const char *hostname;
    const struct HleSlotS *native;   // dispatch_slow -> hle_native_thunk: the HLE_NATIVE slot being entered
} CpuDisp;
_Static_assert(sizeof(CpuDisp) <= sizeof(((Cpu *)0)->_pad), "CpuDisp fits Cpu's padding");
_Static_assert(offsetof(Cpu, _pad) % 8 == 0, "CpuDisp aligned");
static inline CpuDisp *disp(Cpu *c) { return (CpuDisp *)(void *)c->_pad; }
// The virtual cores (host/threads.c); these defaults where there are none (unit tests, probes)
__attribute__((weak)) int runtime_core_away(void) { return 0; }
__attribute__((weak)) void runtime_core_back(int *away) { (void)away; }

/* Host calls in progress on this thread: HLE functions, overrides of game functions and SVCs. Game code a host call
   runs (a callback) runs inside it. Asynchronous preemption (host/threads.c) moves a thread off its virtual core only
   at 0: deeper, the host frames below may hold a host lock. */
__thread int rt_host_depth;
// (TSword PS5 0.4.12) which host call a guest thread is in, for the stall report (host/threads.c)
__attribute__((weak)) void runtime_thread_host(const char *name) { (void)name; }
static void hle_fn_thunk(Cpu *c) {   // an HLE_FUNC or an override, counted in rt_host_depth
    GuestFn f = disp(c)->hostfn;
    if (!rt_host_depth) runtime_thread_host(disp(c)->hostname);
    rt_host_depth++;
    f(c);
    rt_host_depth--;
    if (!rt_host_depth) runtime_thread_host(NULL);
}

void hle_native_thunk(Cpu *c) {
    const HleSlot *s = disp(c)->native;
    uint64_t (*f)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) = s->native;
    char kind = s->ret;
    int away = 0;
    if (!rt_host_depth) runtime_thread_host(s->name);
    rt_host_depth++;
    if (kind >= 'A' && kind <= 'Z') kind += 32, away = runtime_core_away();   // HLE_NATIVE_BLOCKING
    uint64_t r = f(c->x[0], c->x[1], c->x[2], c->x[3], c->x[4], c->x[5], c->x[6], c->x[7]);
    rt_host_depth--;
    if (!rt_host_depth) runtime_thread_host(NULL);
    if (away) runtime_core_back(&away);
    switch (kind) {
    case 'v': break;
    case 'b': c->x[0] = (uint8_t)r; break;
    case 'w': c->x[0] = (uint32_t)r; break;
    default: c->x[0] = r; break;
    }
}

static __thread uint64_t unimpl_pc;
static void hle_unimplemented(Cpu *c) {
    int i = (int)((unimpl_pc - HLE_BASE) / 16);
    FATAL("unimplemented host function %s (x0=%llx x1=%llx lr=%llx)\n", hle_slots[i].name,
          (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[30]);
}

uint64_t hle_register(const char *name, HostFn fn) {
    for (int i = 0; i < hle_count; i++)
        if (!strcmp(hle_slots[i].name, name)) return HLE_BASE + 16ull * i;
    if (hle_count == MAX_HLE) FATAL("too many HLE stubs\n");
    hle_slots[hle_count].name = strdup(name);
    hle_slots[hle_count].fn = fn;
    return HLE_BASE + 16ull * hle_count++;
}

uint64_t hle_register_entry(const char *name, const void *entry) {
    const HleImplEntry *e = entry;
    uint64_t a = hle_register(name, e->fn);
    HleSlot *s = &hle_slots[(a - HLE_BASE) / 16];
    s->native = e->native;
    s->ret = e->ret;
    return a;
}

void hle_override(uint64_t addr, HostFn fn, const char *name) {
    if (override_count == MAX_OVERRIDE) FATAL("too many overrides\n");
    overrides[override_count].addr = addr;
    overrides[override_count].fn = fn;
    overrides[override_count].name = name;
    override_count++;
}

static uint64_t hle_next = HLE_HEAP;
void *hle_alloc(uint64_t size) {
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    uint64_t a = hle_next;
    hle_next += (size + 63) & ~63ull;
    if (hle_next > HLE_HEAP + HLE_HEAP_SIZE) FATAL("HLE heap exhausted\n");
    pthread_mutex_unlock(&m);
    plat_commit(a, size);
    memset((void *)a, 0, size);
    return (void *)a;
}

/* The host code of the lifted modules: the first and the last function's address (host/threads.c, asynchronous
   preemption: an interrupted thread is moved only when it runs there). 0 before dispatch_init. */
int rt_lifted_range(uintptr_t *lo, uintptr_t *hi) {
    uintptr_t l = UINTPTR_MAX, h = 0;
    for (int t = 0; t < MAX_MODULES; t++)
        for (uint64_t k = 0; k < tables[t].count; k++) {
            uintptr_t f = (uintptr_t)tables[t].fns[k];
            if (f < l) l = f;
            if (f > h) h = f;
        }
    if (!h || l >= h) return 0;
    *lo = l, *hi = h;
    return 1;
}

// [TOTK] simd_fp.h vslow: a vector FP result with a NaN lane fixed across the vector, not lane by lane through the
// scalar path (on by default since 2026-11-06; TOTK_FP_NANVEC=0: lane by lane, as before)
int g_simd_nanvec = 1;

void dispatch_init(void) {
    const char *nv = getenv("TOTK_FP_NANVEC");
    g_simd_nanvec = !(nv && *nv == '0');
#if defined(__PROSPERO__)
    static const char *const names[] = {"main", "subsdk0", "sdk"};
    const uint64_t *addrs[MAX_MODULES];
    const GuestFn *fns[MAX_MODULES];
    uint64_t counts[MAX_MODULES];
    for (int t = 0; t < MAX_MODULES; t++) {
        char n[48];
        snprintf(n, sizeof n, "%s_fn_addrs", names[t]), addrs[t] = tsword_game_symbol(n);
        snprintf(n, sizeof n, "%s_fn_ptrs", names[t]), fns[t] = tsword_game_symbol(n);
        snprintf(n, sizeof n, "%s_fn_count", names[t]);
        const uint64_t *c = tsword_game_symbol(n);
        if (!addrs[t] || !fns[t] || !c) FATAL("the game code (tsgame.so) has no %s table\n", names[t]);
        counts[t] = *c;
    }
#else
    const uint64_t *addrs[] = {main_fn_addrs, subsdk0_fn_addrs, sdk_fn_addrs};
    const GuestFn *fns[] = {main_fn_ptrs, subsdk0_fn_ptrs, sdk_fn_ptrs};
    uint64_t counts[] = {main_fn_count, subsdk0_fn_count, sdk_fn_count};
#endif
    for (int t = 0; t < MAX_MODULES; t++)
        tables[t] = (FnTable){addrs[t], fns[t], counts[t], addrs[t][0], addrs[t][counts[t] - 1]};
}

GuestFn dispatch_lookup(uint64_t addr) {
    for (int t = 0; t < MAX_MODULES; t++) {
        FnTable *ft = &tables[t];
        if (addr < ft->lo || addr > ft->hi) continue;
        uint64_t lo = 0, hi = ft->count;
        while (lo < hi) {
            uint64_t mid = (lo + hi) / 2;
            if (ft->addrs[mid] < addr) lo = mid + 1;
            else hi = mid;
        }
        if (lo < ft->count && ft->addrs[lo] == addr) return ft->fns[lo];
    }
    return NULL;
}

// Small direct-mapped cache in front of the binary search: the thread's, in its Cpu (CpuDisp)

static GuestFn dispatch_slow(Cpu *c, DEnt *dc) {
    uint64_t pc = c->pc;
    if (pc >= HLE_BASE && pc < HLE_BASE + HLE_SIZE) {
        int i = (int)((pc - HLE_BASE) / 16);
        if (i < hle_count) {
            if (hle_slots[i].native) { disp(c)->native = &hle_slots[i]; return hle_native_thunk; }
            if (hle_slots[i].fn) { disp(c)->hostfn = hle_slots[i].fn; disp(c)->hostname = hle_slots[i].name; return hle_fn_thunk; }
            unimpl_pc = pc;
            return hle_unimplemented;
        }
    }
    for (int i = 0; i < override_count; i++)
        if (overrides[i].addr == pc) { disp(c)->hostfn = overrides[i].fn; disp(c)->hostname = "a game function's override"; return hle_fn_thunk; }
    GuestFn f = dispatch_lookup(pc);
    if (!f) {
        uint64_t off = 0;
        const char *s = loader_symbol_at(c->x[30], &off);
        FATAL("no function at %llx (lr=%llx %s+%llx)\n", (unsigned long long)pc, (unsigned long long)c->x[30],
              s ? s : "?", (unsigned long long)off);
    }
    if (dc) {
        unsigned h = (unsigned)(pc >> 2) & (DCACHE - 1);
        dc[h].addr = pc;
        dc[h].fn = f;
    }
    return f;
}

// Preemption point (host/threads.c runtime_core_checkpoint): a guest thread whose core a better thread waits for gives
// it up at its next indirect call or SVC, as Horizon would run the better thread at once. Without it the waiter got
// the core only when the holder blocked or slept (waits up to 26 ms). rt_preempt_flag: the running thread's request flag, set by threads.c; one load and branch here.
__thread volatile int *rt_preempt_flag;
void (*rt_preempt_fn)(void);

// The thread's preemption flag, from the thread-local until threads.c has set it (then kept in the Cpu: it stays the
// same until the thread ends), and its dispatch cache, made at its first indirect call.
static __attribute__((noinline)) volatile int *dispatch_preempt_flag(Cpu *c) {
    volatile int *f = rt_preempt_flag;
    if (f) disp(c)->preempt = f;
    return f;
}
static __attribute__((noinline)) DEnt *dispatch_cache_new(Cpu *c) {
    DEnt *dc = calloc(DCACHE, sizeof *dc);   // (none: every call takes the slow path, as correct, only slower)
    disp(c)->cache = dc;
    return dc;
}

// Always tail-calls, so chains of indirect jumps don't grow the host stack.
void rt_dispatch(Cpu *c) {
    CpuDisp *d = disp(c);
    volatile int *pf = d->preempt;
    if (__builtin_expect(!pf, 0)) pf = dispatch_preempt_flag(c);
    if (__builtin_expect(pf && *pf, 0)) rt_preempt_fn();
    DEnt *dc = d->cache;
    if (__builtin_expect(!dc, 0)) dc = dispatch_cache_new(c);
    unsigned h = (unsigned)(c->pc >> 2) & (DCACHE - 1);
    GuestFn f = dc && dc[h].addr == c->pc ? dc[h].fn : dispatch_slow(c, dc);
    __attribute__((musttail)) return f(c);
}

void guest_call(Cpu *c, uint64_t addr) {
    uint64_t lr = c->x[30];
    c->x[30] = 0;
    c->pc = addr;
    rt_dispatch(c);
    c->x[30] = lr;
}

void rt_udf(Cpu *c, uint64_t pc) {
    (void)c;
    FATAL("undefined instruction / trap at %llx\n", (unsigned long long)pc);
}

void rt_brk(Cpu *c, uint32_t imm, uint64_t pc) {
    (void)c;
    FATAL("brk #%u at %llx\n", imm, (unsigned long long)pc);
}

void rt_fatal_trace(void) {
    plat_print_backtrace();
    fflush(stderr);
    plat_fatal_notice();
    abort();
}

// ---- crash reporting (platform/*.c calls these)

// Host pc -> recompiled guest function containing it ("f_<addr>").
static int cmp_host(const void *a, const void *b) {
    uint64_t x = ((const uint64_t *)a)[0], y = ((const uint64_t *)b)[0];
    return x < y ? -1 : x > y;
}
const char *rt_host_fn_name(uint64_t pc, uint64_t *offset) {
    static uint64_t (*byhost)[2];  // {host address, guest address}, sorted by host address
    static uint64_t n;
    static __thread char name[32];
    if (!byhost) {
        uint64_t total = 0, k = 0;
        for (int t = 0; t < MAX_MODULES; t++) total += tables[t].count;
        uint64_t (*v)[2] = malloc(total * sizeof *v);
        if (!v) return NULL;
        for (int t = 0; t < MAX_MODULES; t++)
            for (uint64_t i = 0; i < tables[t].count; i++) {
                v[k][0] = (uint64_t)(uintptr_t)tables[t].fns[i];
                v[k++][1] = tables[t].addrs[i];
            }
        qsort(v, k, sizeof *v, cmp_host);
        n = k;
        byhost = v;
    }
    uint64_t lo = 0, hi = n;  // last entry with host address <= pc
    while (lo < hi) {
        uint64_t mid = (lo + hi) / 2;
        if (byhost[mid][0] <= pc) lo = mid + 1;
        else hi = mid;
    }
    if (!lo || pc - byhost[lo - 1][0] > 0x100000) return NULL;
    snprintf(name, sizeof name, "f_%llx", (unsigned long long)byhost[lo - 1][1]);
    if (offset) *offset = pc - byhost[lo - 1][0];
    return name;
}

bool rt_fault_watch(uint64_t fa, uint64_t pc) { (void)fa; (void)pc; return false; }

void (*rt_fault_extra)(void);   // the host's guest-state report (registers, guest call chain), set at startup

void rt_fault_report(const char *what, uint64_t fa, uint64_t pc, uint64_t lr) {
    uint64_t po = 0, lo = 0;
    const char *ps = rt_host_fn_name(pc, &po), *ls = rt_host_fn_name(lr, &lo);
    if (!ps) ps = plat_symbol(pc, &po);
    fprintf(stderr, "\n*** %s accessing %#llx\n    host pc %llx (%s+%llx)\n    host lr %llx (%s)\n", what,
            (unsigned long long)fa, (unsigned long long)pc, ps ? ps : "?", (unsigned long long)po,
            (unsigned long long)lr, ls ? ls : "?");
    if (rt_fault_extra) rt_fault_extra();
    rt_fatal_trace();
}

// ---- function-entry profiler hook (cpu.h FN_ENTER): off unless a profiler sets g_fnprof
volatile int g_fnprof;
void (*volatile g_fnprof_cb)(uint64_t addr, uint64_t lr, uint64_t x0);   // development hooks (host/watch.c TOTK_BONES_BIRTH)
void fnprof_hit(uint64_t addr, uint64_t lr, uint64_t x0) { if (g_fnprof_cb) g_fnprof_cb(addr, lr, x0); }

// ---- CNTPCT_EL0: the Switch's 19.2 MHz system counter
// The Switch's 19.2 MHz counter: ns * 12 / 625, as a multiply by that ratio in 16.48 fixed point (a 128-bit division
// per call before; the game reads the counter often).
uint64_t rt_ticks(void) { return (uint64_t)(((unsigned __int128)plat_now_ns() * (((12ull << 48) + 312) / 625)) >> 48); }
