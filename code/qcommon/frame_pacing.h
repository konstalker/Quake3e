#ifndef FRAME_PACING_H
#define FRAME_PACING_H

// Keep the remainder in units of 1/rate microseconds. Integer deadlines
// then differ from the ideal fractional timeline by less than one us.
typedef struct {
	int64_t deadline;
	int rate, period, fraction, carry;
} framePacer_t;

static ID_INLINE void Frame_SetRate( framePacer_t *p, int milliHz, int64_t now ) {
	int rate = milliHz > 0 ? milliHz : 1000000; // historical 1 ms floor
	if ( rate > 2000000 )
		rate = 2000000;
	if ( p->rate == rate )
		return;
	p->rate = rate;
	p->deadline = now;
	p->period = 1000000000 / rate;
	p->fraction = 1000000000 % rate;
	p->carry = 0;
}

static ID_INLINE void Frame_Advance( framePacer_t *p, int64_t now ) {
	p->deadline += p->period;
	p->carry += p->fraction;
	if ( p->carry >= p->rate ) {
		p->carry -= p->rate;
		p->deadline++;
	}
	if ( p->deadline <= now ) {
		p->deadline = now + p->period;
		p->carry = p->fraction;
	}
}

static ID_INLINE int64_t Frame_NextStep( int64_t deadline, int64_t finished, int period ) {
	deadline += period;
	return deadline > finished ? deadline : finished + period;
}

// Learn how early to stop blocking from the actual wake-up error. A small
// positive error on every sleep is normal, not a reason to spin ever longer.
#define FRAME_GUARD_US 80
#ifdef _WIN32
#define FRAME_GUARD_MAX_US 1000 // fallback timers can round up to a whole ms
#else
#define FRAME_GUARD_MAX_US 400
#endif
static ID_INLINE int Frame_AdjustGuard( int guard, int requested, int64_t elapsed ) {
	int64_t over = elapsed - requested;
	if ( over < 0 )
		return guard;
	if ( over > guard / 2 )
		return over >= FRAME_GUARD_MAX_US / 2 ? FRAME_GUARD_MAX_US : (int)over * 2;
#ifdef _WIN32
	// After detecting a coarse timer, a wait rounded up to the next ms
	// tells us nothing about whether shorter waits would be accurate.
	if ( guard == FRAME_GUARD_MAX_US && requested % 1000 && elapsed / 1000 > requested / 1000 )
		return guard;
#endif
	// Decay even on a short frame with no sleep. Otherwise one late wake
	// could permanently disable blocking at high frame or command rates.
	return guard > FRAME_GUARD_US ? guard - 1 : guard;
}

static ID_INLINE int64_t Frame_WaitTail( int64_t deadline ) {
	int64_t now;
	while ( (now = Sys_Microseconds()) < deadline )
		Sys_YieldCPU();
	return now;
}

// Physics and render waits use different OS primitives and run concurrently.
// Keep their guard estimates separate; only the physics worker sleeps here.
static ID_INLINE void Frame_SleepUntil( int64_t deadline, qboolean background ) {
	static int guardUs = FRAME_GUARD_US;
	int64_t now = Sys_Microseconds();
	int64_t left = deadline - now;
	if ( left <= 0 )
		return;
	if ( background ) {
		Sys_SleepUs( (int)left );
		return;
	}
	if ( left > guardUs ) {
		int timeout = (int)(left - guardUs);
		Sys_SleepUs( timeout );
		guardUs = Frame_AdjustGuard( guardUs, timeout, Sys_Microseconds() - now );
	} else {
		guardUs = Frame_AdjustGuard( guardUs, 0, 0 );
	}
	Frame_WaitTail( deadline );
}

#define FRAME_PACKET_GUARD_US 250

static ID_INLINE int64_t Frame_PacketDeadline( int64_t deadline, int64_t now, int64_t pollGap ) {
	// A blocking present can leave no spare time on every frame. Reserve
	// 2.5% of the poll interval (100 us to 1 ms) to keep up with incoming
	// snapshots, instead of limiting expensive packets to one per frame.
	int64_t allowance = MIN( 1000, MAX( 100, pollGap / 40 ) );
	return MAX( deadline - FRAME_PACKET_GUARD_US, now + allowance );
}

// Stop starting new packet batches near the deadline. The last sleep is
// timed separately so packet handling cannot train the OS wake-up guard.
static ID_INLINE int64_t Frame_Wait( int64_t deadline, int chunkUs, qboolean background,
	void (*pump)(void), void (*pollNet)(int) ) {
	static int guardUs = FRAME_GUARD_US;
	qboolean polled = qfalse;
	int64_t now = Sys_Microseconds();
	while ( now < deadline ) {
		int64_t target, start;
		int timeout;
		if ( background ) {
			if ( pollNet )
				pollNet( (int)(deadline - now) );
			else
				Sys_SleepUs( (int)(deadline - now) );
			polled = qtrue;
			now = Sys_Microseconds();
			continue;
		}
		if ( deadline - now <= guardUs ) {
			guardUs = Frame_AdjustGuard( guardUs, 0, 0 );
			break;
		}
		if ( deadline - now > chunkUs ) {
			pump();
			now = Sys_Microseconds();
		}
		target = deadline - guardUs;
#ifndef _WIN32
		// Keep select wakeups for longer waits. Winsock select cannot
		// reliably sleep for fractional milliseconds.
		if ( pollNet && target - now > 1000 ) {
			int64_t budget = target - now - FRAME_PACKET_GUARD_US;
			pollNet( budget > chunkUs ? chunkUs : (int)budget );
			polled = qtrue;
			now = Sys_Microseconds();
			continue;
		}
#endif
		if ( pollNet && (!polled || deadline - now > FRAME_PACKET_GUARD_US) ) {
			pollNet( 0 );
			polled = qtrue;
			now = Sys_Microseconds();
		}
		if ( now >= target )
			break;
		timeout = target - now > chunkUs ? chunkUs : (int)(target - now);
		start = now;
		Sys_SleepUs( timeout );
		now = Sys_Microseconds();
		// Measure the final sleep. Whole-ms chunks can be very accurate
		// even when the OS rounds a short fractional timeout up.
		if ( now >= target ) {
			guardUs = Frame_AdjustGuard( guardUs, timeout, now - start );
			break;
		}
	}
	if ( pollNet && !polled )
		pollNet( 0 );
	return Frame_WaitTail( deadline );
}

#endif
