/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_MSVC_PTHREAD_H
#define LUME_MSVC_PTHREAD_H
#include <windows.h>

/* Only the default, nonrecursive mutex calls used by FrameIngress. */
typedef SRWLOCK pthread_mutex_t;
static inline int pthread_mutex_init(pthread_mutex_t* lock, const void* attrs) {
    (void)attrs;
    InitializeSRWLock(lock);
    return 0;
}
static inline void pthread_mutex_lock(pthread_mutex_t* lock) { AcquireSRWLockExclusive(lock); }
static inline void pthread_mutex_unlock(pthread_mutex_t* lock) { ReleaseSRWLockExclusive(lock); }
static inline void pthread_mutex_destroy(pthread_mutex_t* lock) { (void)lock; }
#endif
