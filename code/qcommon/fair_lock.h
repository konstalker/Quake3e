#ifndef FAIR_LOCK_H
#define FAIR_LOCK_H

// FIFO ticket lock for the engine mutex. A plain recursive mutex gives no
// fairness: the render thread can release and immediately reacquire the
// lock between sections, starving the physics worker past its deadline.
// Ticket order guarantees the longest-waiting thread is served next.
//
// The lock itself is not recursive; the owner tracks recursion depth in
// thread-local storage (see Com_LockEngine in common.c). Sys_YieldCPU()
// and Sys_SleepUs() must be declared by the includer (qcommon.h).

#if defined(_MSC_VER)
#include <intrin.h>
#define FAIR_FETCH_ADD(p, v) ((unsigned)_InterlockedExchangeAdd((volatile long *)(p), (long)(v)))
#define FAIR_STORE(p, v)     ((void)_InterlockedExchange((volatile long *)(p), (long)(v)))
#define FAIR_LOAD(p)         ((unsigned)_InterlockedCompareExchange((volatile long *)(p), 0, 0))
#define FAIR_FENCE()         _ReadWriteBarrier()
#else
#define FAIR_FETCH_ADD(p, v) __atomic_fetch_add((p), (v), __ATOMIC_ACQ_REL)
#define FAIR_STORE(p, v)     __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define FAIR_LOAD(p)         __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define FAIR_FENCE()         __atomic_thread_fence(__ATOMIC_ACQUIRE)
#endif

typedef struct {
	unsigned	next;		// next ticket to hand out
	unsigned	serving;	// ticket currently allowed to enter
} fairLock_t;

static ID_INLINE unsigned FairLock_TakeTicket( fairLock_t *lock ) {
	return FAIR_FETCH_ADD( &lock->next, 1 );
}

static ID_INLINE void FairLock_WaitTurn( fairLock_t *lock, unsigned ticket ) {
	int spins = 0;
	while ( FAIR_LOAD( &lock->serving ) != ticket ) {
		if ( ++spins < 64 )
			Sys_YieldCPU();
		else
			Sys_SleepUs( 50 );
	}
	FAIR_FENCE();
}

static ID_INLINE void FairLock_Release( fairLock_t *lock, unsigned ticket ) {
	FAIR_STORE( &lock->serving, ticket + 1 );
}

#endif
