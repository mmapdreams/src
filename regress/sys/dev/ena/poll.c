/*
 * Poll-deadline regression: the HAL's timeouts must expire while cold, and
 * must not expire early because the kernel was late.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>

#define PWAIT 0
#define PZERO 0
#define USEC_TO_NSEC(us) ((uint64_t)(us) * 1000)

struct mutex { int held; };

int cold;
const char *panicstr;
int nowake;
uint64_t waited_us;

/*
 * Two clocks.  The timecounter reads the time that has passed.  The system
 * clock is what hardclock last made of it: it stands still during
 * autoconfiguration, after a panic and for as long as hardclock is held
 * off, and catches up at once when hardclock runs again.
 */
uint64_t counter_ns, uptime_ns;
int held_off;
unsigned int clock_reads;

static void
pass(uint64_t ns)
{
	counter_ns += ns;
	if (!cold && panicstr == NULL && !held_off)
		uptime_ns = counter_ns;
}

uint64_t getnsecuptime(void) { return uptime_ns; }
uint64_t nsecuptime(void) { clock_reads++; return counter_ns; }

void
delay(unsigned int us)
{
	waited_us += us;
	pass(USEC_TO_NSEC(us));
}

int
tsleep_nsec(void *ident, int prio, const char *wmesg, uint64_t nsecs)
{
	(void)ident; (void)prio; (void)wmesg;
	waited_us += nsecs / 1000;
	pass(nsecs);
	return 0;
}

/*
 * A sleep on a wait-event.  It returns at once while cold.  Otherwise it
 * is ended by the signal, when the case has one come, or by its timeout:
 * after the time asked for, or early, when the ticks hardclock missed
 * come all at once.
 */
unsigned int sleeps, signal_at, *sleep_done;
uint64_t early_ns;

int
msleep_nsec(const volatile void *ident, struct mutex *mtx, int prio,
    const char *wmesg, uint64_t nsecs)
{
	(void)ident; (void)prio; (void)wmesg;
	sleeps++;
	if (!mtx->held)
		return EINVAL;
	if (cold || panicstr != NULL)
		return 0;
	if (sleeps == signal_at) {
		pass(USEC_TO_NSEC(100));
		*sleep_done = 1;
		return 0;
	}
	if (early_ns != 0 && sleeps == 1) {
		pass(early_ns);
		held_off = 0;
		pass(0);
		return EWOULDBLOCK;
	}
	pass(nsecs);
	return EWOULDBLOCK;
}

void mtx_enter(struct mutex *mtx) { mtx->held++; }
void mtx_leave(struct mutex *mtx) { mtx->held--; }
void wakeup(void *ident) { (void)ident; }

void ena_sleep_us(unsigned int);
uint64_t ena_poll_nsec(void);
void ena_wait_event(const volatile void *, struct mutex *, unsigned int *,
    unsigned int);
#include "driver.c"
#include "plat.h"

/*
 * Wait for something that never happens, as wait_for_reset_state() and the
 * polled admin completion do: sleep between tries until the deadline.
 * Returns the time waited, or 0 if the deadline was never reached.
 */
static uint64_t
poll_us(unsigned int timeout_us, unsigned int step_us)
{
	uint64_t deadline = ENA_GET_SYSTEM_TIMEOUT(timeout_us);

	waited_us = 0;
	while (!ENA_TIME_EXPIRE(deadline)) {
		if (waited_us > 100 * (uint64_t)timeout_us)
			return 0;
		ena_sleep_us(step_us);
		/* hardclock runs again after the first try */
		held_off = 0;
		pass(0);
	}
	return waited_us;
}

static int failed;

static void
check(const char *name, unsigned int timeout_us, unsigned int step_us)
{
	uint64_t w = poll_us(timeout_us, step_us);
	int ok = w >= timeout_us && w <= (uint64_t)timeout_us + 2 * step_us;

	printf("%s: %s waited=%lluus timeout=%uus\n", name,
	    ok ? "PASS" : "FAIL", (unsigned long long)w, timeout_us);
	if (!ok)
		failed++;
}

/* hardclock has been held off for this long when the wait begins. */
static void
hold_off(uint64_t ns)
{
	held_off = 1;
	pass(ns);
}

/*
 * Wait for an admin command's completion as the HAL does.  The signal
 * comes during the signal'th sleep, if at all.  Returns the time the wait
 * took and leaves the number of sleeps in sleeps.
 */
static uint64_t
wait_us(unsigned int timeout_us, unsigned int signal, uint64_t early)
{
	ena_wait_event_t we = { { 0 }, 0 };
	uint64_t t0 = counter_ns;

	sleeps = 0;
	signal_at = signal;
	early_ns = early;
	sleep_done = &we.done;
	ENA_WAIT_EVENT_WAIT(we, timeout_us);
	if (we.mtx.held != 0 || we.done != 0)
		return UINT64_MAX;
	return (counter_ns - t0) / 1000;
}

static void
check_wait(const char *name, uint64_t w, uint64_t min_us, uint64_t max_us,
    unsigned int max_sleeps)
{
	int ok = w >= min_us && w <= max_us && sleeps <= max_sleeps;

	printf("%s: %s waited=%lluus sleeps=%u\n", name, ok ? "PASS" : "FAIL",
	    (unsigned long long)w, sleeps);
	if (!ok)
		failed++;
}

int
main(void)
{
	check("running, 5ms steps", 3000000, 5000);
	check("running, 100us steps", 3000000, 100);

	cold = 1;
	check("cold, 5ms steps", 3100000, 5000);
	check("cold, 100us steps", 3000000, 100);
	cold = 0;
	pass(0);

	check("running again after boot", 3000000, 5000);

	panicstr = "panic";
	check("after a panic", 3000000, 5000);
	panicstr = NULL;
	pass(0);

	/*
	 * A deadline set while hardclock is held off has not passed when
	 * the system clock makes up the time it was behind.
	 */
	hold_off(USEC_TO_NSEC(4100000));
	check("hardclock held off 4.1s, 5ms steps", 3000000, 5000);
	hold_off(USEC_TO_NSEC(62000000));
	check("hardclock held off 62s, 100us steps", 3000000, 100);

	/* The wait for the admin interrupt. */
	check_wait("wait, never signalled", wait_us(3000000, 0, 0), 3000000,
	    3020000, 2);
	check_wait("wait, signalled", wait_us(3000000, 1, 0), 100, 100, 1);
	hold_off(USEC_TO_NSEC(4100000));
	check_wait("wait cut short after 110ms by late ticks",
	    wait_us(3000000, 0, USEC_TO_NSEC(110000)), 3000000, 3020000, 3);
	hold_off(USEC_TO_NSEC(4100000));
	check_wait("wait cut short, then signalled",
	    wait_us(3000000, 2, USEC_TO_NSEC(110000)), 110100, 110100, 2);
	cold = 1;
	check_wait("wait while cold: one attempt", wait_us(3000000, 0, 0), 0,
	    0, 1);
	cold = 0;
	pass(0);
	panicstr = "panic";
	check_wait("wait after a panic: one attempt", wait_us(3000000, 0, 0),
	    0, 0, 1);
	panicstr = NULL;

	printf("failed=%d cases=14\n", failed);
	return failed != 0;
}
