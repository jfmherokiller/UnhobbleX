// par_pool.c - a small general worker pool: run tasks 0..n-1 of one function on the calling thread and helpers, tasks taken from a shared counter.
//
// The helpers run with the caller's x87 control word and MXCSR (precision, rounding and denormal modes decide the results of the PhysX code they run).
// One run at a time: a run that finds the pool busy (another thread inside par_pool_run) runs every task on its own thread, in order.
// Used by par_275_coll.c; the Cryostasis files keep their own pools (par_273_nbr.c), which also manage per-thread code copies.
#include <windows.h>
#include <emmintrin.h>
#include "par_pool.h"

#define POOL_MAXW 31

typedef struct PoolJob { par_task_fn fn; void* ctx; unsigned n; volatile LONG next; unsigned short cw; unsigned csr; } PoolJob;
typedef struct PoolWorker { HANDLE th, go, done; } PoolWorker;
static PoolWorker g_pw[POOL_MAXW]; static int g_npw;
static PoolJob* volatile g_pjob;
static volatile LONG g_busy;

static void pool_take(PoolJob* j)
{
    for (;;) { LONG i = InterlockedIncrement(&j->next) - 1; if ((unsigned)i >= j->n) return; j->fn(j->ctx, (unsigned)i); }
}
static DWORD WINAPI pool_main(LPVOID p)
{
    PoolWorker* w = (PoolWorker*)p;
    for (;;) {
        WaitForSingleObject(w->go, INFINITE);
        PoolJob* j = g_pjob;
        { unsigned short cw = j->cw; __asm { fldcw cw } _mm_setcsr(j->csr); }
        pool_take(j);
        SetEvent(w->done);
    }
}
static int pool_grow(int helpers)
{
    if (helpers > POOL_MAXW) helpers = POOL_MAXW;
    while (g_npw < helpers) {
        PoolWorker* w = &g_pw[g_npw];
        w->go = CreateEventA(NULL, FALSE, FALSE, NULL); w->done = CreateEventA(NULL, FALSE, FALSE, NULL);
        if (!w->go || !w->done) break;
        w->th = CreateThread(NULL, 1 << 20, pool_main, w, 0, NULL);
        if (!w->th) break;
        ++g_npw;
    }
    return helpers < g_npw ? helpers : g_npw;
}

int par_pool_run(par_task_fn fn, void* ctx, unsigned ntasks, int threads)
{
    if (ntasks == 0) return 0;
    if (threads < 2 || ntasks == 1 || InterlockedCompareExchange(&g_busy, 1, 0) != 0) {
        for (unsigned i = 0; i < ntasks; ++i) fn(ctx, i);
        return 1;
    }
    PoolJob j; j.fn = fn; j.ctx = ctx; j.n = ntasks; j.next = 0;
    { unsigned short cw; __asm { fnstcw cw } j.cw = cw; j.csr = _mm_getcsr(); }
    int helpers = pool_grow((int)(threads - 1 < (int)ntasks - 1 ? threads - 1 : (int)ntasks - 1));
    g_pjob = &j;
    for (int i = 0; i < helpers; ++i) SetEvent(g_pw[i].go);
    pool_take(&j);
    if (helpers) { HANDLE hs[POOL_MAXW]; for (int i = 0; i < helpers; ++i) hs[i] = g_pw[i].done; WaitForMultipleObjects((DWORD)helpers, hs, TRUE, INFINITE); }
    InterlockedExchange(&g_busy, 0);
    return helpers + 1;
}
