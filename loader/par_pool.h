// par_pool.h - small general worker pool (par_pool.c)
#ifndef PAR_POOL_H
#define PAR_POOL_H

typedef void (*par_task_fn)(void* ctx, unsigned task);

// Runs fn(ctx, 0..ntasks-1) on the calling thread and up to threads-1 helpers (the caller's x87 control word and MXCSR are copied to them) and returns
// once all are done. Tasks are taken in no particular order, so they must be independent. Returns the number of threads used (1 = ran serially).
int par_pool_run(par_task_fn fn, void* ctx, unsigned ntasks, int threads);

#endif
