// par.c - multi-threaded fluid packet collision for the PhysX 2.8.3 software core (loaded by physx_loader.c).
//
// What the 2.8.3 core does (reverse engineered, RVAs inside PhysXCore.dll 2.8.3):
//   13CFE0 (fluid "collision" stage) --> 15CE60(this, ...)  loops over all fluid packets of one fluid,
//     15CE60 --> 15C760(packet, ..., ctx = this+0x58, ...)  per packet: particles in chunks of 300, vs all shapes in the packet's list
//        15C760 --> 15BF20 per (chunk, shape) --> (mesh) 16AB60 --> 10CA40 (tree query) + 16A730/16A090 (particle vs triangle)
//   Everything a packet touches is private to the packet (its particles, its stack buffers) except the "collision
//   context" that lives inside `this`: ctx = this+0x58 (0x19c bytes: query container + OPCODE-style collider) and a
//   shape-transform array at this+0x1f4.  Those are built by the constructor at 15A260.
// Parallelisation: split the packet array of 15CE60 into tasks and let N threads run the *original* 15CE60 on their
// share, each with a private "shadow" copy of `this` (parameters copied, ctx/transform array freshly constructed with the
// core's own constructor).  The results of a packet do not depend on order/thread, so the simulation stays bit-identical.
//
// Load balancing: every task is timed.  The cost of each packet cell (keyed by fluid + cell coordinates) is remembered from the
// previous step; packets that are predicted to be expensive are split into several tasks over sub-ranges of their particles
// (a clone of the packet object with a narrowed cell record), and tasks are started heaviest-first.
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <math.h>
#include <xmmintrin.h>
#include <intrin.h>

extern void logf_(const char* fmt, ...);
#include "par_ctl.h"
#include "par_calls.h"
#include "par_273.h"
#include "par_bench.h"
#include "par_packet_clone.h"
#include "mafia_query_cache.h"
extern int  par_bl2_try_install(HMODULE core, int stats, int skip);
extern int  par_280_install(unsigned char* base, int which);
extern void par_273_install(unsigned char* base);
extern void par_275_install(unsigned char* base);
extern void par_283_tri_install(unsigned char* base, const char* dir);
extern void ll_debris_install(unsigned char* core, const char* dir);
extern void par_283_tri_report(void);
extern void par_280_report(void);
extern void par_me_install(void);
extern void par_cloth_install(unsigned char* base, int core_variant_283, int stats);
extern void par_cloth_report(void);
extern void par_bl2_report(void);

#define RVA_CE60       0x15CE60          // = variant 0 (the 2.8.3 build the measurement code below was written for); see g_variants
#define RVA_CTOR        0x15A260
typedef struct ShadowLayout { unsigned head, tail_from, tail_to, bytes; } ShadowLayout;
static const ShadowLayout g_layout283 = { 0x58, 0x200, 0x230, 0x240 };
static const ShadowLayout* g_layout = &g_layout283;
#define MAX_WORKERS     31

typedef void  (__fastcall *ce60_fn)(void* self, void* edx, void* a1, void* a2, void* a3, void* a4, void* a5, void** pkts, unsigned count, float dt);
typedef void* (__fastcall *ctor_fn)(void* self);

static ce60_fn g_orig;
static void __fastcall timed_original(void* self,void* edx,void* a1,void* a2,void* a3,void* a4,void* a5,void** pkts,unsigned count,float dt) {
    LONGLONG start=par_call_begin();g_orig(self,edx,a1,a2,a3,a4,a5,pkts,count,dt);
    par_call_end(start,PCALL_NATIVE_DISPATCH,self,count,0,0);
}
static ctor_fn g_ctor;
static unsigned char* g_base;
static int g_is283 = 0;                   // the core is one of the known PhysX 2.8.3 builds
static int g_mafia_split_core = 0;        // whole-file verified 2010 Mafia runtime
int par_is_283(void) { return g_is283; }
static int g_threads = 0;                 // total threads including the caller (<=1: disabled)
static int g_stats = 0;
static int g_qmeasure = 0;                // PXPAR_QMEASURE / 4th number: measure-only statistics about the tree query (10CA40; Last Light 1B02D0) - changes nothing
static volatile LONG g_stepid = 0;
static int g_skip = 0;                    // PXPAR_SKIP / 3rd number in physx_par.txt: do NOT run the fluid collision at all (timing experiment only!)
static double g_freq_us = 1.0;            // QPC ticks per microsecond

// tuning (environment variables PXPAR_*)
static double   g_min_us   = 150.0;       // jobs predicted cheaper than this run serially (waking the pool costs ~50-100 us)
static double   g_target_floor_us = 80.0; // never make tasks smaller than this (predicted)
static unsigned g_split_min = 600;        // packets with more particles than this are always split into <=300-particle pieces
static unsigned g_max_k = 64;             // max pieces per packet
static unsigned g_max_clones = 4096;
static double   g_fix_target_us = 0;      // PXPAR_FIXTARGET: force this task size (testing)

// A unit of work = one packet, or a clone of the packet object whose cell record (particle start/count, read through the
// packet's vtable getters) is narrowed to a sub-range of its particles.
typedef struct Task { void* pkt; double pred; LONGLONG dt; unsigned n, pn, owner, k; } Task;
#define MAX_SHAPES   128
typedef struct Clone { unsigned char obj[0x48]; unsigned char cell[16]; unsigned char node[MAX_SHAPES][16]; } Clone;
#define PKT_CELL     0x30               // packet+0x30 -> cell record {s16 x,y,z; u16 count @+6; u16 first @+8}
#define PKT_LIST     0x38               // intrusive list head {prev,next}; node = {prev,next,shape,...}
#define CHUNK        300

typedef struct Job {
    void *self, *a1, *a2, *a3, *a4, *a5; float dt;
    Task* tasks; unsigned ntasks; volatile LONG next;
    unsigned short cw; unsigned csr;
    LONGLONG t_wake;                           // QPC when the helpers were signalled (wake-up latency measurement)
    LONGLONG busy[MAX_WORKERS + 1];
    uint64_t query_epoch;
} Job;

typedef struct Worker { HANDLE th, go, done; unsigned char* shadow; int slot; LONGLONG lat; } Worker;

static Worker g_w[MAX_WORKERS];
static int g_nw = 0;                      // number of helper threads
static Job* volatile g_job;
static volatile LONG g_busy = 0;
static volatile LONG g_quit = 0;

// statistics (logged periodically / at process end)
static volatile LONG g_calls_par = 0, g_calls_ser = 0, g_calls_busy = 0;
static unsigned g_dbg_wait_us, g_dbg_tasks, g_dbg_woke, g_dbg_lat_us, g_dbg_log_us;   // per-call diagnostics for the event trace (physics thread only)
static LONGLONG g_t_par = 0;

// ------------------------------------------------------------------------------------------------ cost predictor
typedef struct PredEnt { void* owner; short x, y, z; unsigned short n; float us; unsigned stamp; } PredEnt;   // 20 bytes
#define PRED_N 16384
static PredEnt g_pred[PRED_N];
static unsigned g_callno = 1;
static double g_avg_us_per_particle = 1.0;

static unsigned pred_hash(void* o, short x, short y, short z)
{
    unsigned h = (unsigned)(size_t)o * 2654435761u;
    h ^= (unsigned)(unsigned short)x * 0x9E3779B1u; h = (h << 13) | (h >> 19);
    h ^= (unsigned)(unsigned short)y * 0x85EBCA6Bu; h = (h << 13) | (h >> 19);
    h ^= (unsigned)(unsigned short)z * 0xC2B2AE35u; h ^= h >> 15;
    return h;
}
static PredEnt* pred_lookup(void* o, short x, short y, short z, int create)
{
    unsigned h = pred_hash(o, x, y, z); PredEnt* oldest = NULL;
    for (int p = 0; p < 8; ++p) {
        PredEnt* e = &g_pred[(h + p) & (PRED_N - 1)];
        if (e->stamp && e->owner == o && e->x == x && e->y == y && e->z == z) return e;
        if (!e->stamp) { oldest = e; break; }
        if (!oldest || e->stamp < oldest->stamp) oldest = e;
    }
    if (!create) return NULL;
    oldest->owner = o; oldest->x = x; oldest->y = y; oldest->z = z; oldest->n = 0; oldest->us = 0; oldest->stamp = 0;
    return oldest;
}

// ------------------------------------------------------------------------------------------------ diagnostics
#define NB 8
static const unsigned g_bucket_hi[NB] = { 1, 2, 4, 8, 16, 64, 300, 0xFFFFFFFFu };
static struct { unsigned long cnt, over1ms; double sum_us, max_us; } g_bk[NB];

static void bucket_add(unsigned n, double us)
{
    int b = 0; while (b < NB - 1 && n > g_bucket_hi[b]) ++b;
    g_bk[b].cnt++; g_bk[b].sum_us += us; if (us > g_bk[b].max_us) g_bk[b].max_us = us; if (us > 1000.0) g_bk[b].over1ms++;
}

// ------------------------------------------------------------------------------------------------ worker pool
static void run_tasks(Job* j, void* self, int slot)
{
    uint64_t previous=t_mq_epoch;t_mq_epoch=j->query_epoch;
    __try {
    for (;;) {
        LONG i = _InterlockedIncrement(&j->next) - 1;
        if ((unsigned)i >= j->ntasks) break;
        void* pk = j->tasks[i].pkt;
        LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
        timed_original(self, NULL, j->a1, j->a2, j->a3, j->a4, j->a5, &pk, 1, j->dt);
        QueryPerformanceCounter(&b);
        j->tasks[i].dt = b.QuadPart - a.QuadPart;
        j->busy[slot] += b.QuadPart - a.QuadPart;
    }
    } __finally {t_mq_epoch=previous;}
}

static void apply_fpu(const Job* j)
{
    unsigned short cw = j->cw; unsigned csr = j->csr;
    __asm { fldcw cw }
    _mm_setcsr(csr);
}

static DWORD WINAPI worker_main(LPVOID p)
{
    Worker* w = (Worker*)p;
    for (;;) {
        WaitForSingleObject(w->go, INFINITE);
        if (g_quit) break;
        Job* j = g_job;
        { LARGE_INTEGER q; QueryPerformanceCounter(&q); w->lat = q.QuadPart - j->t_wake; }
        if (!w->shadow) {
            w->shadow = (unsigned char*)_aligned_malloc(g_layout->bytes, 64);
            memset(w->shadow, 0, g_layout->bytes);
            memcpy(w->shadow, j->self, g_layout->head);
            g_ctor(w->shadow);
        }
        memcpy(w->shadow, j->self, g_layout->head);
        memcpy(w->shadow + g_layout->tail_from, (unsigned char*)j->self + g_layout->tail_from, g_layout->tail_to - g_layout->tail_from);
        apply_fpu(j);
        run_tasks(j, w->shadow, w->slot);
        SetEvent(w->done);
    }
    return 0;
}

static void ensure_pool(int helpers)                  // grows the pool to `helpers` threads (never shrinks; surplus threads just sleep)
{
    int before = g_nw;
    while (g_nw < helpers && g_nw < MAX_WORKERS) {
        int i = g_nw;
        g_w[i].slot = i + 1;
        g_w[i].go = CreateEventA(NULL, FALSE, FALSE, NULL);
        g_w[i].done = CreateEventA(NULL, FALSE, FALSE, NULL);
        g_w[i].th = CreateThread(NULL, 4 << 20, worker_main, &g_w[i], STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
        if (!g_w[i].th) { CloseHandle(g_w[i].go); CloseHandle(g_w[i].done); break; }   // no thread: stay with the helpers we have
        ++g_nw;
    }
    if (g_nw != before) logf_("par: %d helper threads running", g_nw);
}

// ------------------------------------------------------------------------------------------------ query measurement
// 10CA40 = tree query (this = collider, a1 = ctx+0x10, a2 = OBB {center[3], extents[3], rot[9]} (60 bytes), a3 = mesh model, a4,a5 = 0).
// Called from 16AB60 (return address 16ADD9) once per particle cell and mesh shape.  Result = triangle index list in the
// collider's container ([this+0x10] -> {+4 count, +8 u32 array}).  Here we only *measure* how often an identical query
// (same box bits, model, flags) repeats and whether it then gives an identical result - nothing is cached or changed.
// Last Light's core has the same query at 1B02D0, called from its per-cell mesh loop 181280 (return address 18151A) with the same
// arguments (OBB built on the stack, model = [shape+2C], a4 = a5 = 0), the same ret 14h and the same result container.
typedef struct QueryMap { int variant; unsigned query_rva, ret_rva; unsigned char sig[14]; int sig_len; unsigned resize_rva; } QueryMap;   // resize_rva: 0 = no exact cache (layout not verified)
static const QueryMap g_qmaps[] = {         // the first 6 bytes are whole instructions (they are copied to the trampoline)
    { 0, 0x10CA40, 0x16ADD9, { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x74, 0x53, 0x56, 0x8B, 0xF1, 0x8B, 0x46, 0x04 }, 13, 0 },        // push ebp / mov ebp,esp / sub esp,74h
    { 2, 0x1B02D0, 0x18151A, { 0x81, 0xEC, 0x88, 0x00, 0x00, 0x00, 0x53, 0x55, 0x56, 0x8B, 0xF1, 0x8B, 0x46, 0x04 }, 14, 0x1AC570 },  // sub esp,88h
};
static const unsigned char g_sig_resize[] = { 0xD9, 0xEE, 0x83, 0xEC, 0x0C, 0x56, 0x8B, 0xF1, 0xD8, 0x5E, 0x0C };       // fldz / sub esp,0Ch / push esi / mov esi,ecx / fcomp [esi+0Ch]
static unsigned char* g_qret;               // return address of the measured call site (the query's other callers are passed through)
typedef int (__fastcall *q_fn)(void* self, void* edx, void* a1, const float* obb, void* model, void* a4, void* a5);
static q_fn g_origq;
typedef struct QEnt { unsigned long long key; unsigned step, ms, reshash, count, pad; } QEnt;
#define QN (1 << 20)
static QEnt* g_qt;
static volatile LONG g_qlock[256];
static volatile LONG g_qcl;
#define QA 7
static struct { unsigned long cnt, impure, empty; double us; } g_qa[QA];    // by age in hook calls: 0 same,1,2-3,4-15,16-63,64+ ; 6 = never seen
static struct { unsigned long cnt; double us; } g_qms[5];                    // hits by age in ms: <5,<20,<100,<500,>=500
static unsigned long g_qn; static double g_qus, g_task_us;
static unsigned long g_qtri_sum, g_qempty;
static unsigned long long g_t0_qpc;

// mode 2: light timing only (one rdtsc pair per query), per-thread accumulators
#define TB 8
typedef struct TQ { struct TQ* next; unsigned long n, nempty; double us, us_empty; unsigned long hb[TB]; double hus[TB]; } TQ;
static TQ* volatile g_tq_list;
static __declspec(thread) TQ* t_tq;
static double g_tsc_per_us = 3500.0;
static const double g_tb_hi[TB] = { 0.25, 0.5, 1, 2, 5, 20, 100, 1e30 };

static TQ* tq_get(void)
{
    if (!t_tq) {
        TQ* t = (TQ*)calloc(1, sizeof(TQ));
        for (;;) { TQ* h = g_tq_list; t->next = h; if (_InterlockedCompareExchangePointer((void* volatile*)&g_tq_list, t, h) == h) break; }
        t_tq = t;
    }
    return t_tq;
}

static int __fastcall hook_q2(void* self, void* edx, void* a1, const float* obb, void* model, void* a4, void* a5)
{
    if ((unsigned char*)_ReturnAddress() != g_qret) return g_origq(self, edx, a1, obb, model, a4, a5);
    unsigned long long c0 = __rdtsc();
    int r = g_origq(self, edx, a1, obb, model, a4, a5);
    unsigned long long c1 = __rdtsc();
    double us = (double)(c1 - c0) / g_tsc_per_us;
    unsigned char* cont = *(unsigned char**)((unsigned char*)self + 0x10);
    unsigned cnt = cont ? *(unsigned*)(cont + 4) : 0;
    TQ* t = tq_get();
    t->n++; t->us += us; if (!cnt) { t->nempty++; t->us_empty += us; }
    int b = 0; while (b < TB - 1 && us > g_tb_hi[b]) ++b;
    t->hb[b]++; t->hus[b] += us;
    return r;
}

static void qreport2(void)
{
    unsigned long n = 0, ne = 0, hb[TB] = { 0 }; double us = 0, ue = 0, hus[TB] = { 0 };
    for (TQ* t = g_tq_list; t; t = t->next) { n += t->n; ne += t->nempty; us += t->us; ue += t->us_empty; for (int b = 0; b < TB; ++b) { hb[b] += t->hb[b]; hus[b] += t->hus[b]; } }
    if (!n) return;
    static const char* nm[TB] = { "<0.25us", "<0.5us", "<1us", "<2us", "<5us", "<20us", "<100us", ">=100us" };
    char line[700]; int o = 0;
    for (int b = 0; b < TB; ++b) if (hb[b]) o += snprintf(line + o, sizeof(line) - o, " [%s: %.1f%% of queries, %.1f%% of query time]", nm[b], 100.0 * hb[b] / n, 100.0 * hus[b] / us);
    logf_("par: QTIMING %lu queries, %.2f us avg (empty results %.1f%% of queries, avg %.2f us; non-empty avg %.2f us); query time = %.1f%% of fluid-collision task time (%.0f ms total of %.0f ms) | cost histogram:%s",
          n, us / n, 100.0 * ne / n, ne ? ue / ne : 0.0, n > ne ? (us - ue) / (n - ne) : 0.0, g_task_us > 0 ? 100.0 * us / g_task_us : 0.0, us / 1000.0, g_task_us / 1000.0, line);
}

static unsigned long long fnv64(const void* p, int n, unsigned long long h)
{
    const unsigned char* b = (const unsigned char*)p;
    for (int i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ULL; }
    return h;
}

static int __fastcall hook_q(void* self, void* edx, void* a1, const float* obb, void* model, void* a4, void* a5)
{
    if ((unsigned char*)_ReturnAddress() != g_qret) return g_origq(self, edx, a1, obb, model, a4, a5);
    LARGE_INTEGER t0, t1; QueryPerformanceCounter(&t0);
    int r = g_origq(self, edx, a1, obb, model, a4, a5);
    QueryPerformanceCounter(&t1);
    double us = (double)(t1.QuadPart - t0.QuadPart) / g_freq_us;

    unsigned long long key = fnv64(obb, 60, 1469598103934665603ULL);
    unsigned extra[4]; extra[0] = (unsigned)(size_t)model; extra[1] = (unsigned)(size_t)a4; extra[2] = (unsigned)(size_t)a5; extra[3] = *(unsigned*)((unsigned char*)self + 4);
    key = fnv64(extra, 16, key);
    unsigned char* cont = *(unsigned char**)((unsigned char*)self + 0x10);
    unsigned cnt = cont ? *(unsigned*)(cont + 4) : 0; unsigned* arr = cont ? *(unsigned**)(cont + 8) : 0;
    unsigned rh = 2166136261u;
    if (cnt <= (1u << 20) && arr) for (unsigned i = 0; i < cnt; ++i) { rh ^= arr[i]; rh *= 16777619u; }
    unsigned step = (unsigned)g_stepid; unsigned ms = (unsigned)((t1.QuadPart - g_t0_qpc) / (g_freq_us * 1000.0));

    unsigned idx = (unsigned)(key ^ (key >> 32)) & (QN - 1);
    volatile LONG* lk = &g_qlock[idx & 255];
    while (_InterlockedCompareExchange(lk, 1, 0)) _mm_pause();
    QEnt* e = NULL; QEnt* oldest = NULL; int hit = 0;
    for (int p = 0; p < 4; ++p) {
        QEnt* c = &g_qt[(idx + p) & (QN - 1)];
        if (c->step && c->key == key) { e = c; hit = 1; break; }
        if (!c->step) { oldest = c; break; }
        if (!oldest || c->step < oldest->step) oldest = c;
    }
    unsigned age = 0, ams = 0; int impure = 0;
    if (hit) { age = step - e->step; ams = ms - e->ms; impure = (e->count != cnt || e->reshash != rh); }
    else e = oldest;
    e->key = key; e->step = step ? step : 1; e->ms = ms; e->reshash = rh; e->count = cnt;
    _InterlockedExchange(lk, 0);

    while (_InterlockedCompareExchange(&g_qcl, 1, 0)) _mm_pause();
    g_qn++; g_qus += us; if (!cnt) g_qempty++; g_qtri_sum += cnt;
    int b = !hit ? 6 : age == 0 ? 0 : age == 1 ? 1 : age <= 3 ? 2 : age <= 15 ? 3 : age <= 63 ? 4 : 5;
    g_qa[b].cnt++; g_qa[b].us += us; if (impure) g_qa[b].impure++; if (!cnt) g_qa[b].empty++;
    if (hit) { int m = ams < 5 ? 0 : ams < 20 ? 1 : ams < 100 ? 2 : ams < 500 ? 3 : 4; g_qms[m].cnt++; g_qms[m].us += us; }
    _InterlockedExchange(&g_qcl, 0);
    return r;
}

static void qreport(void)
{
    if (g_qmeasure == 2) { qreport2(); return; }
    if (!g_qmeasure || !g_qn) return;
    static const char* nm[QA] = { "same call", "prev call", "2-3 calls", "4-15 calls", "16-63 calls", "64+ calls", "never seen" };
    char line[900]; int o = 0; double hitus = 0; unsigned long impure = 0;
    for (int b = 0; b < QA; ++b) {
        o += snprintf(line + o, sizeof(line) - o, " [%s: %.1f%% of queries, %.1f%% of query time%s]", nm[b], 100.0 * g_qa[b].cnt / g_qn, 100.0 * g_qa[b].us / g_qus,
                      g_qa[b].impure ? " IMPURE!" : "");
        if (b < 5) { hitus += g_qa[b].us; } impure += g_qa[b].impure;
    }
    logf_("par: QMEASURE %lu queries, query time = %.1f%% of fluid-collision task time, %.1f%% of results empty, avg %.1f triangles, repeats:%s", g_qn,
          g_task_us > 0 ? 100.0 * g_qus / g_task_us : 0.0, 100.0 * g_qempty / g_qn, (double)g_qtri_sum / g_qn, line);
    logf_("par: QMEASURE identical-key hits (age<=63 calls) = %.1f%% of query time = %.1f%% of all fluid-collision time; result mismatches for identical keys: %lu", 100.0 * hitus / g_qus,
          g_task_us > 0 ? 100.0 * hitus / g_task_us : 0.0, impure);
    logf_("par: QMEASURE hit age in ms: <5ms %lu, <20ms %lu, <100ms %lu, <500ms %lu, older %lu", g_qms[0].cnt, g_qms[1].cnt, g_qms[2].cnt, g_qms[3].cnt, g_qms[4].cnt);
}

// ---- exact tree-query cache (Last Light; PXPAR_QCACHE 0 off, 1 on = default, 2 re-run and compare every hit; par_noqcache.txt = off)
// The fluid collision asks the mesh's OPCODE tree (OBB collider, 1B02D0) which triangles touch each (cell, mesh) box. In Last Light's
// benchmark ~90% of that time repeats a query with the identical 60-byte box and mesh 2-3 steps later (docs/METRO_LAST_LIGHT_AUDIT.md).
// The answer depends only on the box, the mesh, the collider's incoming flags and its byte +130h: the call site clears the
// first-contact and temporal-coherence flags and passes no world matrices, so no history is used (QMEASURE mode 1: 0 mismatches
// over ~37M repeats). A hit replays what the query leaves for its readers: the triangle list in the result container (the cache's
// own, *a1, or the collider's, +134h - recorded per entry), the flags, model / mesh pointers and test counters. The collider's other
// fields are scratch that every query recomputes before reading.
// Layout (the game is 32-bit without large-address support): a box is {centre, extents, rotation}, and per mesh the extents and
// rotation are the same for every cell, so (mesh, its fingerprint, flags, extents, rotation) is interned once (QIRec, 64 bytes) and
// an entry is keyed on that identity plus the exact centre: 32 bytes, 4-way sets, 512K entries in 16 MB. Triangle lists live in a ring.
// Guards: the key carries a fingerprint of the mesh (its pointers, counts, first triangle and vertex); entries expire 64-128 fluid
// steps after they were computed and whenever the stage pauses (level loads) or is switched off; every 64th hit is re-run and
// compared, and a mismatch switches the cache off for the session (logged).
#define QC_SETS    (1 << 17)                 // x 4 ways = 512K entries x 32 bytes = 16 MB
#define QC_WAYS    4
#define QC_ARENA   (1 << 21)                 // ring of triangle indices (8 MB)
#define QC_MAXRES  4095                      // longer results are not cached
#define QC_MAXAGE  128                       // fluid steps since the entry was computed (hits do not extend it)
#define QI_N       8192                      // interned box parts: 8192 x 64 bytes
typedef struct QIRec { volatile LONG id; unsigned model, fp, fin; unsigned re[12]; } QIRec;   // id (written last) = epoch * QI_N + index + 1
typedef struct QCEnt {
    volatile LONG seq;                       // even: stable, odd: being written (seqlock; readers that see a change just miss)
    unsigned stamp, iid;                     // step computed; interned identity
    unsigned c[3];                           // the box centre (bit pattern)
    unsigned w0;                             // bit 31 triangles in the ring, bit 30 the collider's container (+134h; else *a1), bits 16-23 flags out, 0-11 count
    unsigned w1;                             // in the ring: its position (a header word c2c | c30 << 16, then the triangles); else c2c | c30 << 16
} QCEnt;
#define QC_MEMO    16
typedef struct QCMemo { unsigned model, step, fp, fin, iid, epoch, re[12]; } QCMemo;
typedef struct QCS { unsigned long long hit, miss, store, big, race, verify, bad, bypass, expired, rfail, young, busy, ifull, local_hit; struct QCS* next; unsigned tick; unsigned* buf; QCMemo* memo; } QCS;   // per thread, own cache lines
static int g_qc_local;                      // opt-in PXPAR_QLOCAL=1; private empty answers only
static __declspec(thread) QCEnt t_qc_empty[64]; // no ring pointers or shared entry lifetimes
typedef char (__fastcall *resize_fn)(void* cont, void* edx, unsigned needed);   // Container::Resize: room for `needed` more entries
static int g_qc_mode;                        // 0 off, 1 on, 2 check every hit
static volatile LONG g_qc_off;               // set by a verification mismatch
static QCEnt* g_qc; static unsigned* g_qc_arena; static volatile LONG g_qc_head;
static QIRec* g_qi; static volatile LONG g_qi_lock, g_qi_count, g_qi_epoch, g_qi_resets;
static volatile LONG g_qc_floor;             // entries stamped before this step are invalid
static LONGLONG g_qc_last_qpc; static int g_qc_last_en = -1;
static resize_fn g_qc_resize;
static QCS* volatile g_qcs_list;
static __declspec(thread) QCS* t_qcs;

static QCS* qcs_get(void)
{
    if (!t_qcs) {
        QCS* t = (QCS*)_aligned_malloc((sizeof(QCS)+63)&~63u, 64);
        if(!t)return NULL;
        memset(t, 0, sizeof(QCS)); t->buf = (unsigned*)malloc(sizeof(unsigned) * QC_MAXRES);
        t->memo = (QCMemo*)_aligned_malloc(sizeof(QCMemo) * QC_MEMO, 64);
        if(!t->buf || !t->memo){free(t->buf);_aligned_free(t->memo);_aligned_free(t);return NULL;}
        memset(t->memo, 0, sizeof(QCMemo) * QC_MEMO);
        for (;;) { QCS* h = g_qcs_list; t->next = h; if (_InterlockedCompareExchangePointer((void* volatile*)&g_qcs_list, t, h) == h) break; }
        t_qcs = t;
    }
    return t_qcs;
}

static unsigned qc_mix(unsigned h, unsigned v) { h ^= v; h *= 0x85EBCA77u; return h ^ (h >> 13); }
static unsigned qc_fin(unsigned h) { h ^= h >> 16; h *= 0x85EBCA6Bu; h ^= h >> 13; h *= 0xC2B2AE35u; return h ^ (h >> 16); }   // final avalanche (grid-aligned centres)

// Called at every fluid step: a pause (level load) or a switch to Off retires all entries; a filling intern table starts over
// (a new epoch: entries of the old one can no longer match).
static void qc_step(int en)
{
    if (!g_qc) return;
    LARGE_INTEGER n; QueryPerformanceCounter(&n);
    if (en != g_qc_last_en || (double)(n.QuadPart - g_qc_last_qpc) > 200000.0 * g_freq_us) _InterlockedExchange(&g_qc_floor, g_stepid);
    g_qc_last_qpc = n.QuadPart; g_qc_last_en = en;
    if (g_qi_count > QI_N / 2) {
        while (_InterlockedCompareExchange(&g_qi_lock, 1, 0)) _mm_pause();
        g_qi_epoch++; g_qi_count = 0; g_qi_resets++;
        _InterlockedExchange(&g_qi_lock, 0);
    }
}

// The identity of (mesh, fingerprint, flags, extents + rotation); 0 when the table has no room nearby.
static unsigned qi_get(unsigned model, unsigned fp, unsigned fin, const unsigned* re)
{
    unsigned h = qc_mix(qc_mix(qc_mix(0x9E3779B1u, model), fp), fin);
    for (int i = 0; i < 12; ++i) h = qc_mix(h, re[i]);
    h = qc_fin(h);
    for (int p = 0; p < 16; ++p) {
        unsigned idx = (h + p) & (QI_N - 1); QIRec* r = &g_qi[idx];
        unsigned want = (unsigned)g_qi_epoch * QI_N + idx + 1;
        unsigned id = (unsigned)r->id; _ReadBarrier();
        if (id == want) {
            if (r->model == model && r->fp == fp && r->fin == fin && !memcmp(r->re, re, 48)) return id;
            continue;
        }
        while (_InterlockedCompareExchange(&g_qi_lock, 1, 0)) _mm_pause();      // a free slot (or one of an old epoch): claim it
        want = (unsigned)g_qi_epoch * QI_N + idx + 1;
        unsigned got = 0;
        if ((unsigned)r->id != want) {
            r->model = model; r->fp = fp; r->fin = fin; memcpy(r->re, re, 48);
            _WriteBarrier(); r->id = (LONG)want; g_qi_count++; got = want;
        } else if (r->model == model && r->fp == fp && r->fin == fin && !memcmp(r->re, re, 48)) got = want;   // another thread just added it
        _InterlockedExchange(&g_qi_lock, 0);
        if (got) return got;
    }
    return 0;
}

static int __fastcall hook_qc(void* self, void* edx, void* a1, const float* obb, void* model, void* a4, void* a5)
{
    unsigned char* s = (unsigned char*)self; unsigned char* m = (unsigned char*)model;
    if ((unsigned char*)_ReturnAddress() != g_qret || a4 || a5 || g_qc_off || !g_ctl->enabled || !m || !a1) return g_origq(self, edx, a1, obb, model, a4, a5);
    unsigned flags_in = *(unsigned*)(s + 4); unsigned char* im = *(unsigned char**)(m + 4);
    QCS* st = qcs_get();
    if(!st)return g_origq(self, edx, a1, obb, model, a4, a5);
    if ((flags_in & 3) || !im || (flags_in & 0xFF000000u)) { st->bypass++; return g_origq(self, edx, a1, obb, model, a4, a5); }
    unsigned key[15]; memcpy(key, obb, 60);
    // the contact bits 4/8 a previous query left are not part of the key: the cache's-container path clears them first, and in the
    // collider's-container path a stale contact bit only picks which of two empty containers an empty result is reported in
    unsigned fin = (flags_in & ~0xCu) | ((unsigned)s[0x130] << 24);
    // the set comes from (mesh, flags, centre), so its first read (usually from memory) overlaps the identity work below;
    // the entry still compares the full identity
    unsigned h = qc_fin(qc_mix(qc_mix(qc_mix(qc_mix(qc_mix(0x9E3779B1u, (unsigned)(size_t)m), fin), key[0]), key[1]), key[2]));
    QCEnt* set = g_qc + QC_WAYS * (h & (QC_SETS - 1));
    if(!g_qc_local){_mm_prefetch((const char*)set, _MM_HINT_T0); _mm_prefetch((const char*)set + 64, _MM_HINT_T0);}
    unsigned step = (unsigned)g_stepid, floor_ = (unsigned)g_qc_floor, maxage = QC_MAXAGE - (h >> 26);   // 64..128 steps: spread the refreshes
    // per thread and step, a mesh's fingerprint and its last interned identity (a mesh cannot change while the scene simulates)
    QCMemo* mo = &st->memo[((unsigned)(size_t)m >> 4) & (QC_MEMO - 1)];
    unsigned fp, iid;
    if (mo->model == (unsigned)(size_t)m && mo->step == step) fp = mo->fp;
    else {
        fp = 0x811C9DC5u;
        fp = qc_mix(fp, (unsigned)(size_t)im); fp = qc_mix(fp, *(unsigned*)(m + 8)); fp = qc_mix(fp, *(unsigned*)(m + 0xC)); fp = qc_mix(fp, *(unsigned*)(m + 0x10));
        fp = qc_mix(fp, *(unsigned*)(im + 8)); fp = qc_mix(fp, *(unsigned*)(im + 0x10)); fp = qc_mix(fp, *(unsigned*)(im + 0x14));
        { const unsigned* tri = *(const unsigned**)(im + 0x10); const unsigned* vtx = *(const unsigned**)(im + 0x14);   // and a sample of the content
          if (tri && vtx && *(unsigned*)(im + 8)) for (int i = 0; i < 3; ++i) { fp = qc_mix(fp, tri[i]); fp = qc_mix(fp, vtx[i]); } }
        mo->model = (unsigned)(size_t)m; mo->step = step; mo->fp = fp; mo->iid = 0;
    }
    if (mo->iid && mo->fin == fin && mo->epoch == (unsigned)g_qi_epoch && !memcmp(mo->re, key + 3, 48)) iid = mo->iid;
    else {
        unsigned ep = (unsigned)g_qi_epoch;
        iid = qi_get((unsigned)(size_t)m, fp, fin, key + 3);
        if (!iid) { st->ifull++; return g_origq(self, edx, a1, obb, model, a4, a5); }
        mo->iid = iid; mo->fin = fin; mo->epoch = ep; memcpy(mo->re, key + 3, 48);
    }
    for (int w = g_qc_local ? -1 : 0; w < QC_WAYS; ++w) {
        if(g_qc_local && w==0){_mm_prefetch((const char*)set, _MM_HINT_T0);_mm_prefetch((const char*)set+64, _MM_HINT_T0);}
        QCEnt* e = w<0 ? &t_qc_empty[h&63] : set + w;
        LONG s1 = e->seq; _ReadBarrier();
        if ((s1 & 1) || !s1 || e->iid != iid || e->c[0] != key[0] || e->c[1] != key[1] || e->c[2] != key[2]) continue;
        unsigned stamp = e->stamp, w0 = e->w0, w1 = e->w1;
        _ReadBarrier();
        if (e->seq != s1 || step - stamp > maxage || (int)(stamp - floor_) < 0) { if(w<0)continue;st->expired++; break; }
        unsigned n = w0 & 0xFFF, own = (w0 >> 30) & 1, ring = w0 >> 31, fo = (flags_in & ~0xFFu) | ((w0 >> 16) & 0xFF);
        unsigned ctr = ring ? g_qc_arena[w1 & (QC_ARENA - 1)] : w1, apos = w1 + 1;
        unsigned char* cont = own ? s + 0x134 : *(unsigned char**)a1;
        if (!cont) break;
        int verify = g_qc_mode == 2 || ++st->tick % 64 == 0;
        unsigned* dst;
        if (verify) dst = st->buf;
        else {
            *(unsigned*)(cont + 4) = 0;
            if (*(unsigned*)cont < n && !g_qc_resize(cont, NULL, n)) { st->rfail++; break; }
            dst = *(unsigned**)(cont + 8);
        }
        for (unsigned i = 0; i < n; ++i) dst[i] = g_qc_arena[(apos + i) & (QC_ARENA - 1)];
        _ReadBarrier();
        if (e->seq != s1 || (ring && (unsigned)(g_qc_head - w1) > QC_ARENA)) { st->race++; break; }   // overwritten meanwhile: recompute
        if(w<0)st->local_hit++;
        if (verify) {
            int r = g_origq(self, edx, a1, obb, model, a4, a5);
            unsigned char* c2 = *(unsigned char**)(s + 0x10);
            int same = c2 && *(unsigned*)(c2 + 4) == n && (!n || (c2 == cont && !memcmp(*(unsigned**)(c2 + 8), dst, 4 * n)))
                       && (*(unsigned*)(s + 4) & ~0xCu) == (fo & ~0xCu) && *(unsigned*)(s + 0x2C) == (ctr & 0xFFFF) && *(unsigned*)(s + 0x30) == ctr >> 16
                       && (char)r == 1;
            st->verify++;
            if (!same) {
                st->bad++;
                if (g_qc_mode != 2 && !_InterlockedExchange(&g_qc_off, 1))
                    logf_("par: QCACHE: a cached tree-query result differed from the original (%u vs %u triangles) - cache switched OFF for this session", n, c2 ? *(unsigned*)(c2 + 4) : 0);
            }
            return r;
        }
        if(g_qc_local && !n){QCEnt* l=&t_qc_empty[h&63];l->stamp=stamp;l->iid=iid;memcpy(l->c,key,12);l->w0=w0;l->w1=w1;l->seq=2;}
        *(unsigned*)(cont + 4) = n;
        *(unsigned*)(s + 4) = fo; *(void**)(s + 8) = m; *(void**)(s + 0xC) = im; *(void**)(s + 0x10) = cont;
        *(unsigned*)(s + 0x2C) = ctr & 0xFFFF; *(unsigned*)(s + 0x30) = ctr >> 16;
        st->hit++;
        return 1;                                                            // the query's only return value on these paths (al = 1)
    }
    int r = g_origq(self, edx, a1, obb, model, a4, a5);
    st->miss++;
    unsigned char* cont = *(unsigned char**)(s + 0x10);
    unsigned own = cont == s + 0x134 ? 1 : cont == *(unsigned char**)a1 ? 0 : 2;
    unsigned n = cont ? *(unsigned*)(cont + 4) : 0, fo = *(unsigned*)(s + 4), c2c = *(unsigned*)(s + 0x2C), c30 = *(unsigned*)(s + 0x30);
    if (own > 1 || n > QC_MAXRES || c2c > 0xFFFF || c30 > 0xFFFF || (fo & ~0xFFu) != (flags_in & ~0xFFu) || (char)r != 1) { st->big++; return r; }
    if(g_qc_local && !n){QCEnt* l=&t_qc_empty[h&63];l->stamp=step;l->iid=iid;memcpy(l->c,key,12);l->w0=(own<<30)|((fo&0xFF)<<16);l->w1=c2c|(c30<<16);l->seq=2;}
    QCEnt* e = NULL; unsigned worst = 0;                                 // victim: a free or expired way, else the oldest
    for (int w = 0; w < QC_WAYS; ++w) {
        QCEnt* c = set + w; unsigned age = c->seq ? step - c->stamp : 0xFFFFFFFFu;
        if (c->seq && (int)(c->stamp - floor_) < 0) age = 0xFFFFFFFEu;
        if (!e || age > worst) { e = c; worst = age; }
    }
    LONG s0 = e->seq;
    if (s0 && worst <= QC_MAXAGE / 2) st->young++;
    if ((s0 & 1) || _InterlockedCompareExchange(&e->seq, s0 + 1, s0) != s0) { st->busy++; return r; }
    unsigned ctr = c2c | (c30 << 16), w0 = n | (own << 30) | ((fo & 0xFF) << 16), w1 = ctr;
    if (n) {
        unsigned apos = (unsigned)_InterlockedExchangeAdd(&g_qc_head, (LONG)(n + 1));
        const unsigned* src = *(const unsigned**)(cont + 8);
        g_qc_arena[apos & (QC_ARENA - 1)] = ctr;
        for (unsigned i = 0; i < n; ++i) g_qc_arena[(apos + 1 + i) & (QC_ARENA - 1)] = src[i];
        w0 |= 0x80000000u; w1 = apos;
    }
    e->stamp = step; e->iid = iid; e->c[0] = key[0]; e->c[1] = key[1]; e->c[2] = key[2]; e->w0 = w0; e->w1 = w1;
    _WriteBarrier();
    e->seq = s0 + 2 == 0 ? 2 : s0 + 2;
    st->store++;
    return r;
}

static void qcreport(void)
{
    if (!g_qc) return;
    if(g_qc_local){unsigned long long local=0;for(QCS* t=g_qcs_list;t;t=t->next)local+=t->local_hit;logf_("par: QLOCAL empty-answer hits %llu (64 private entries per thread; original expiry and native verification)",local);}
    unsigned long long hit = 0, miss = 0, store = 0, big = 0, race = 0, verify = 0, bad = 0, bypass = 0, expired = 0, rfail = 0, young = 0, busy = 0, ifull = 0;
    for (QCS* t = g_qcs_list; t; t = t->next) { hit += t->hit; miss += t->miss; store += t->store; big += t->big; race += t->race; verify += t->verify; bad += t->bad; bypass += t->bypass;
                                               expired += t->expired; rfail += t->rfail; young += t->young; busy += t->busy; ifull += t->ifull; }
    unsigned long long all = hit + miss + verify + ifull;
    if (!all) return;
    logf_("par: QCACHE %s: %llu queries, hits %.1f%%, re-run checks %llu (mismatches %llu), misses %.1f%% (stored %llu, not cacheable %llu, raced %llu, expired %llu, no room %llu, evicted young %llu, slot busy %llu), "
          "box parts %ld interned (%ld restarts, %llu queries found no room), bypassed %llu",
          g_qc_off ? "OFF after a mismatch" : g_qc_mode == 2 ? "check mode" : "on", all, 100.0 * hit / all, verify, bad, 100.0 * (miss + ifull) / all, store, big, race, expired, rfail, young, busy,
          g_qi_count, g_qi_resets, ifull, bypass);
}

// ------------------------------------------------------------------------------------------------ the hook
static Task*  g_tasks;  static unsigned g_tasks_cap;
static Clone* g_clones; static unsigned g_clones_cap;
static double*   g_own_cost; static unsigned* g_ks; static double* g_pred_pkt; static unsigned g_pk_cap;
typedef struct LargeShapePlan { unsigned nodes,reason; } LargeShapePlan;
static LargeShapePlan* g_large_plan;static unsigned g_large_plan_cap;
static ParPacketArena g_large_arena;
__declspec(align(8)) static volatile LONG64 g_large_packets,g_large_tasks,g_large_guard[5];
static volatile LONG g_large_max_shapes;
static void large_split_guard(void* owner,unsigned nodes,unsigned pieces,unsigned reason) {
    if(reason<5)InterlockedIncrement64(&g_large_guard[reason]);
    par_call_end(par_call_begin(),PCALL_PACKET_SPLIT_GUARD,owner,nodes,pieces,reason);
}
static void large_split_report(void) {
    if(!g_mafia_split_core)return;
    logf_("par/mafia/split: complex packets %I64d, split tasks %I64d, max shapes %ld, scratch %u bytes; guards shape-limit %I64d, links %I64d, memory %I64d, index %I64d",
          InterlockedCompareExchange64(&g_large_packets,0,0),InterlockedCompareExchange64(&g_large_tasks,0,0),
          InterlockedCompareExchange(&g_large_max_shapes,0,0),g_large_arena.capacity*16,
          InterlockedCompareExchange64(&g_large_guard[PAR_CLONE_LIMIT],0,0),InterlockedCompareExchange64(&g_large_guard[PAR_CLONE_LINKS],0,0),
          InterlockedCompareExchange64(&g_large_guard[PAR_CLONE_MEMORY],0,0),InterlockedCompareExchange64(&g_large_guard[PAR_CLONE_INDEX],0,0));
}

static int cmp_task(const void* a, const void* b)
{
    double x = ((const Task*)a)->pred, y = ((const Task*)b)->pred;
    return x < y ? 1 : x > y ? -1 : 0;
}

// Make a clone of packet `pkt` covering particles [first+off, first+off+len) of the packet; 0 if its shape list is too long.
static int make_clone(Clone* c, unsigned char* pkt, unsigned first, unsigned off, unsigned len)
{
    unsigned char* head = pkt + PKT_LIST;
    memcpy(c->obj, pkt, 0x44);
    unsigned char* cell = *(unsigned char**)(pkt + PKT_CELL);
    memcpy(c->cell, cell, 10);
    *(unsigned short*)(c->cell + 6) = (unsigned short)len;
    *(unsigned short*)(c->cell + 8) = (unsigned short)(first + off);
    *(void**)(c->obj + PKT_CELL) = c->cell;
    unsigned char* chead = c->obj + PKT_LIST;
    unsigned char* prev = chead; int k = 0;
    for (unsigned char* nd = *(unsigned char**)(head + 4); nd != head; nd = *(unsigned char**)(nd + 4)) {
        if (k >= MAX_SHAPES) return 0;
        memcpy(c->node[k], nd, 16);
        *(void**)(c->node[k] + 0) = prev;
        if (prev == chead) *(void**)(chead + 4) = c->node[k]; else *(void**)(prev + 4) = c->node[k];
        prev = c->node[k]; ++k;
    }
    *(void**)(prev + 4) = chead;                          // last.next = head   (or head.next = head if the list is empty)
    *(void**)(chead + 0) = prev;                          // head.prev = last
    return 1;
}

static int list_len(unsigned char* pkt)
{
    unsigned char* head = pkt + PKT_LIST; int k = 0;
    for (unsigned char* nd = *(unsigned char**)(head + 4); nd != head && k < 1000; nd = *(unsigned char**)(nd + 4)) ++k;
    return k;
}

volatile LONG g_par_packets_seen;                                       // fluid packets (up to 300 particles each) of every call, in every mode (par_metro_take.c)
static void __fastcall hook_ce60_impl(void* self, void* edx, void* a1, void* a2, void* a3, void* a4, void* a5, void** pkts, unsigned count, float dt)
{
    ParCtl* ctl = g_ctl; ctl->heartbeat++;                             // live settings from UnhobbleX.exe
    _InterlockedExchangeAdd(&g_par_packets_seen, (LONG)count);
    g_dbg_wait_us = g_dbg_tasks = g_dbg_woke = g_dbg_lat_us = g_dbg_log_us = 0;
    if (g_skip) return;
    _InterlockedIncrement(&g_stepid);
    qc_step(ctl->enabled);
    g_min_us = ctl->min_us < 0 ? 0 : ctl->min_us; g_target_floor_us = ctl->target_us < 10 ? 10 : ctl->target_us;
    g_split_min = ctl->split_min < 2 ? 2 : (unsigned)ctl->split_min; g_max_k = ctl->max_k < 1 ? 1 : (unsigned)ctl->max_k; g_stats = ctl->log_stats;
    int en = ctl->enabled;                                             // read once: the UI may flip it while this step runs
    int want = en ? ctl->threads : 1; if (want > MAX_WORKERS + 1) want = MAX_WORKERS + 1; if (want < 1) want = 1;
    if (count == 0 || want <= 1) {
        LARGE_INTEGER s0, s1; QueryPerformanceCounter(&s0);
        timed_original(self, edx, a1, a2, a3, a4, a5, pkts, count, dt); _InterlockedIncrement(&g_calls_ser);
        QueryPerformanceCounter(&s1);
        if (g_bench_on) par_bench_original(0, 0, (double)(s1.QuadPart - s0.QuadPart) / g_freq_us);
        if (count) par_ctl_push(en ? PC_FLAG_SMALL : PC_FLAG_OFF, (double)(s1.QuadPart - s0.QuadPart) / g_freq_us / 1000.0);
        return;
    }
    if (_InterlockedCompareExchange(&g_busy, 1, 0) != 0) {         // pool in use by another scene's thread: stay serial
        _InterlockedIncrement(&g_calls_busy); ctl->calls_busy++;
        LARGE_INTEGER bs, be; if (g_bench_on) QueryPerformanceCounter(&bs);
        timed_original(self, edx, a1, a2, a3, a4, a5, pkts, count, dt);
        if (g_bench_on) { QueryPerformanceCounter(&be); par_bench_original(0, 2, (double)(be.QuadPart - bs.QuadPart) / g_freq_us); }
        return;
    }
    LARGE_INTEGER t0, t1; QueryPerformanceCounter(&t0);
    unsigned callno = g_callno;

    // ---- per-packet prediction (from the previous step's measured cost of the same cell)
    if (g_pk_cap < count) {
        free(g_own_cost); free(g_ks); free(g_pred_pkt);
        g_pk_cap = count + count / 2 + 64;
        g_own_cost = (double*)malloc(sizeof(double) * g_pk_cap); g_ks = (unsigned*)malloc(sizeof(unsigned) * g_pk_cap); g_pred_pkt = (double*)malloc(sizeof(double) * g_pk_cap);
    }
    unsigned total = 0; double total_pred = 0;
    for (unsigned i = 0; i < count; ++i) {
        unsigned char* pk = (unsigned char*)pkts[i];
        unsigned char* cell = *(unsigned char**)(pk + PKT_CELL);
        unsigned n = cell ? *(unsigned short*)(cell + 6) : 0;
        double p = 0;
        if (n) {
            PredEnt* e = pred_lookup(self, *(short*)cell, *(short*)(cell + 2), *(short*)(cell + 4), 0);
            if (e && callno - e->stamp <= 40) {
                double r = (n + 2.0) / (e->n + 2.0); if (r < 0.5) r = 0.5; if (r > 2.0) r = 2.0;
                p = e->us * r;
            } else p = g_avg_us_per_particle * n + 1.0;
        }
        g_pred_pkt[i] = p; total += n; total_pred += p;
    }
    if (total_pred < g_min_us) {                                       // too small to be worth waking the pool
        _InterlockedExchange(&g_busy, 0);
        LARGE_INTEGER s0, s1; QueryPerformanceCounter(&s0);
        timed_original(self, edx, a1, a2, a3, a4, a5, pkts, count, dt); _InterlockedIncrement(&g_calls_ser);
        QueryPerformanceCounter(&s1);                                  // learn from serial calls too, so a secretly heavy one gets parallelised next time
        double us_ser = (double)(s1.QuadPart - s0.QuadPart) / g_freq_us;
        if (g_bench_on) par_bench_original(0, 1, us_ser);
        par_ctl_push(PC_FLAG_SMALL, us_ser / 1000.0);
        if (total) g_avg_us_per_particle = 0.8 * g_avg_us_per_particle + 0.2 * (us_ser / total);
        return;
    }
    ensure_pool(want - 1);
    int nth = want;

    // ---- split plan: tasks should not be longer than ~1/2 of a thread's fair share
    double target = total_pred / (nth * 2.0); if (target < g_target_floor_us) target = g_target_floor_us;
    if (g_fix_target_us > 0) target = g_fix_target_us;
    unsigned nsplit_clones = 0, extra = 0;
    for (int iter = 0; ; ++iter) {
        nsplit_clones = 0; extra = 0;
        for (unsigned i = 0; i < count; ++i) {
            unsigned char* cell = *(unsigned char**)((unsigned char*)pkts[i] + PKT_CELL);
            unsigned n = cell ? *(unsigned short*)(cell + 6) : 0, k = 1;
            if (n >= 2) {
                k = (unsigned)ceil(g_pred_pkt[i] / target);
                if (n > g_split_min) { unsigned kc = (n + CHUNK - 1) / CHUNK; if (kc > k) k = kc; }
                if (k > n) k = n; if (k > g_max_k && n <= g_split_min) k = g_max_k; if (k < 1) k = 1;
            }
            g_ks[i] = k; if (k > 1) { nsplit_clones += k; extra += k - 1; }
        }
        if (nsplit_clones <= g_max_clones) break;
        target *= 1.5;
    }
    unsigned maxtasks = count + extra + 8;
    if (g_tasks_cap < maxtasks) { free(g_tasks); g_tasks = (Task*)malloc(sizeof(Task) * maxtasks); g_tasks_cap = maxtasks; }
    if (g_clones_cap < nsplit_clones + 8) { _aligned_free(g_clones); g_clones_cap = nsplit_clones + 64; g_clones = (Clone*)_aligned_malloc(sizeof(Clone) * g_clones_cap, 16); }

    // Reserve before constructing tasks: arena growth would invalidate earlier
    // list pointers. The previous job has joined before scratch can be reused.
    int large_mode=g_mafia_split_core && ctl->game==PC_GAME_MAFIA && ctl->effects_mode==1;
    if(large_mode && count>g_large_plan_cap) {
        unsigned capacity=count+count/2+64;
        LargeShapePlan* plan=(LargeShapePlan*)malloc((size_t)capacity*sizeof(*plan));
        if(plan){free(g_large_plan);g_large_plan=plan;g_large_plan_cap=capacity;}
        else {large_split_guard(self,0,nsplit_clones,PAR_CLONE_MEMORY);large_mode=0;}
    }
    if(large_mode) {
        unsigned wanted=0;
        for(unsigned i=0;i<count;++i) {
            LargeShapePlan* plan=&g_large_plan[i];plan->nodes=plan->reason=0;
            if(g_ks[i]<=1)continue;
            plan->reason=par_packet_count_shapes((unsigned char*)pkts[i],&plan->nodes);
            if(!plan->reason && plan->nodes>MAX_SHAPES) {
                unsigned need=plan->nodes*g_ks[i];
                wanted=need>PAR_CLONE_ARENA_NODES-wanted?PAR_CLONE_ARENA_NODES:wanted+need;
            }
        }
        // A failed growth still leaves the old capacity available.
        par_packet_arena_reserve(&g_large_arena,wanted);
    }
    unsigned nt = 0, ncl = 0;
    for (unsigned i = 0; i < count; ++i) {
        unsigned char* pk = (unsigned char*)pkts[i];
        unsigned char* cell = *(unsigned char**)(pk + PKT_CELL);
        unsigned n = cell ? *(unsigned short*)(cell + 6) : 0, first = cell ? *(unsigned short*)(cell + 8) : 0, k = g_ks[i];
        if (n == 0) continue;
        g_own_cost[i] = 0;
        if (k > 1) {
            unsigned shapes=large_mode?g_large_plan[i].nodes:0;
            unsigned reason=large_mode?g_large_plan[i].reason:0;
            unsigned arena_save=g_large_arena.used;unsigned char* external=NULL;
            if(large_mode && !reason && shapes>MAX_SHAPES) {
                external=par_packet_arena_take(&g_large_arena,shapes*k);
                if(!external)reason=PAR_CLONE_MEMORY;
            }
            if(reason){large_split_guard(self,shapes,k,reason);k=1;}
            if(k>1) {
            unsigned save = nt, savecl = ncl; int ok = 1, off = 0;
            for (unsigned q = 0; q < k; ++q) {
                unsigned len = n / k + (q < n % k ? 1 : 0);
                Clone* c = &g_clones[ncl];
                if(external) {
                    reason=par_packet_clone(c->obj,c->cell,pk,first,(unsigned)off,len,external+(size_t)q*shapes*16,shapes);
                    if(reason){ok=0;break;}
                } else if (!make_clone(c, pk, first, (unsigned)off, len)) { ok = 0; break; }
                Task* t = &g_tasks[nt++]; t->pkt = c->obj; t->pred = g_pred_pkt[i] / k; t->dt = 0; t->n = len; t->pn = n; t->owner = i; t->k = k; ++ncl;
                off += len;
            }
            if (!ok) { nt = save; ncl = savecl;g_large_arena.used=arena_save;if(external)large_split_guard(self,shapes,k,reason);k = 1; }
            else if(external) {
                InterlockedIncrement64(&g_large_packets);InterlockedExchangeAdd64(&g_large_tasks,k);
                LONG old=InterlockedCompareExchange(&g_large_max_shapes,0,0);
                while(shapes>(unsigned)old){LONG seen=InterlockedCompareExchange(&g_large_max_shapes,(LONG)shapes,old);if(seen==old)break;old=seen;}
                par_call_end(par_call_begin(),PCALL_PACKET_SPLIT,self,n,k,shapes);
            }
            }
        }
        if (k == 1) { Task* t = &g_tasks[nt++]; t->pkt = pk; t->pred = g_pred_pkt[i]; t->dt = 0; t->n = n; t->pn = n; t->owner = i; t->k = 1; }
    }
    qsort(g_tasks, nt, sizeof(Task), cmp_task);              // heaviest (predicted) first

    Job j; j.self = self; j.a1 = a1; j.a2 = a2; j.a3 = a3; j.a4 = a4; j.a5 = a5; j.dt = dt;
    j.query_epoch=t_mq_epoch;
    j.tasks = g_tasks; j.ntasks = nt;
    j.next = 0; memset(j.busy, 0, sizeof(j.busy));
    { unsigned short cw; __asm { fnstcw cw } j.cw = cw; j.csr = _mm_getcsr(); }
    g_job = &j;
    int wake = (int)nt - 1; if (wake > want - 1) wake = want - 1; if (wake > g_nw) wake = g_nw;
    { LARGE_INTEGER tw; QueryPerformanceCounter(&tw); j.t_wake = tw.QuadPart; }
    for (int i = 0; i < wake; ++i) SetEvent(g_w[i].go);
    run_tasks(&j, self, 0);
    LARGE_INTEGER tj0; QueryPerformanceCounter(&tj0);
    if (wake > 0) {
        HANDLE h[MAX_WORKERS];
        for (int i = 0; i < wake; ++i) h[i] = g_w[i].done;
        WaitForMultipleObjects((DWORD)wake, h, TRUE, INFINITE);
    }
    QueryPerformanceCounter(&t1);
    g_dbg_wait_us = (unsigned)((t1.QuadPart - tj0.QuadPart) / g_freq_us); g_dbg_tasks = nt; g_dbg_woke = (unsigned)wake;
    { LONGLONG ml = 0; for (int i = 0; i < wake; ++i) if (g_w[i].lat > ml) ml = g_w[i].lat; g_dbg_lat_us = (unsigned)(ml / g_freq_us); }

    // ---- learn: per-packet cost of this step
    double sum_us = 0, slow_us = 0; unsigned slow_i = 0;
    for (unsigned q = 0; q < nt; ++q) {
        double us = (double)g_tasks[q].dt / g_freq_us;
        g_own_cost[g_tasks[q].owner] += us; sum_us += us;
        if (us > slow_us) { slow_us = us; slow_i = q; }
        if (g_stats) bucket_add(g_tasks[q].n, us);
    }
    for (unsigned i = 0; i < count; ++i) {
        unsigned char* cell = *(unsigned char**)((unsigned char*)pkts[i] + PKT_CELL);
        unsigned n = cell ? *(unsigned short*)(cell + 6) : 0;
        if (!n) continue;
        PredEnt* e = pred_lookup(self, *(short*)cell, *(short*)(cell + 2), *(short*)(cell + 4), 1);
        e->n = (unsigned short)n; e->us = (float)g_own_cost[i]; e->stamp = callno;
    }
    g_task_us += sum_us;
    if (g_bench_on) par_bench_phase(5, nt, wake, (double)(t1.QuadPart - t0.QuadPart) / g_freq_us, sum_us, g_dbg_wait_us, slow_us);
    if (total) g_avg_us_per_particle = 0.9 * g_avg_us_per_particle + 0.1 * (sum_us / total);
    ++g_callno;

    g_t_par += t1.QuadPart - t0.QuadPart;
    LONG nc = _InterlockedIncrement(&g_calls_par);
    {
        double wall_ms = (double)(t1.QuadPart - t0.QuadPart) / g_freq_us / 1000.0, mxb = 0;
        for (int q = 0; q <= g_nw; ++q) { double b = (double)j.busy[q] / g_freq_us / 1000.0; if (b > mxb) mxb = b; }
        par_ctl_push(PC_FLAG_PAR, wall_ms);
        par_ctl_last_parallel(count, total, nt, wake, wall_ms, sum_us / 1000.0, mxb, total_pred / 1000.0, nth);
    }
    LARGE_INTEGER tlog0; QueryPerformanceCounter(&tlog0);
    if (!g_stats && nc % 3000 == 0) qcreport();                       // the cache's own line also without stats (Last Light never unloads the loader)
    if (g_stats && nc % 100 == 0) {
        LARGE_INTEGER f; QueryPerformanceFrequency(&f);
        double tot = 0, mx = 0; for (int q = 0; q <= g_nw; ++q) { double b = 1000.0 * (double)j.busy[q] / (double)f.QuadPart; tot += b; if (b > mx) mx = b; }
        double wall = 1000.0 * (double)(t1.QuadPart - t0.QuadPart) / (double)f.QuadPart;
        Task* st = &g_tasks[slow_i];
        logf_("par: %ld calls, avg %.3f ms | last: %u packets, %u particles, pred %.2f ms -> %u tasks, woke %d | wall %.2f, busy sum %.2f, max thread %.2f, eff %.0f%% | slowest task %.2f ms (n=%u of packet n=%u, k=%u, pred %.2f, shapes %d)",
              nc, 1000.0 * (double)g_t_par / (double)f.QuadPart / nc, count, total, total_pred / 1000.0, nt, wake, wall, tot, mx, 100.0 * tot / (wall * nth),
              slow_us / 1000.0, st->n, st->pn, st->k, st->pred / 1000.0, list_len((unsigned char*)pkts[st->owner]));
        if (nc % 300 == 0) { qreport(); qcreport(); par_283_tri_report(); }
        if (nc % 300 == 0) {
            char line[512]; int o = 0;
            static const char* nm[NB] = { "1", "2", "3-4", "5-8", "9-16", "17-64", "65-300", ">300" };
            for (int b = 0; b < NB; ++b)
                if (g_bk[b].cnt) o += snprintf(line + o, sizeof(line) - o, " [%s: %lu tasks avg %.0f max %.0f us, %lu>1ms]", nm[b], g_bk[b].cnt, g_bk[b].sum_us / g_bk[b].cnt, g_bk[b].max_us, g_bk[b].over1ms);
            logf_("par: task cost by particles/task (last 300 calls):%s", line);
            memset(g_bk, 0, sizeof(g_bk));
        }
    }
    { LARGE_INTEGER tlog1; QueryPerformanceCounter(&tlog1); g_dbg_log_us = (unsigned)((tlog1.QuadPart - tlog0.QuadPart) / g_freq_us); }
    if(large_mode) {static DWORD last;DWORD now=GetTickCount();if(now-last>=3000 && InterlockedCompareExchange64(&g_large_packets,0,0)){last=now;large_split_report();}}
    _InterlockedExchange(&g_busy, 0);
}

// Entry point patched into the core: optional event trace around the real work (see par_ctl.h)
static void __fastcall traced_ce60(void* self, void* edx, void* a1, void* a2, void* a3, void* a4, void* a5, void** pkts, unsigned count, float dt)
{
    if (!g_trace_on) { hook_ce60_impl(self, edx, a1, a2, a3, a4, a5, pkts, count, dt); return; }
    unsigned particles = 0;
    for (unsigned i = 0; i < count; ++i) { unsigned char* cell = *(unsigned char**)((unsigned char*)pkts[i] + PKT_CELL); if (cell) particles += *(unsigned short*)(cell + 6); }
    par_trace(TR_STEP_BEGIN, count, particles);
    LARGE_INTEGER s0, s1; QueryPerformanceCounter(&s0);
    hook_ce60_impl(self, edx, a1, a2, a3, a4, a5, pkts, count, dt);
    QueryPerformanceCounter(&s1);
    par_trace(TR_STEP_END, (unsigned)((s1.QuadPart - s0.QuadPart) / g_freq_us), (unsigned)g_ctl->enabled);
    par_trace3(TR_STEP_INFO, g_dbg_wait_us, (g_dbg_tasks << 16) | (g_dbg_woke & 0xFFFF), ((g_dbg_lat_us > 65535 ? 65535 : g_dbg_lat_us) << 16) | (g_dbg_log_us > 65535 ? 65535 : g_dbg_log_us));
}

static void __fastcall hook_ce60(void* self,void* edx,void* a1,void* a2,void* a3,void* a4,void* a5,void** pkts,unsigned count,float dt) {
    uint64_t previous=t_mq_epoch;
    if(g_mq_mode && g_ctl->enabled && g_ctl->effects_mode==1)t_mq_epoch=(uint64_t)InterlockedIncrement64(&g_mq_epoch_counter);
    LONGLONG start=par_call_begin();
    __try {traced_ce60(self,edx,a1,a2,a3,a4,a5,pkts,count,dt);}
    __finally {t_mq_epoch=previous;}
    par_call_end(start,PCALL_DISPATCH,self,count,0,0);
}

static int env_int(const char* name, int def)
{
    char b[32]; DWORD n = GetEnvironmentVariableA(name, b, sizeof(b));
    return (n > 0 && n < sizeof(b)) ? atoi(b) : def;
}

void par_report(void)
{
    mafia_query_report();
    large_split_report();
    extern void mafia_debris_report(void); mafia_debris_report();
    par_bl2_report();
    par_280_report();
    par_cloth_report();
    qreport();
    qcreport();
    par_283_tri_report();
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    if (g_calls_par || g_calls_ser || g_calls_busy)
        logf_("par: calls parallel %ld, serial %ld, busy-fallback %ld, avg parallel call %.3f ms", g_calls_par, g_calls_ser, g_calls_busy,
              g_calls_par ? 1000.0 * (double)g_t_par / (double)f.QuadPart / g_calls_par : 0.0);
}

// Audited fluid cores. In 2.8.0/2.8.1 the legacy loop identifies the build;
// the active collision stage is hooked separately in par_280.c.
typedef struct CoreVariant {
    const char* name; unsigned fn_rva, ctor_rva; int steal;
    unsigned char fn_sig[24]; int fn_sig_len;
    unsigned file_bytes, file_crc32; // zero for legacy signature-only variants
    int is281;                       // 2.8.1 (1 = 2.8.1.51, 2 = 2.8.1.33)
    int is280;                      // 2.8.0 (1 = runtime build, 2 = Mirror's Edge's bundled build): the packet loop above is only used to recognise the core,
                                     // the work is in par_280.c; its NxScene vtable is not mapped (no profiler / scene trace hooks, no cloth)
} CoreVariant;
static const CoreVariant g_variants[] = {
    // 0: NVIDIA PhysX System Software 2024 build of v2.8.3 (4,788,776 bytes) - Metro 2033 benchmark / modern installs
    { "2.8.3 (4,788,776 bytes)", 0x15CE60, 0x15A260, 6,
      { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x4C, 0x83, 0x7D, 0x20, 0x00, 0xD9, 0x45, 0x24, 0xD9, 0x51, 0x3C, 0x89, 0x4D, 0xF4 }, 19 },
    // 1: PhysX System Software 9.10.0513 (the one on Mafia II's disc/_3rd folder) v2.8.3 (3,032,416 bytes): sub esp,48h / cmp [esp+64h],0 / fld [esp+68h] / push ebx / mov ebx,ecx / fst [ebx+3Ch]
    { "2.8.3 (3,032,416 bytes, 2010)", 0x19CE00, 0x19A260, 8,
      { 0x83, 0xEC, 0x48, 0x83, 0x7C, 0x24, 0x64, 0x00, 0xD9, 0x44, 0x24, 0x68, 0x53, 0x8B, 0xD9, 0xD9, 0x53, 0x3C }, 18 },
    // 2: original Metro: Last Light special core, 2.8.3.43. Keep the game's own core.
    { "2.8.3.43 (Metro Last Light, 3,421,504 bytes)", 0x167BD0, 0x165040, 8,
      { 0x83, 0xEC, 0x48, 0x83, 0x7C, 0x24, 0x64, 0x00, 0xD9, 0x44, 0x24, 0x68, 0x53, 0x8B, 0xD9, 0xD9, 0x53, 0x3C }, 18,
      3421504, 0x31808860u },
    // 3: installed 2.8.1.51 software core used by Arkham Asylum GOTY.
    { "2.8.1.51 (Arkham Asylum, 4,113,760 bytes)", 0x28DAF0, 0x28AF80, 8,
      { 0x83, 0xEC, 0x48, 0x83, 0x7C, 0x24, 0x64, 0x00, 0xD9, 0x44, 0x24, 0x68, 0x53, 0x8B, 0xD9, 0xD9, 0x53, 0x3C }, 18,
      4113760, 0xE7E0E2FAu, 1 },
    // 4: installed 2.8.0 software core (PhysX System Software 9.10.0513) - Mirror's Edge once its bundled 2008 core is out of the way.
    //    Packet loop and context constructor are instruction-for-instruction the 2010 2.8.3 ones (variant 1).
    { "2.8.0 (Mirror's Edge, 3,933,536 bytes)", 0x278160, 0x275620, 8,
      { 0x83, 0xEC, 0x48, 0x83, 0x7C, 0x24, 0x64, 0x00, 0xD9, 0x44, 0x24, 0x68, 0x53, 0x8B, 0xD9, 0xD9, 0x53, 0x3C }, 18,
      3933536, 0x0BCF242Au, 0, 1 },
    // 5: the 2.8.0.7 core (2008) that ships in Mirror's Edge's Binaries folder - what a normal install of the game loads.
    { "2.8.0.7 (Mirror's Edge bundled, 2,976,848 bytes)", 0x1E7630, 0x1E4AF0, 8,
      { 0x83, 0xEC, 0x48, 0x83, 0x7C, 0x24, 0x64, 0x00, 0xD9, 0x44, 0x24, 0x68, 0x53, 0x8B, 0xD9, 0xD9, 0x53, 0x3C }, 18,
      2976848, 0xBC1603A1u, 0, 2 },
    // 6: 2.8.3.31 of PhysX System Software 9.10.0222, the one Metro 2033 brings along (the panel unpacks it next to the loader). Packet loop and context
    //    constructor are instruction-for-instruction the 2010 2.8.3.37 ones (variant 1), as is everything they call down to the particle-triangle tests
    //    apart from some internal struct offsets; cloth is not mapped on it.
    { "2.8.3.31 (Metro 2033, 3,650,912 bytes)", 0x231340, 0x22E7D0, 8,
      { 0x83, 0xEC, 0x48, 0x83, 0x7C, 0x24, 0x64, 0x00, 0xD9, 0x44, 0x24, 0x68, 0x53, 0x8B, 0xD9, 0xD9, 0x53, 0x3C }, 18,
      3650912, 0x2A41ECCEu },
    // 7: 2.8.1.33 of PhysX System Software 9.09.0814, the one Arkham Asylum brings along: variant 3 moved. Collision stage and cloth are the 2.8.1.51 code
    //    (par_280.c entry 7, par_cloth.c g_coreArkham33); the Enhanced cloth preview and the experimental cloth split stay 2.8.1.51-only.
    { "2.8.1.33 (Arkham Asylum, 4,543,768 bytes)", 0x28D680, 0x28AB10, 8,
      { 0x83, 0xEC, 0x48, 0x83, 0x7C, 0x24, 0x64, 0x00, 0xD9, 0x44, 0x24, 0x68, 0x53, 0x8B, 0xD9, 0xD9, 0x53, 0x3C }, 18,
      4543768, 0xAB09441Au, 2 },
};

// Identify special game cores by the complete file as well as their in-memory
// entry signatures. Fail closed if the file is missing, modified or unreadable.
int par_core_file_matches(HMODULE core, unsigned bytes, unsigned expected_crc)
{
    char path[MAX_PATH]; DWORD n = GetModuleFileNameA(core, path, sizeof(path));
    if (!n || n >= sizeof(path)) return 0;
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    DWORD high = 0;
    if (GetFileSize(h, &high) != bytes || high) { CloseHandle(h); return 0; }
    unsigned table[256];
    for (unsigned i = 0; i < 256; ++i) {
        unsigned c = i;
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ ((c & 1) ? 0xEDB88320u : 0);
        table[i] = c;
    }
    unsigned crc = 0xFFFFFFFFu; unsigned char buf[4096]; DWORD got, total = 0; BOOL ok;
    while ((ok = ReadFile(h, buf, sizeof(buf), &got, NULL)) && got) {
        total += got;
        for (DWORD i = 0; i < got; ++i) crc = table[(crc ^ buf[i]) & 255] ^ (crc >> 8);
    }
    CloseHandle(h);
    return ok && total == bytes && ~crc == expected_crc;
}

// Identify an executable by its code alone: the CRC of the raw bytes of its ".text" and ".textnc" sections (in section-table order, as one running
// CRC). A Steam re-download can rewrite the headers, ".rdata" and ".rsrc" of a game's exe (Mafia II: same build, different file CRC) while the code
// stays byte for byte the same; the hooks depend on the code, so this recognises that build too. Fails closed on anything unreadable or malformed.
int par_exe_code_matches(HMODULE exe, unsigned bytes, unsigned expected_crc)
{
    char path[MAX_PATH]; DWORD n = GetModuleFileNameA(exe, path, sizeof(path));
    if (!n || n >= sizeof(path)) return 0;
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    unsigned char head[1024]; DWORD got = 0; int good = 0;
    unsigned table[256];
    for (unsigned i = 0; i < 256; ++i) {
        unsigned c = i;
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ ((c & 1) ? 0xEDB88320u : 0);
        table[i] = c;
    }
    unsigned crc = 0xFFFFFFFFu; unsigned long long total = 0;
    if (ReadFile(h, head, sizeof(head), &got, NULL) && got == sizeof(head) && head[0] == 'M' && head[1] == 'Z') {
        unsigned pe = *(unsigned*)(head + 0x3C);
        if (pe >= 64 && pe + 24 + 4 < sizeof(head) && !memcmp(head + pe, "PE\0\0", 4)) {
            unsigned secs = *(unsigned short*)(head + pe + 6), opt = *(unsigned short*)(head + pe + 20), off = pe + 24 + opt;
            if (secs && secs <= 96 && off + 40u * secs <= sizeof(head)) {
                good = 1;
                for (unsigned s = 0; s < secs && good; ++s) {
                    const unsigned char* e = head + off + 40u * s;
                    if (memcmp(e, ".text\0\0\0", 8) && memcmp(e, ".textnc\0", 8)) continue;
                    unsigned size = *(unsigned*)(e + 16), ptr = *(unsigned*)(e + 20), left = size;
                    if (size > 0x7FFFFFFFu || SetFilePointer(h, (LONG)ptr, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER) { good = 0; break; }
                    unsigned char buf[4096];
                    while (left) {
                        DWORD want = left < sizeof(buf) ? left : (DWORD)sizeof(buf);
                        if (!ReadFile(h, buf, want, &got, NULL) || got != want) { good = 0; break; }
                        for (DWORD i = 0; i < got; ++i) crc = table[(crc ^ buf[i]) & 255] ^ (crc >> 8);
                        left -= got;
                    }
                    total += size;
                }
            }
        }
    }
    CloseHandle(h);
    return good && total == bytes && ~crc == expected_crc;
}

// Install the hook into a freshly loaded supported core. `dir` = directory of the loader (for physx_par.txt).
void par_install(HMODULE core, const char* dir)
{
    static const unsigned char sig_ce60[] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x4C, 0x83, 0x7D, 0x20, 0x00, 0xD9, 0x45, 0x24, 0xD9, 0x51, 0x3C, 0x89, 0x4D, 0xF4 };
    static const unsigned char sig_ctor[] = { 0x53, 0x56, 0x57, 0x8B, 0xF9, 0x8D, 0x77, 0x58, 0x8B, 0xCE, 0xE8 };
    static const unsigned char sig_ctor281[] = { 0x53, 0x56, 0x57, 0x8B, 0xF9, 0x8D, 0x77, 0x60, 0x8B, 0xCE, 0xE8 };
    int n = env_int("PXPAR", -1), cfg_stats = 0, cfg_skip = 0, cfg_qm = 0;
    if (n < 0) {                                         // physx_par.txt: "<total threads> [stats 0/1]"
        char p[MAX_PATH * 2]; snprintf(p, sizeof(p), "%sphysx_par.txt", dir);
        FILE* f = fopen(p, "r"); if (f) { int v = 0, st = 0, sk = 0, qm = 0; if (fscanf(f, "%d %d %d %d", &v, &st, &sk, &qm) >= 1) n = v; if (st > 0) cfg_stats = 1; if (sk > 0) cfg_skip = 1; if (qm > 0) cfg_qm = qm; fclose(f); }
    }
    if (env_int("PXPAR_NOHOOK", 0)) { logf_("par: hook completely off (PXPAR_NOHOOK) - stock core"); return; }
    int enabled = n >= 2;                                // otherwise the hook is installed but dormant; UnhobbleX.exe can switch it on
    if (!enabled) { SYSTEM_INFO si; GetSystemInfo(&si); n = si.dwNumberOfProcessors < 8 ? (int)si.dwNumberOfProcessors : 8; if (n < 2) n = 2; logf_("par: dormant (no PXPAR / physx_par.txt) - the hook can be switched on from UnhobbleX.exe"); }
    if (n > MAX_WORKERS + 1) n = MAX_WORKERS + 1;
    g_fix_target_us = (double)env_int("PXPAR_FIXTARGET", 0);
    g_stats = env_int("PXPAR_STATS", cfg_stats);
    g_skip = env_int("PXPAR_SKIP", cfg_skip);
    g_qmeasure = env_int("PXPAR_QMEASURE", cfg_qm);
    g_qc_mode = env_int("PXPAR_QCACHE", 1);
    g_qc_local = env_int("PXPAR_QLOCAL", 0) == 1;
    par_ctl_init(enabled, n, g_stats, dir);              // live settings (initial values; env overrides for testing)
    g_ctl->min_us = env_int("PXPAR_MINUS", 150); g_ctl->target_us = env_int("PXPAR_TARGET", 80);
    g_ctl->split_min = env_int("PXPAR_SPLIT", 600); g_ctl->max_k = env_int("PXPAR_MAXK", 64);
    g_min_us = (double)g_ctl->min_us; g_target_floor_us = (double)g_ctl->target_us; g_split_min = (unsigned)g_ctl->split_min; g_max_k = (unsigned)g_ctl->max_k;
    if (g_skip) logf_("par: *** SKIP MODE: fluid collision is NOT executed (timing experiment) ***");
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_freq_us = (double)f.QuadPart / 1e6;
    g_base = (unsigned char*)core;
    if (par_bl2_try_install(core, g_stats, g_skip)) return;              // Borderlands 2 core: see par_bl2.c
    // Installed 2.7.3 runtime core (Cryostasis). It has no packet loop / context constructor to recognise it by; the collision stage is 2.8.0's
    // (par_280.c checks its code and both call sites), so it is identified by the whole file. Cloth is not mapped for this core.
    // Three builds: 2.7.3.50 (PhysX System Software 9.10.0513), the one the hook was written for; 2.7.3.28 (the PhysX 8.11.18 the demo bundles), the same
    // code at other addresses; 2.7.3.57 (PhysX 9.23.1019, current NVIDIA drivers), the same source recompiled with frame pointers (par_273.h).
    {
        int b273 = par_core_file_matches(core, 3724640, 0xB46092B4u) ? PAR_273_50 : par_core_file_matches(core, 4146456, 0x528B2226u) ? PAR_273_28
                 : par_core_file_matches(core, 5315112, 0x5C746EF9u) ? PAR_273_57 : -1;
        if (b273 >= 0) {
            static const char* const names[] = { "2.7.3.50, 3,724,640 bytes", "2.7.3.28, 4,146,456 bytes", "2.7.3.57, 5,315,112 bytes" };
            par_273_set_build(b273);
            if (par_280_install(g_base, b273 == PAR_273_50 ? 3 : b273 == PAR_273_28 ? 4 : 6)) {
                g_threads = n; par_ctl_set_game(PC_GAME_CRYO);
                par_273_install(g_base);                                 // exact table CRC / SSE4.1 floor for the serial fluid stages (par_273.c)
                logf_("par: hook installed in core %s (Cryostasis), %s, %d threads total", names[b273], enabled ? "ENABLED" : "dormant", n);
            }
            return;
        }
    }
    // 2.7.5.22 core of PhysX System Software 9.09.1112 (par_275.c): exact fluid helpers (cell-hash CRC, floor) and the particle collision threaded.
    // Nothing in it is game-specific; Crazy Machines 2 (which must be pinned to this build) is the title it was written and checked with, and gets its game id.
    if (par_core_file_matches(core, 4789528, 0x1AB00C3Bu)) {
        char exe[MAX_PATH]; const char* b = exe; DWORD el = GetModuleFileNameA(NULL, exe, MAX_PATH);
        if (el && el < MAX_PATH) { const char* s = strrchr(exe, '\\'); if (s) b = s + 1; } else exe[0] = 0;
        int cm2 = !_stricmp(b, "cm2.exe");
        g_threads = n; if (cm2) par_ctl_set_game(PC_GAME_CM2);
        par_275_install(g_base);
        logf_("par: hook installed in core 2.7.5.22, 4,789,528 bytes (%s; exact fluid helpers + threaded collision), %s, %d threads total", cm2 ? "Crazy Machines 2" : "fluid core", enabled ? "ENABLED" : "dormant", n);
        return;
    }
    // 2.8.1.58 of PhysX System Software 9.23.1019 (what current NVIDIA drivers install; Arkham): the audited 2.8.1.51 source recompiled with frame pointers,
    // not a moved copy. Only the threaded collision stage is mapped on it (par_280.c checks its code and both call sites); cloth stays the stock code.
    if (par_core_file_matches(core, 5827112, 0xC20196E2u)) {
        if (par_280_install(g_base, 5)) {
            g_threads = n; par_ctl_set_game(PC_GAME_ARKHAM);
            logf_("par: hook installed in core 2.8.1.58, 5,827,112 bytes (Arkham Asylum; collision stage only on this build), %s, %d threads total", enabled ? "ENABLED" : "dormant", n);
        }
        return;
    }
    const CoreVariant* cv = NULL; int variant = -1;
    {
        IMAGE_NT_HEADERS32* nt = (IMAGE_NT_HEADERS32*)(g_base + ((IMAGE_DOS_HEADER*)g_base)->e_lfanew);
        for (int v = 0; v < (int)(sizeof(g_variants) / sizeof(g_variants[0])); ++v) {
            const CoreVariant* c = &g_variants[v];
            if (c->ctor_rva + sizeof(sig_ctor) > nt->OptionalHeader.SizeOfImage || c->fn_rva + c->fn_sig_len > nt->OptionalHeader.SizeOfImage) continue;
            if (!memcmp(g_base + c->fn_rva, c->fn_sig, c->fn_sig_len) && !memcmp(g_base + c->ctor_rva, c->is281 ? sig_ctor281 : sig_ctor, sizeof(sig_ctor))) {
                if (c->file_bytes && !par_core_file_matches(core, c->file_bytes, c->file_crc32)) {
                    logf_("par: %s file identity mismatch - hook NOT installed", c->name); return;
                }
                if (c->is280) {      // experimental collision-stage hook (par_280.c): opt-in until it has been validated in the game
                    char p[MAX_PATH * 2]; snprintf(p, sizeof(p), "%spar_allow280.txt", dir);
                    if (!env_int("PXPAR_ALLOW280", 0) && GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES) {
                        logf_("par: %s recognised; its collision hook is experimental - NOT installed (an empty par_allow280.txt next to the loader enables it)", c->name); return;
                    }
                }
                cv = c; variant = v; break;
            }
        }
    }
    if (!cv) {
        logf_("par: core is not a fluid build we know (signature mismatch) - hook NOT installed");
        return;
    }
    if (cv->is280 || cv->is281) {                         // active 2.8.0/2.8.1 collision stage; legacy loop above is never reached by minisim
        if (par_280_install(g_base, cv->is281 == 2 ? 7 : cv->is281 ? 2 : cv->is280 - 1)) {
            g_threads = n; par_ctl_set_game(cv->is281 ? PC_GAME_ARKHAM : PC_GAME_MIRRORS);
            if (cv->is280) par_me_install();
            if (cv->is281) par_cloth_install(g_base, variant, g_stats);
            logf_("par: hook installed in core %s, %s, %d threads total", cv->name, enabled ? "ENABLED" : "dormant", n);
        }
        return;
    }
    g_ctor = (ctor_fn)(g_base + cv->ctor_rva);
    g_layout = &g_layout283;                             // 2.8.0/2.8.1 returned above; their active path needs no shadow context
    unsigned char* tramp = (unsigned char*)VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    memcpy(tramp, g_base + cv->fn_rva, cv->steal);        // whole instructions at the start of the packet loop (position independent)
    tramp[cv->steal] = 0xE9; *(int*)(tramp + cv->steal + 1) = (int)((g_base + cv->fn_rva + cv->steal) - (tramp + cv->steal + 5));
    g_orig = (ce60_fn)tramp;
    par_calls_register(PCALL_DISPATCH_HOOK);
    DWORD old; unsigned char* tgt = g_base + cv->fn_rva;
    VirtualProtect(tgt, 8, PAGE_EXECUTE_READWRITE, &old);
    tgt[0] = 0xE9; *(int*)(tgt + 1) = (int)((unsigned char*)hook_ce60 - (tgt + 5)); for (int k = 5; k < cv->steal; ++k) tgt[k] = 0x90;
    VirtualProtect(tgt, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), tgt, 8);
    const QueryMap* qm = NULL;
    for (int i = 0; i < (int)(sizeof(g_qmaps) / sizeof(g_qmaps[0])); ++i) if (g_qmaps[i].variant == variant) qm = &g_qmaps[i];
    if (g_qmeasure && !qm) { logf_("par: QMEASURE is not mapped for this core - off"); g_qmeasure = 0; }
    if (g_qmeasure) g_qc_mode = 0;                                         // measuring the original query: no cache
    if (g_qc_mode && (!qm || !qm->resize_rva)) g_qc_mode = 0;
    if (g_qc_mode) { char p[MAX_PATH * 2]; snprintf(p, sizeof(p), "%spar_noqcache.txt", dir); if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) { logf_("par: par_noqcache.txt - tree-query cache off"); g_qc_mode = 0; } }
    if (g_qmeasure || g_qc_mode) {
        // the entry bytes, a direct call to the query right before the return address, and the caller reading the result
        // container right after it (mov r32,[esi+10h]; esi = the collider passed in ecx)
        const unsigned char* site = g_base + qm->ret_rva - 5;
        if (memcmp(g_base + qm->query_rva, qm->sig, qm->sig_len) || site[0] != 0xE8 || site + 5 + *(const int*)(site + 1) != g_base + qm->query_rva
            || site[5] != 0x8B || (site[6] & 0xC7) != 0x46 || site[7] != 0x10
            || (g_qc_mode && memcmp(g_base + qm->resize_rva, g_sig_resize, sizeof(g_sig_resize)))) {
            logf_("par: query signature / call site mismatch - QMEASURE and tree-query cache off"); g_qmeasure = 0; g_qc_mode = 0;
        }
        else if (g_qc_mode) {
            g_qc = (QCEnt*)VirtualAlloc(NULL, sizeof(QCEnt) * QC_WAYS * QC_SETS, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            g_qc_arena = (unsigned*)VirtualAlloc(NULL, sizeof(unsigned) * QC_ARENA, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            g_qi = (QIRec*)VirtualAlloc(NULL, sizeof(QIRec) * QI_N, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (!g_qc || !g_qc_arena || !g_qi) { logf_("par: tree-query cache: no memory - off"); g_qc_mode = 0; g_qc = NULL; }
            else {
                g_qc_resize = (resize_fn)(g_base + qm->resize_rva); g_qret = g_base + qm->ret_rva;
                unsigned char* qt = (unsigned char*)VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
                memcpy(qt, g_base + qm->query_rva, 6);
                qt[6] = 0xE9; *(int*)(qt + 7) = (int)((g_base + qm->query_rva + 6) - (qt + 11));
                g_origq = (q_fn)qt;
                unsigned char* qg = g_base + qm->query_rva; DWORD o2;
                VirtualProtect(qg, 8, PAGE_EXECUTE_READWRITE, &o2);
                qg[0] = 0xE9; *(int*)(qg + 1) = (int)((unsigned char*)hook_qc - (qg + 5)); qg[5] = 0x90;
                VirtualProtect(qg, 8, o2, &o2);
                FlushInstructionCache(GetCurrentProcess(), qg, 8);
                logf_("par: exact tree-query cache %s at core+0x%X (call site returning to core+0x%X; %u entries, %u-index ring)",
                      g_qc_mode == 2 ? "in CHECK mode (every hit re-run and compared)" : "on", qm->query_rva, qm->ret_rva, QC_WAYS * QC_SETS, QC_ARENA);
            }
        }
        else {
            if (g_qmeasure == 1) g_qt = (QEnt*)VirtualAlloc(NULL, sizeof(QEnt) * QN, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            else {                                                         // calibrate rdtsc against QPC (invariant TSC assumed)
                LARGE_INTEGER a, b; QueryPerformanceCounter(&a); unsigned long long t0 = __rdtsc(); Sleep(50); QueryPerformanceCounter(&b); unsigned long long t1 = __rdtsc();
                g_tsc_per_us = (double)(t1 - t0) / ((double)(b.QuadPart - a.QuadPart) / g_freq_us);
                logf_("par: tsc calibrated: %.1f ticks/us", g_tsc_per_us);
            }
            LARGE_INTEGER q0; QueryPerformanceCounter(&q0); g_t0_qpc = (unsigned long long)q0.QuadPart;
            g_qret = g_base + qm->ret_rva;
            unsigned char* qt = (unsigned char*)VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            memcpy(qt, g_base + qm->query_rva, 6);
            qt[6] = 0xE9; *(int*)(qt + 7) = (int)((g_base + qm->query_rva + 6) - (qt + 11));
            g_origq = (q_fn)qt;
            unsigned char* qg = g_base + qm->query_rva; DWORD o2;
            VirtualProtect(qg, 8, PAGE_EXECUTE_READWRITE, &o2);
            qg[0] = 0xE9; *(int*)(qg + 1) = (int)((unsigned char*)(g_qmeasure == 2 ? (void*)hook_q2 : (void*)hook_q) - (qg + 5)); qg[5] = 0x90;
            VirtualProtect(qg, 8, o2, &o2);
            FlushInstructionCache(GetCurrentProcess(), qg, 8);
            logf_("par: QMEASURE mode %d hook installed at core+0x%X, call site returning to core+0x%X (measure only, nothing is cached)", g_qmeasure, qm->query_rva, qm->ret_rva);
        }
    }
    g_threads = n; g_is283 = !cv->is281 && !cv->is280;
    { char executable[MAX_PATH]; GetModuleFileNameA(NULL,executable,sizeof executable);
      const char* name=strrchr(executable,'\\'); name=name?name+1:executable;
      char test[8]; int fixture=(!_stricmp(name,"mafia_cloth_adapter_test.exe") || !_stricmp(name,"mafia_debris_adapter_test.exe")) && GetEnvironmentVariableA("PXPAR_MAFIA_TEST",test,sizeof test) && test[0]=='1';
      par_ctl_set_game(cv->is281?PC_GAME_ARKHAM:(!_stricmp(name,"mafia2.exe") || fixture)?PC_GAME_MAFIA:PC_GAME_METRO); }
    g_mafia_split_core=variant==1 && g_ctl->game==PC_GAME_MAFIA && par_core_file_matches(core,3032416,0xB25965F1u);
    if(g_mafia_split_core)logf_("par/mafia/split: complex packet splitting ready: up to 4096 shapes, bounded 16 MiB scratch; Mode 3 only");
    if(g_mafia_split_core)mafia_query_install(g_base,env_int("PXPAR_MAFIA_GEOMETRY_CACHE",1));
    if (!cv->is280) par_cloth_install(g_base, variant, g_stats);
    if (variant == 2) par_283_tri_install(g_base, dir);                  // Last Light: far particle-triangle tests (par_283_tri.c)
    if (variant == 2 && g_ctl->game == PC_GAME_METRO) ll_debris_install(g_base, dir);                       // Last Light Enhanced: settled-particle sleep (mafia_debris_sleep.cpp)
    logf_("par: core %s", cv->name);
    logf_("par: hook installed at core+0x%X, %s, %d threads total, serial below %.0f us predicted, task floor %.0f us, forced split above %u particles",
          cv->fn_rva, enabled ? "ENABLED" : "dormant", n, g_min_us, g_target_floor_us, g_split_min);
}
