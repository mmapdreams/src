/* Poll-deadline regression: the HAL's timeouts must expire while cold. */
#include <stdint.h>
#include <stdio.h>

#define PWAIT 0
#define USEC_TO_NSEC(us) ((uint64_t)(us) * 1000)

int cold;
const char *panicstr;
int nowake;
uint64_t uptime_ns, waited_us;

/* The system clock advances only once clock interrupts run. */
uint64_t getnsecuptime(void) { return uptime_ns; }

void
delay(unsigned int us)
{
	waited_us += us;
	if (!cold && panicstr == NULL)
		uptime_ns += USEC_TO_NSEC(us);
}

int
tsleep_nsec(void *ident, int prio, const char *wmesg, uint64_t nsecs)
{
	(void)ident; (void)prio; (void)wmesg;
	waited_us += nsecs / 1000;
	uptime_ns += nsecs;
	return 0;
}

void ena_sleep_us(unsigned int);
uint64_t ena_poll_nsec(void);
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

int
main(void)
{
	check("running, 5ms steps", 3000000, 5000);
	check("running, 100us steps", 3000000, 100);

	cold = 1;
	check("cold, 5ms steps", 3100000, 5000);
	check("cold, 100us steps", 3000000, 100);
	cold = 0;

	check("running again after boot", 3000000, 5000);

	panicstr = "panic";
	check("after a panic", 3000000, 5000);
	panicstr = NULL;

	printf("failed=%d cases=6\n", failed);
	return failed != 0;
}
