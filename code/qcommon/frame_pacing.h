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

// Avoid a full millisecond of spinning for every input step. Windowed
// waits sleep through the coarse part; minimized waits have no active tail.
// The guard adapts to the OS sleep overshoot: it grows when sleeps wake
// late (coarse timers) and slowly decays back when they are accurate.
#define FRAME_GUARD_US 80
#define FRAME_GUARD_MAX_US 400
static ID_INLINE void Frame_SleepUntil( int64_t deadline, qboolean background ) {
	static int guardUs = FRAME_GUARD_US;
	int64_t left = deadline - Sys_Microseconds();
	if ( left <= 0 )
		return;
	if ( background ) {
		Sys_SleepUs( (int)left );
		return;
	}
	if ( left > guardUs ) {
		int64_t target = deadline - guardUs;
		int64_t over;
		Sys_SleepUs( (int)( left - guardUs ) );
		over = Sys_Microseconds() - target;
		if ( over > 0 ) {
			guardUs += (int)( over / 2 ) + 1;
			if ( guardUs > FRAME_GUARD_MAX_US )
				guardUs = FRAME_GUARD_MAX_US;
		} else if ( guardUs > FRAME_GUARD_US ) {
			guardUs--;
		}
	}
	while ( Sys_Microseconds() < deadline )
		Sys_YieldCPU();
}

// A missed deadline, short remainder, timedemo or blocking present must
// never skip inbound UDP. The event pump only services OS and loopback.
static ID_INLINE int64_t Frame_Wait( int64_t deadline, int chunkUs, qboolean background,
	void (*pump)(void), void (*pollNet)(int) ) {
	qboolean polled = qfalse;
	for ( ;; ) {
		int64_t remaining = deadline - Sys_Microseconds();
		if ( remaining <= FRAME_GUARD_US )
			break;
		if ( background ) {
			pollNet( (int)remaining );
		} else {
			if ( remaining > chunkUs ) {
				pump();
				// Input, commands or lock contention may exhaust the budget.
				remaining = deadline - Sys_Microseconds();
				if ( remaining <= FRAME_GUARD_US )
					break;
			}
#ifdef _WIN32
			// Winsock select cannot reliably sleep for fractional milliseconds.
			pollNet( 0 );
			remaining = deadline - Sys_Microseconds() - FRAME_GUARD_US;
			if ( remaining > 0 )
				Sys_SleepUs( remaining > chunkUs ? chunkUs : (int)remaining );
#else
			remaining -= FRAME_GUARD_US;
			pollNet( remaining > chunkUs ? chunkUs : (int)remaining );
#endif
		}
		polled = qtrue;
	}
	if ( !polled )
		pollNet( 0 );
	Frame_SleepUntil( deadline, background );
	return Sys_Microseconds();
}

#endif
