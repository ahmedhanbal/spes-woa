/* pthread mutex/cond subset for freedreno on Windows (SRW locks via fd_wddm.c). */
#ifndef _SPESGPU_PTHREAD_H_
#define _SPESGPU_PTHREAD_H_
#ifdef __cplusplus
extern "C" {
#endif
typedef struct { void *p; } pthread_mutex_t;
typedef struct { void *p; } pthread_cond_t;
#define PTHREAD_MUTEX_INITIALIZER { 0 }
#define PTHREAD_COND_INITIALIZER { 0 }
int fd_wddm_mutex_lock(pthread_mutex_t *m);
int fd_wddm_mutex_unlock(pthread_mutex_t *m);
int fd_wddm_cond_wait(pthread_cond_t *c, pthread_mutex_t *m);
int fd_wddm_cond_broadcast(pthread_cond_t *c);
/* Turnip: submit_mutex is never locked recursively; the clock is always QueryPerformanceCounter */
struct timespec;
typedef struct { int unused; } pthread_condattr_t;
int fd_wddm_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *abstime);
static inline int pthread_mutex_init(pthread_mutex_t *m, const void *attr) { (void)attr; m->p = 0; return 0; }
static inline int pthread_mutex_destroy(pthread_mutex_t *m) { (void)m; return 0; }
static inline int pthread_condattr_init(pthread_condattr_t *a) { a->unused = 0; return 0; }
static inline int pthread_condattr_setclock(pthread_condattr_t *a, int clock) { (void)a; (void)clock; return 0; }
static inline int pthread_condattr_destroy(pthread_condattr_t *a) { (void)a; return 0; }
static inline int pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *a) { (void)a; c->p = 0; return 0; }
static inline int pthread_cond_destroy(pthread_cond_t *c) { (void)c; return 0; }
#define pthread_cond_timedwait(c, m, t) fd_wddm_cond_timedwait(c, m, t)
#define pthread_mutex_lock(m) fd_wddm_mutex_lock(m)
#define pthread_mutex_unlock(m) fd_wddm_mutex_unlock(m)
#define pthread_cond_wait(c, m) fd_wddm_cond_wait(c, m)
#define pthread_cond_broadcast(c) fd_wddm_cond_broadcast(c)
#ifdef __cplusplus
}
#endif
#endif
