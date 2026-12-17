// par_275_coll.c - the particle collision stage of the PhysX 2.7.5.22 core (PhysX System Software 9.09.1112) on several threads, with the original's exact
// result. Written and checked with Crazy Machines 2; nothing here depends on the game.
//
// The stage (call 0x26A7FC in the fluid step -> 0x2989D0, thiscall, 14 stack args) walks the 1024 buckets of the static-mesh hash and calls 0x298900 for
// the packets of each bucket; 0x298900 looks the packet's triangle list up (0x2AB6D0: a read-only search of the bucket's triangle hash, result {first
// triangle, count, count} in its own frame) and calls the per-packet collision 0x2AAD50 (thiscall: particles of the packet (108-byte records), output
// array (64 bytes per particle, indexed from the packet's first particle), previous-state array, count, first particle index, triangle list, six shape
// lists {0xC0-byte elements, count}; ret 0x30). That function handles one particle at a time: everything it calls (19 functions, found by a recursive-
// descent walk of its direct calls; no indirect calls, no fs: access) works on its own stack, the particle's record and the particle's output slot; the one write to static memory is a counter at
// 0x1048B12C that nothing reads (a single reference in the whole core). Two particles never touch the same memory, so any split of the packets, and of
// the particles inside a packet, gives the same bytes as the serial loop.
//
// Here the call at 0x26A7FC goes to stage_hook: the original stage runs with its 0x2AAD50 call (0x2989A8) recording the call (and a copy of the triangle
// list it points to) instead of running it; the recorded calls are then split into runs of at most CHUNK particles and handed to par_pool. The deferral is
// exact as well: between those calls the stage only reads the mesh hash, which the collision does not write.
//
// Stack residue: each output slot is two 32-byte copies of 8-float buffers in 0x2AAD50's frame (esp+0x58 / esp+0x78 after its prologue = entry esp
// - 0xF4 / - 0xD4 for float 7). Floats 0-6 are zeroed for every particle; float 7 is not, and is written only on some paths, so slot +28 / +60 get the
// last value written in this call - by an earlier particle - or, before any, what the stack held at entry, which is normally what the previous call
// left there. That is a carry from particle to particle and packet to packet, and the game reads it (a floating-duck level of Crazy Machines 2 failed
// with worker-stack garbage there). It is reproduced exactly:
//  - every run of 0x2AAD50 here enters with two signalling-NaN sentinels at entry esp - 0xF4 / - 0xD4 (x87 arithmetic never produces one), so an output
//    of SENT0 / SENT1 means "float 7 of buffer 1 / 2 as it was when this particle started";
//  - coll_thunk, at the call 0x2989A8, reads the original's entry residue at the original depth, records it with the call and leaves the sentinels in
//    its place, so the next call's entry shows whether the stage wrote that memory in between (no sentinel) or it is the previous call's carry;
//  - after the calls ran (in any split), resolve_pads walks the particles in the original order and replaces the sentinels with the carry; the final carry
//    is written back to the stack where the original would have left it.
// Check mode verifies this against the original byte for byte.
//
// par_275check.txt (or PXPAR_275CHECK=1): the stage runs the untouched original (each 0x2AAD50 call executes at its own depth, after its input is saved),
// then the step is run again threaded on the saved input and compared with the original byte for byte, every byte of the particle records and output
// slots included; the shared inputs (context, shape lists, triangles, previous-state array) are hashed before and after to show that nothing writes them.
// Logged every 5 s; mismatches must stay 0. The original's result is the one kept.
#include <windows.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "par_ctl.h"
#include "par_pool.h"

extern void logf_(const char* fmt, ...);

#define ST_SITE   0x26A7FC              // call 0x2989D0 in the fluid step
#define ST_FN     0x2989D0
#define CO_SITE   0x2989A8              // call 0x2AAD50 in 0x298900
#define CO_FN     0x2AAD50
#define PREC      108                   // particle record
#define OUTREC    64                    // output slot
#define ELEM      0xC0                  // shape list element
#define TRI       36                    // triangle
#define CHUNK     48                    // particles per task
#define MIN_PARTS 256                   // below that the stage stays serial

typedef void (__fastcall *stage_fn)(void* ctx, void* edx, unsigned a1, unsigned a2, unsigned a3, unsigned a4, unsigned a5, unsigned a6, unsigned a7,
                                    unsigned a8, unsigned a9, unsigned a10, unsigned a11, unsigned a12, unsigned a13, unsigned a14);
typedef unsigned (__fastcall *coll_fn)(void* ctx, void* edx, unsigned parts, unsigned out, unsigned prev, unsigned count, unsigned first, unsigned tri,
                                       unsigned l8, unsigned l9, unsigned l10, unsigned l11, unsigned l12, unsigned l13);

typedef struct Call { void* ctx; unsigned a[12]; unsigned tri[3]; unsigned pad[2]; size_t snap; } Call;   // a[0] particles .. a[11] list 13, a[5] = triangle
// list (repointed to tri); pad = the stack at entry esp - 0xF4 / - 0xD4 (residue for slot +28 / +60); snap = offset of the saved input in g_snap
typedef struct Task { unsigned call, start, count; } Task;

static unsigned char* g_base;
static stage_fn g_stage; static coll_fn g_coll;
static volatile DWORD g_collect_tid;
static Call* g_calls; static unsigned g_ncalls, g_capcalls;
static Task* g_tasks; static unsigned g_ntasks, g_captasks;
static int g_check;
static unsigned char* g_snap; static size_t g_nsnap, g_capsnap; static int g_snap_bad;   // check mode: input of each call, saved before the original ran it
static unsigned long long g_diff_rec[PREC / 4], g_diff_out[OUTREC / 4], g_diff_half[2][2];               // check mode: mismatching dwords by offset
static struct { unsigned long long steps, par_steps, calls, parts, mism, shared_bad, checked; double us, us_par; DWORD last; } g_st;
static LARGE_INTEGER g_freq;

#define SENT0 0x7F80D1E1                          // signalling NaNs: never the result of x87 arithmetic
#define SENT1 0x7F80D1E2
static unsigned g_carry[2];                            // the residue the last resolved call left (start of the next step's chain)
static unsigned char* volatile g_lastE;                // entry esp of the last recorded call (where the original leaves its carry)
static struct { unsigned long long calls, fresh; } g_pst;   // check mode: calls whose entry residue was not the previous call's carry

// 0x2AAD50 with the sentinels in its float-7 slots (same calling convention)
static __declspec(naked) void coll_sent(void)
{
    __asm {
        mov  dword ptr [esp - 0xF4], SENT0
        mov  dword ptr [esp - 0xD4], SENT1
        jmp  dword ptr [g_coll]
    }
}
typedef unsigned (__fastcall *coll_fn2)(void*, void*, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned,
                                        unsigned, unsigned);
static void run_call_part(const Call* c, unsigned start, unsigned count)
{
    ((coll_fn2)(void*)coll_sent)(c->ctx, NULL, c->a[0] + PREC * start, c->a[1], c->a[2], count, c->a[4] + start, (unsigned)(size_t)c->tri,
                                 c->a[6], c->a[7], c->a[8], c->a[9], c->a[10], c->a[11]);
}
static unsigned resolve1(unsigned v, const unsigned cin[2]) { return v == SENT0 ? cin[0] : v == SENT1 ? cin[1] : v; }
// sentinels -> carry, in the original's call and particle order; returns nothing, leaves the final carry in g_carry
static void resolve_pads(void)
{
    unsigned carry[2] = { g_carry[0], g_carry[1] };
    for (unsigned i = 0; i < g_ncalls; ++i) {
        const Call* c = &g_calls[i];
        unsigned cin[2] = { resolve1(c->pad[0], carry), resolve1(c->pad[1], carry) };
        unsigned char* o = (unsigned char*)(size_t)(c->a[1] + OUTREC * c->a[4]);
        for (unsigned p = 0; p < c->a[3]; ++p, o += OUTREC) {
            unsigned v0 = resolve1(*(unsigned*)(o + 28), cin), v1 = resolve1(*(unsigned*)(o + 60), cin);
            *(unsigned*)(o + 28) = v0; *(unsigned*)(o + 60) = v1; cin[0] = v0; cin[1] = v1;
        }
        carry[0] = cin[0]; carry[1] = cin[1];
    }
    g_carry[0] = carry[0]; g_carry[1] = carry[1];
}
// check mode: the original ran; its entry residues must be the previous call's carry wherever the normal path would have seen a sentinel
static void count_fresh(const unsigned char* ref)
{
    unsigned carry[2] = { g_carry[0], g_carry[1] };
    for (unsigned i = 0; i < g_ncalls; ++i) {
        const Call* c = &g_calls[i]; size_t np = c->a[3];
        ++g_pst.calls; if (c->pad[0] != carry[0] || c->pad[1] != carry[1]) ++g_pst.fresh;
        if (np) { const unsigned char* o = ref + c->snap + np * PREC + (np - 1) * OUTREC; carry[0] = *(const unsigned*)(o + 28); carry[1] = *(const unsigned*)(o + 60); }
        else { carry[0] = c->pad[0]; carry[1] = c->pad[1]; }
    }
}
static void task_fn(void* ctx, unsigned i) { (void)ctx; const Task* t = &g_tasks[i]; run_call_part(&g_calls[t->call], t->start, t->count); }

// records the 0x2AAD50 call; returns 1 when the original is to run now, at its own depth (not collecting, check mode, out of memory)
static unsigned __fastcall coll_site(void* ctx, void* edx, unsigned pad0, unsigned pad1, unsigned parts, unsigned out, unsigned prev, unsigned count,
                                     unsigned first, unsigned tri, unsigned l8, unsigned l9, unsigned l10, unsigned l11, unsigned l12, unsigned l13)
{
    (void)edx;
    if (g_collect_tid != GetCurrentThreadId()) return 1;
    if (g_ncalls == g_capcalls) {
        unsigned cap = g_capcalls ? g_capcalls * 2 : 4096; Call* n = (Call*)realloc(g_calls, cap * sizeof(Call));
        if (!n) return 1;                                // out of memory: run it now, still in order
        g_calls = n; g_capcalls = cap;
    }
    Call* c = &g_calls[g_ncalls++];
    c->ctx = ctx; c->a[0] = parts; c->a[1] = out; c->a[2] = prev; c->a[3] = count & 0xFFFF; c->a[4] = first & 0xFFFF; c->a[5] = tri;
    c->a[6] = l8; c->a[7] = l9; c->a[8] = l10; c->a[9] = l11; c->a[10] = l12; c->a[11] = l13;
    c->pad[0] = pad0; c->pad[1] = pad1;
    memcpy(c->tri, (const void*)(size_t)tri, sizeof(c->tri));
    if (!g_check) return 0;
    size_t np = c->a[3], need = np * (PREC + OUTREC);
    if (g_nsnap + need > g_capsnap) {
        size_t cap = g_capsnap ? g_capsnap * 2 : (size_t)1 << 20; while (cap < g_nsnap + need) cap *= 2;
        unsigned char* n = (unsigned char*)realloc(g_snap, cap); if (!n) { g_snap_bad = 1; return 1; } g_snap = n; g_capsnap = cap;
    }
    c->snap = g_nsnap;
    memcpy(g_snap + g_nsnap, (const void*)(size_t)parts, np * PREC);
    memcpy(g_snap + g_nsnap + np * PREC, (const void*)(size_t)(out + OUTREC * c->a[4]), np * OUTREC);
    g_nsnap += need;
    return 1;
}

// the call at 0x2989A8. Entry esp is the original's entry esp (E); its float-7 residue sits at E-0xF4 and E-0xD4. Read them before anything below E is
// written and call coll_site with them; then either jump to the original with its residue restored and the caller's frame untouched, or return as the
// recorded call, leaving the sentinels there (see the top).
static __declspec(naked) void coll_thunk(void)
{
    __asm {
        push ebx
        push esi                                         // esp = E-8
        mov  ebx, [esp + 8 - 0xF4]
        mov  esi, [esp + 8 - 0xD4]
        push ecx
        push edx                                         // esp = E-0x10; the 12th stack argument is at E+0x30 = esp+0x40
        push dword ptr [esp + 0x40]
        push dword ptr [esp + 0x40]
        push dword ptr [esp + 0x40]
        push dword ptr [esp + 0x40]
        push dword ptr [esp + 0x40]
        push dword ptr [esp + 0x40]
        push dword ptr [esp + 0x40]
        push dword ptr [esp + 0x40]
        push dword ptr [esp + 0x40]
        push dword ptr [esp + 0x40]
        push dword ptr [esp + 0x40]
        push dword ptr [esp + 0x40]
        push esi
        push ebx
        call coll_site                                   // ret 0x38
        pop  edx
        pop  ecx
        test eax, eax
        jz   recorded
        mov  [esp + 8 - 0xF4], ebx                       // the original runs now: give it its residue back
        mov  [esp + 8 - 0xD4], esi
        pop  esi
        pop  ebx
        jmp  dword ptr [g_coll]
    recorded:
        mov  dword ptr [esp + 8 - 0xF4], SENT0            // what the next call sees unless the stage writes there first
        mov  dword ptr [esp + 8 - 0xD4], SENT1
        lea  eax, [esp + 8]
        mov  g_lastE, eax
        pop  esi
        pop  ebx
        mov  eax, 1                                      // the caller does not use it
        ret  0x30
    }
}

static int cmp_first(const void* x, const void* y) { unsigned a = ((const Call*)x)->a[4], b = ((const Call*)y)->a[4]; return a < b ? -1 : a > b; }

// may the recorded calls run in any order? (disjoint particles, shared arrays)
static int independent(void)
{
    if (g_ncalls == 0) return 0;
    const Call* c0 = &g_calls[0]; unsigned base = c0->a[0] - PREC * c0->a[4];
    if (c0->a[1] == c0->a[2]) return 0;
    static Call* sorted; static unsigned cap;
    if (cap < g_ncalls) { free(sorted); sorted = (Call*)malloc(g_ncalls * sizeof(Call)); cap = sorted ? g_ncalls : 0; if (!sorted) return 0; }
    memcpy(sorted, g_calls, g_ncalls * sizeof(Call));
    qsort(sorted, g_ncalls, sizeof(Call), cmp_first);
    for (unsigned i = 0; i < g_ncalls; ++i) {
        const Call* c = &sorted[i];
        if (c->ctx != c0->ctx || c->a[1] != c0->a[1] || c->a[2] != c0->a[2] || c->a[0] - PREC * c->a[4] != base) return 0;
        for (int k = 6; k < 12; ++k) if (c->a[k] != c0->a[k]) return 0;
        if (i && sorted[i - 1].a[4] + sorted[i - 1].a[3] > c->a[4]) return 0;
    }
    return 1;
}

static unsigned long long fnv(unsigned long long h, const void* p, size_t n) { const unsigned char* b = (const unsigned char*)p; while (n--) { h ^= *b++; h *= 1099511628211ULL; } return h; }
// previous-state slots in use: the record's field +90 holds the slot it reads, and the collision overwrites it with the output slot, so this is taken
// from the input, once, before anything runs
static unsigned prev_slots(void)
{
    unsigned maxprev = 0;
    for (unsigned i = 0; i < g_ncalls; ++i)
        for (unsigned p = 0; p < g_calls[i].a[3]; ++p) { unsigned idx = *(const unsigned short*)(size_t)(g_calls[i].a[0] + PREC * p + 90); if (idx > maxprev) maxprev = idx; }
    return maxprev + 1;
}
static unsigned long long shared_hash(unsigned nprev)
{
    const Call* c0 = &g_calls[0]; unsigned long long h = 1469598103934665603ULL;
    h = fnv(h, c0->ctx, 0x40);
    for (int k = 6; k < 12; ++k) { const unsigned* l = (const unsigned*)(size_t)c0->a[k]; if (l && l[0] && l[1]) h = fnv(h, (const void*)(size_t)l[0], (size_t)l[1] * ELEM); }
    for (unsigned i = 0; i < g_ncalls; ++i) { const Call* c = &g_calls[i]; if (c->tri[0] && c->tri[1]) h = fnv(h, (const void*)(size_t)c->tri[0], (size_t)c->tri[1] * TRI); }
    return fnv(h, (const void*)(size_t)c0->a[2], (size_t)nprev * OUTREC);
}

static void run_serial(void) { for (unsigned i = 0; i < g_ncalls; ++i) run_call_part(&g_calls[i], 0, g_calls[i].a[3]); }

static void build_tasks(void)
{
    g_ntasks = 0;
    for (unsigned i = 0; i < g_ncalls; ++i)
        for (unsigned s = 0; s < g_calls[i].a[3]; s += CHUNK) {
            if (g_ntasks == g_captasks) { unsigned cap = g_captasks ? g_captasks * 2 : 8192; Task* n = (Task*)realloc(g_tasks, cap * sizeof(Task)); if (!n) { g_ntasks = 0; return; } g_tasks = n; g_captasks = cap; }
            Task* t = &g_tasks[g_ntasks++]; t->call = i; t->start = s; t->count = g_calls[i].a[3] - s < CHUNK ? g_calls[i].a[3] - s : CHUNK;
        }
}

// check mode: the stage has run the original (its result is in place, each call's input in g_snap). Keep that result aside, put the input back, run the
// step threaded, compare every byte with the original, then restore the original's result.
static void run_checked(int threads)
{
    size_t bytes = g_nsnap; unsigned char* ref = (unsigned char*)malloc(bytes ? bytes : 1);
    if (!ref || g_snap_bad) { free(ref); return; }
    for (unsigned i = 0; i < g_ncalls; ++i) { const Call* c = &g_calls[i]; size_t np = (size_t)c->a[3]; unsigned char* out = (unsigned char*)(size_t)(c->a[1] + OUTREC * c->a[4]);
        memcpy(ref + c->snap, (void*)(size_t)c->a[0], np * PREC); memcpy(ref + c->snap + np * PREC, out, np * OUTREC);
        memcpy((void*)(size_t)c->a[0], g_snap + c->snap, np * PREC); memcpy(out, g_snap + c->snap + np * PREC, np * OUTREC); }
    unsigned nprev = prev_slots(); unsigned long long h0 = shared_hash(nprev);
    count_fresh(ref);
    par_pool_run(task_fn, NULL, g_ntasks, threads);
    static unsigned* raw; static size_t capraw; size_t ntot = 0; for (unsigned i = 0; i < g_ncalls; ++i) ntot += g_calls[i].a[3];
    if (capraw < ntot * 2) { free(raw); raw = (unsigned*)malloc(ntot * 2 * sizeof(unsigned)); capraw = raw ? ntot * 2 : 0; }
    if (raw) { size_t q = 0; for (unsigned i = 0; i < g_ncalls; ++i) { const Call* c = &g_calls[i]; const unsigned char* o = (const unsigned char*)(size_t)(c->a[1] + OUTREC * c->a[4]);
        for (unsigned pp = 0; pp < c->a[3]; ++pp, o += OUTREC) { raw[q++] = *(const unsigned*)(o + 28); raw[q++] = *(const unsigned*)(o + 60); } } }
    resolve_pads();
    static unsigned diag_left = 40; size_t q = 0;
    unsigned long long h1 = shared_hash(nprev);
    unsigned long long bad = 0;
    for (unsigned i = 0; i < g_ncalls; ++i) { const Call* c = &g_calls[i]; size_t np = (size_t)c->a[3]; unsigned char* out = (unsigned char*)(size_t)(c->a[1] + OUTREC * c->a[4]);
        for (size_t p = 0; p < np; ++p) {
            const unsigned char* rr = ref + c->snap + p * PREC; const unsigned char* tr = (const unsigned char*)(size_t)(c->a[0] + PREC * p);
            const unsigned char* ro = ref + c->snap + np * PREC + p * OUTREC; const unsigned char* to = out + p * OUTREC;
            int b = 0;
            for (int k = 0; k < PREC; k += 4) if (memcmp(rr + k, tr + k, 4)) { ++g_diff_rec[k / 4]; b = 1; }
            for (int k = 0; k < OUTREC; k += 4) if (memcmp(ro + k, to + k, 4)) { ++g_diff_out[k / 4]; b = 1;
                if (k == 28 || k == 60) { if (memcmp(ro + k, to + k, 2)) ++g_diff_half[k == 60][0]; if (memcmp(ro + k + 2, to + k + 2, 2)) ++g_diff_half[k == 60][1]; } }
            if (b && raw && diag_left) { --diag_left;
                const unsigned char* rp = p ? ro - OUTREC : NULL;
                logf_("par/275: DIAG call %u/%u part %u/%u task-start %d: ref %08X %08X  raw %08X %08X  res %08X %08X  ref-prev %08X %08X  entry %08X %08X",
                      i, g_ncalls, (unsigned)p, (unsigned)np, (int)(p % CHUNK == 0), *(const unsigned*)(ro + 28), *(const unsigned*)(ro + 60), raw[q], raw[q + 1],
                      *(const unsigned*)(to + 28), *(const unsigned*)(to + 60), rp ? *(const unsigned*)(rp + 28) : 0, rp ? *(const unsigned*)(rp + 60) : 0, c->pad[0], c->pad[1]); }
            q += 2;
            if (b) ++bad;
        }
        memcpy((void*)(size_t)c->a[0], ref + c->snap, np * PREC); memcpy(out, ref + c->snap + np * PREC, np * OUTREC); }
    g_st.mism += bad; ++g_st.checked;
    if (h0 != h1) ++g_st.shared_bad;
    free(ref);
}

static void __fastcall stage_hook(void* ctx, void* edx, unsigned a1, unsigned a2, unsigned a3, unsigned a4, unsigned a5, unsigned a6, unsigned a7,
                                  unsigned a8, unsigned a9, unsigned a10, unsigned a11, unsigned a12, unsigned a13, unsigned a14)
{
    int threads = g_ctl->threads;
    unsigned short cw; __asm { fnstcw cw }
    if (!g_ctl->enabled || threads < 2 || (cw & 0x3F) != 0x3F || g_collect_tid) { g_stage(ctx, edx, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14); return; }
    LARGE_INTEGER t0, t1; QueryPerformanceCounter(&t0);
    g_ncalls = 0; g_nsnap = 0; g_snap_bad = 0;
    g_collect_tid = GetCurrentThreadId();
    g_stage(ctx, edx, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14);
    g_collect_tid = 0;
    unsigned parts = 0; for (unsigned i = 0; i < g_ncalls; ++i) parts += g_calls[i].a[3];
    int par = parts >= MIN_PARTS && independent();
    if (par) build_tasks();
    if (par && g_ntasks > 1) {
        if (g_check) run_checked(threads); else { par_pool_run(task_fn, NULL, g_ntasks, threads); resolve_pads(); }
        ++g_st.par_steps;
    } else if (!g_check) { run_serial(); resolve_pads(); }   // (in check mode the original already ran every call)
    if (g_check) {                                       // the carry the original left: last particle of the last call
        for (unsigned i = g_ncalls; i-- > 0; ) { const Call* c = &g_calls[i];
            if (c->a[3]) { const unsigned char* o = (const unsigned char*)(size_t)(c->a[1] + OUTREC * (c->a[4] + c->a[3] - 1)); g_carry[0] = *(const unsigned*)(o + 28); g_carry[1] = *(const unsigned*)(o + 60); break; } }
    }
    if (g_lastE) { *(volatile unsigned*)(g_lastE - 0xF4) = g_carry[0]; *(volatile unsigned*)(g_lastE - 0xD4) = g_carry[1]; g_lastE = NULL; }
    QueryPerformanceCounter(&t1);
    double us = (double)(t1.QuadPart - t0.QuadPart) * 1e6 / (double)g_freq.QuadPart;
    ++g_st.steps; g_st.calls += g_ncalls; g_st.parts += parts; g_st.us += us; if (par) g_st.us_par += us;
    DWORD now = GetTickCount();
    if (now - g_st.last >= 5000) {
        if (g_st.steps) logf_("par/275: collision stage %llu steps (%llu threaded, %d threads), %.0f packets / %.0f particles per step, %.2f ms per step",
                              g_st.steps, g_st.par_steps, threads, (double)g_st.calls / g_st.steps, (double)g_st.parts / g_st.steps, g_st.us / g_st.steps / 1000.0);
        if (g_check) { char b[512]; int n = 0; b[0] = 0;
            for (int k = 0; k < PREC / 4; ++k) if (g_diff_rec[k] && n < 480) n += snprintf(b + n, sizeof b - n, " rec+%d:%llu", k * 4, g_diff_rec[k]);
            for (int k = 0; k < OUTREC / 4; ++k) if (g_diff_out[k] && n < 480) n += snprintf(b + n, sizeof b - n, " out+%d:%llu", k * 4, g_diff_out[k]);
            if (n) logf_("par/275: CHECK differing dwords:%s (16-bit halves: +28 lo %llu hi %llu, +60 lo %llu hi %llu)", b, g_diff_half[0][0], g_diff_half[0][1], g_diff_half[1][0], g_diff_half[1][1]); }
        if (g_check) logf_("par/275: CHECK %llu steps re-run threaded against the original: %llu particle mismatches, %llu steps with shared input changed (both must be 0); %llu of %llu calls entered with residue other than the previous call's carry", g_st.checked, g_st.mism, g_st.shared_bad, g_pst.fresh, g_pst.calls);
        g_st.steps = g_st.par_steps = g_st.calls = g_st.parts = 0; g_st.us = g_st.us_par = 0; g_st.checked = 0; g_st.last = now;
    }
}

static int redirect_call(unsigned char* site, void* to)
{
    DWORD old; if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) return 0;
    *(int*)(site + 1) = (int)((unsigned char*)to - (site + 5));
    VirtualProtect(site, 5, old, &old); FlushInstructionCache(GetCurrentProcess(), site, 5);
    return 1;
}
static int call_to(const unsigned char* base, unsigned site, unsigned target) { return base[site] == 0xE8 && site + 5 + *(const int*)(base + site + 1) == target; }

void par_275_coll_install(unsigned char* base, const char* dir)
{
    static const unsigned char sig_stage[] = { 0x83, 0xEC, 0x14, 0x57, 0x33, 0xFF, 0x39, 0x7C, 0x24, 0x34, 0x89, 0x4C, 0x24, 0x08 };
    static const unsigned char sig_coll[]  = { 0x66, 0x8B, 0x44, 0x24, 0x10, 0x83, 0x05, 0x2C, 0xB1, 0x48, 0x10, 0x01 };   // relocated counter address: checked below
    char p[MAX_PATH * 2], v[8];
    g_base = base; QueryPerformanceFrequency(&g_freq);
    snprintf(p, sizeof(p), "%spar_275check.txt", dir);
    g_check = GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES || (GetEnvironmentVariableA("PXPAR_275CHECK", v, sizeof v) && v[0] == '1');
    snprintf(p, sizeof(p), "%spar_275serial.txt", dir);
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES || (GetEnvironmentVariableA("PXPAR_275SERIAL", v, sizeof v) && v[0] == '1')) { logf_("par/275: collision stays serial (par_275serial.txt / PXPAR_275SERIAL)"); return; }
    unsigned counter = (unsigned)(size_t)base + 0x48B12C;
    int ok = call_to(base, ST_SITE, ST_FN) && call_to(base, CO_SITE, CO_FN) && !memcmp(base + ST_FN, sig_stage, sizeof(sig_stage))
          && !memcmp(base + CO_FN, sig_coll, 7) && *(unsigned*)(base + CO_FN + 7) == counter && base[CO_FN + 11] == 0x01;
    if (!ok) { logf_("par/275: collision stage not as expected (signature mismatch) - stays serial"); return; }
    g_stage = (stage_fn)(base + ST_FN); g_coll = (coll_fn)(base + CO_FN);
    if (!redirect_call(base + CO_SITE, (void*)coll_thunk) || !redirect_call(base + ST_SITE, (void*)stage_hook)) { logf_("par/275: could not patch the collision stage"); return; }
    logf_("par/275: particle collision threaded (stage 0x%X, per-packet collision 0x%X, %d particles per task)%s", ST_FN, CO_FN, CHUNK,
          g_check ? " - CHECK MODE: the original runs, every step is re-run threaded and compared" : "");
}
