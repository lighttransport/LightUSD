// SPDX-License-Identifier: Apache-2.0
// C11 threads on top of pthreads, for ThreadSanitizer builds only: it
// intercepts pthread calls but not glibc's thrd_create. glibc's C11 types are
// layout-compatible with the pthread types used here.
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <threads.h>
struct a { thrd_start_t f; void *p; };
static void *tramp(void *v) { struct a x = *(struct a *)v; free(v); return (void *)(intptr_t)x.f(x.p); }
int thrd_create(thrd_t *t, thrd_start_t f, void *p) { struct a *x = malloc(sizeof *x); x->f = f; x->p = p; return pthread_create((pthread_t *)t, 0, tramp, x) ? thrd_error : thrd_success; }
int thrd_join(thrd_t t, int *r) { void *v; if (pthread_join((pthread_t)t, &v)) return thrd_error; if (r) *r = (int)(intptr_t)v; return thrd_success; }
int mtx_init(mtx_t *m, int k) { (void)k; return pthread_mutex_init((pthread_mutex_t *)m, 0) ? thrd_error : thrd_success; }
int mtx_lock(mtx_t *m) { return pthread_mutex_lock((pthread_mutex_t *)m) ? thrd_error : thrd_success; }
int mtx_unlock(mtx_t *m) { return pthread_mutex_unlock((pthread_mutex_t *)m) ? thrd_error : thrd_success; }
void mtx_destroy(mtx_t *m) { pthread_mutex_destroy((pthread_mutex_t *)m); }
int cnd_init(cnd_t *c) { return pthread_cond_init((pthread_cond_t *)c, 0) ? thrd_error : thrd_success; }
int cnd_wait(cnd_t *c, mtx_t *m) { return pthread_cond_wait((pthread_cond_t *)c, (pthread_mutex_t *)m) ? thrd_error : thrd_success; }
int cnd_signal(cnd_t *c) { return pthread_cond_signal((pthread_cond_t *)c) ? thrd_error : thrd_success; }
int cnd_broadcast(cnd_t *c) { return pthread_cond_broadcast((pthread_cond_t *)c) ? thrd_error : thrd_success; }
void cnd_destroy(cnd_t *c) { pthread_cond_destroy((pthread_cond_t *)c); }
void call_once(once_flag *f, void (*fn)(void)) { pthread_once((pthread_once_t *)f, fn); }
