/* Watchdog regression: execute ENA negotiation and tick with fake time. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define BIT(n) (1U << (n))
#define SEC_TO_NSEC(n) ((uint64_t)(n) * 1000000000ULL)
#define ENA_DEVNAME(sc) "ena-test"
#define ENA_TX_STALL_TICKS 6
#define ENA_RX_INTR_USECS 20
#define ENA_TX_INTR_USECS 64
#define MSEC_TO_NSEC(n) ((uint64_t)(n) * 1000000ULL)
#define ENA_HW_HINTS_NO_TIMEOUT 0xFFFF
enum {
	ENA_ADMIN_LINK_CHANGE = 0,
	ENA_ADMIN_FATAL_ERROR = 1,
	ENA_ADMIN_WARNING = 2,
	ENA_ADMIN_KEEP_ALIVE = 4
};
struct ena_com_dev {
	bool admin_dead;
	uint16_t intr_delay_resolution;
};
struct ena_admin_aenq_entry {
	int unused;
};
struct ena_eth_io_intr_reg {
	unsigned int rx_delay, tx_delay;
};
/* The model's queue: its completion queue and its send queue in one. */
struct ena_queue {
	unsigned int eq_tx_prod, eq_tx_cons, eq_tx_stall_ticks;
	uint64_t eq_tx_completions, eq_tx_stall_last;
	struct ena_queue *eq_ifq, *eq_tx_cq;
	unsigned int cq_pending, oactive, restarts, unmasks, reaps;
};
struct ena_softc {
	struct ena_com_dev *sc_ena_dev;
	struct ena_queue *sc_queues;
	unsigned int sc_nqueues, sc_admin_up;
	int sc_admin_initialized, sc_up, sc_recover, sc_reset_task, sc_tick;
	int sc_aenq_mtx;
	unsigned int sc_rx_intr_delay, sc_tx_intr_delay;
	void *sc_reset_tq;
	uint64_t sc_keep_alive_ts, sc_keep_alive_timeout;
};
struct ena_com_dev_get_features_ctx {
	struct {
		uint32_t supported_groups;
	} aenq;
	struct {
		uint16_t driver_watchdog_timeout;
	} hw_hints;
};
static struct ena_com_dev_get_features_ctx offered;
static uint32_t enabled_groups;
static uint64_t fake_time;
static unsigned int resets, timer_arms;
static int ena_aenq_handlers;
/* Interrupt moderation: offered or not, its unit, the query's answer. */
static bool moder_offered;
static uint16_t moder_resolution;
static int moder_rc;

static int
ena_com_validate_version(struct ena_com_dev *d)
{
	(void)d;
	return 0;
}

static int
ena_com_get_dma_width(struct ena_com_dev *d)
{
	(void)d;
	return 48;
}

static int
ena_com_admin_init(struct ena_com_dev *d, int *h)
{
	(void)d;
	(void)h;
	return 0;
}

static int
ena_dev_present(struct ena_softc *sc)
{
	(void)sc;
	return 1;
}

static bool
ena_com_get_admin_running_state(struct ena_com_dev *d)
{
	return !d->admin_dead;
}

static void
ena_com_set_admin_polling_mode(struct ena_com_dev *d, bool on)
{
	(void)d;
	(void)on;
}

static void
ena_config_host_info(struct ena_softc *sc)
{
	(void)sc;
}

static int
ena_com_get_dev_attr_feat(
    struct ena_com_dev *d, struct ena_com_dev_get_features_ctx *feat)
{
	(void)d;
	*feat = offered;
	return 0;
}

/* As the HAL: a device without the feature is not an error. */
static int
ena_com_init_interrupt_moderation(struct ena_com_dev *d)
{
	if (moder_rc != 0)
		return moder_rc;
	if (moder_offered)
		d->intr_delay_resolution = moder_resolution;
	return 0;
}

static bool
ena_com_interrupt_moderation_supported(struct ena_com_dev *d)
{
	(void)d;
	return moder_offered;
}

static int
ena_com_set_aenq_config(struct ena_com_dev *d, uint32_t groups)
{
	(void)d;
	enabled_groups = groups;
	return 0;
}

static void
ena_config_llq(struct ena_softc *sc, struct ena_com_dev_get_features_ctx *feat)
{
	(void)sc;
	(void)feat;
}

static uint64_t
getnsecuptime(void)
{
	return fake_time;
}

static void
task_add(void *tq, int *task)
{
	(void)tq;
	(void)task;
	resets++;
}

static void
timeout_add_sec(int *t, int sec)
{
	(void)t;
	(void)sec;
	timer_arms++;
}

/*
 * The event queue: keep-alives the device has written and nobody has
 * taken.  Taking them hands each to the driver's handler, as the HAL
 * does, and must happen under the driver's mutex whoever does it.
 */
static unsigned int aenq_keep_alives, aenq_calls, aenq_unlocked, aenq_held;

void ena_aenq_keep_alive(void *, struct ena_admin_aenq_entry *);
void mtx_enter(int *);
void mtx_leave(int *);
void ena_com_aenq_intr_handler(struct ena_com_dev *, void *);
void ena_com_admin_q_comp_intr_handler(struct ena_com_dev *);
unsigned int atomic_load_int(unsigned int *);
void membar_consumer(void);
void membar_sync(void);
int ena_txeof(struct ena_queue *);
int ifq_is_oactive(struct ena_queue *);
void ifq_restart(struct ena_queue *);
void ena_com_update_intr_reg(struct ena_eth_io_intr_reg *, unsigned int,
    unsigned int, bool, bool);
void ena_com_unmask_intr(struct ena_queue *, struct ena_eth_io_intr_reg *);

void
mtx_enter(int *mtx)
{
	(void)mtx;
	aenq_held++;
}

void
mtx_leave(int *mtx)
{
	(void)mtx;
	aenq_held--;
}

void
ena_com_aenq_intr_handler(struct ena_com_dev *d, void *data)
{
	struct ena_admin_aenq_entry e = { 0 };

	(void)d;
	aenq_calls++;
	if (aenq_held != 1)
		aenq_unlocked++;
	while (aenq_keep_alives > 0) {
		aenq_keep_alives--;
		ena_aenq_keep_alive(data, &e);
	}
}

void
ena_com_admin_q_comp_intr_handler(struct ena_com_dev *d)
{
	(void)d;
}

unsigned int
atomic_load_int(unsigned int *p)
{
	return *p;
}

void
membar_consumer(void)
{
}

void
membar_sync(void)
{
}

/* Reap what the device has completed, as the driver's ena_txeof() does. */
int
ena_txeof(struct ena_queue *eq)
{
	unsigned int n = eq->cq_pending;

	eq->reaps++;
	eq->cq_pending = 0;
	eq->eq_tx_cons += n;
	eq->eq_tx_completions += n;
	return n;
}

int
ifq_is_oactive(struct ena_queue *ifq)
{
	return ifq->oactive;
}

void
ifq_restart(struct ena_queue *ifq)
{
	ifq->oactive = 0;
	ifq->restarts++;
}

void
ena_com_update_intr_reg(struct ena_eth_io_intr_reg *reg, unsigned int rx,
    unsigned int tx, bool unmask, bool no_moderation)
{
	(void)unmask;
	(void)no_moderation;
	reg->rx_delay = rx;
	reg->tx_delay = tx;
}

void
ena_com_unmask_intr(struct ena_queue *cq, struct ena_eth_io_intr_reg *reg)
{
	(void)reg;
	cq->unmasks++;
}

/* The driver's event handlers do not use the event they are given. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "driver.c"
#pragma GCC diagnostic pop

static struct ena_com_dev dev;
static struct ena_queue queue;
static struct ena_softc sc;

static void
offer(bool keep_alive, uint16_t hint)
{
	memset(&offered, 0, sizeof(offered));
	offered.aenq.supported_groups = BIT(ENA_ADMIN_LINK_CHANGE);
	if (keep_alive)
		offered.aenq.supported_groups |= BIT(ENA_ADMIN_KEEP_ALIVE);
	offered.hw_hints.driver_watchdog_timeout = hint;
}

static int
run_ns(const char *name, bool keep_alive, uint16_t hint, uint64_t ns,
    bool tx_stalled, unsigned int expected)
{
	struct ena_com_dev_get_features_ctx feat;
	unsigned int i, ticks = tx_stalled ? ENA_TX_STALL_TICKS : 1;
	int bad;

	memset(&dev, 0, sizeof(dev));
	memset(&queue, 0, sizeof(queue));
	memset(&sc, 0, sizeof(sc));
	queue.eq_ifq = queue.eq_tx_cq = &queue;
	aenq_keep_alives = aenq_calls = aenq_unlocked = 0;

	offer(keep_alive, hint);
	sc.sc_ena_dev = &dev;
	sc.sc_queues = &queue;
	sc.sc_nqueues = 1;
	sc.sc_up = 1;
	sc.sc_reset_tq = &dev;
	queue.eq_tx_prod = tx_stalled ? 1 : 0;
	resets = timer_arms = 0;
	fake_time = 0;
	if (ena_admin_init(&sc, &feat) != 0)
		return 1;
	fake_time = ns;
	for (i = 0; i < ticks; i++)
		ena_tick(&sc);
	bad = resets != expected;
	if ((enabled_groups & BIT(ENA_ADMIN_KEEP_ALIVE)) !=
	    (keep_alive ? BIT(ENA_ADMIN_KEEP_ALIVE) : 0))
		bad = 1;
	if (expected == 0 && timer_arms != ticks)
		bad = 1;
	printf("%s: %s groups=0x%x hint=%u now_ns=%llu resets=%u expected=%u "
	       "arms=%u\n",
	    name, bad ? "FAIL" : "PASS", enabled_groups, hint,
	    (unsigned long long)ns, resets, expected, timer_arms);
	return bad;
}

static int
run_case(const char *name, bool keep_alive, uint16_t hint, unsigned int ms,
    bool tx_stalled, unsigned int expected)
{
	return run_ns(
	    name, keep_alive, hint, MSEC_TO_NSEC(ms), tx_stalled, expected);
}

/* Reset path: ena_admin_init again, then ena_up refreshes the timestamp. */
static int
run_reinit(void)
{
	struct ena_com_dev_get_features_ctx feat;
	unsigned int r[4];
	int bad;

	memset(&sc, 0, sizeof(sc));
	sc.sc_ena_dev = &dev;
	sc.sc_queues = &queue;
	sc.sc_nqueues = 1;
	sc.sc_up = 1;
	sc.sc_reset_tq = &dev;
	memset(&queue, 0, sizeof(queue));
	resets = timer_arms = 0;

	offer(true, 2000);
	fake_time = 0;
	ena_admin_init(&sc, &feat);
	fake_time = MSEC_TO_NSEC(2001);
	ena_tick(&sc);
	r[0] = resets;
	offer(false, 2000);
	ena_admin_init(&sc, &feat);
	sc.sc_keep_alive_ts = fake_time;
	fake_time += MSEC_TO_NSEC(60000);
	ena_tick(&sc);
	r[1] = resets;
	offer(true, 0);
	ena_admin_init(&sc, &feat);
	sc.sc_keep_alive_ts = fake_time;
	fake_time += SEC_TO_NSEC(6);
	ena_tick(&sc);
	r[2] = resets;
	fake_time += 1;
	ena_tick(&sc);
	r[3] = resets;
	bad = !(r[0] == 1 && r[1] == 1 && r[2] == 1 && r[3] == 2);
	printf("reset reinit KA 2s -> absent -> default: %s resets=%u,%u,%u,%u "
	       "expected=1,1,1,2\n",
	    bad ? "FAIL" : "PASS", r[0], r[1], r[2], r[3]);
	return bad;
}

/*
 * The intervals between interrupts are the driver's, counted in the unit
 * the device reports, and none for a device without interrupt moderation.
 */
static int
run_moder(const char *name, bool offered, uint16_t resolution, int rc,
    unsigned int rx, unsigned int tx)
{
	struct ena_com_dev_get_features_ctx feat;
	int bad;

	offer(false, 0);
	moder_offered = offered;
	moder_resolution = resolution;
	moder_rc = rc;
	bad = ena_admin_init(&sc, &feat) != 0 || sc.sc_rx_intr_delay != rx ||
	    sc.sc_tx_intr_delay != tx;
	moder_offered = false;
	moder_rc = 0;
	printf("%s: %s rx=%u tx=%u expected=%u,%u\n", name,
	    bad ? "FAIL" : "PASS", sc.sc_rx_intr_delay, sc.sc_tx_intr_delay,
	    rx, tx);
	return bad;
}

/* An admin command timed out while the datapath runs on. */
static int
run_admin_dead(void)
{
	int bad;

	bad = run_case("admin queue running", false, 0, 1000, false, 0);
	dev.admin_dead = true;
	resets = timer_arms = 0;
	ena_tick(&sc);
	bad |= resets != 1;
	printf("admin queue stopped while running: %s resets=%u expected=1\n",
	    bad ? "FAIL" : "PASS", resets);
	return bad;
}

/* A running interface with one queue, the keep-alive limit in ms. */
static void
start(uint16_t hint)
{
	struct ena_com_dev_get_features_ctx feat;

	memset(&dev, 0, sizeof(dev));
	memset(&queue, 0, sizeof(queue));
	memset(&sc, 0, sizeof(sc));
	queue.eq_ifq = queue.eq_tx_cq = &queue;
	aenq_keep_alives = aenq_calls = aenq_unlocked = 0;
	resets = timer_arms = 0;
	fake_time = 0;
	offer(hint != 0xffff, hint);
	sc.sc_ena_dev = &dev;
	sc.sc_queues = &queue;
	sc.sc_nqueues = 1;
	sc.sc_up = sc.sc_admin_up = 1;
	sc.sc_reset_tq = &dev;
	ena_admin_init(&sc, &feat);
}

static int
verdict(const char *name, int ok)
{
	printf("%s: %s resets=%u arms=%u events left=%u stamp=%llu "
	    "now=%llu\n", name, ok ? "PASS" : "FAIL", resets, timer_arms,
	    aenq_keep_alives, (unsigned long long)sc.sc_keep_alive_ts,
	    (unsigned long long)fake_time);
	return !ok;
}

/*
 * The kernel was late: the tick runs before the admin interrupt that has
 * been pending for as long, and the keep-alives of that time are still in
 * the event queue.  The device is alive and must not be reset.
 */
static int
run_late(const char *name, uint64_t late, unsigned int waiting)
{
	int ok;

	start(0);
	fake_time = late;
	aenq_keep_alives = waiting;
	ena_tick(&sc);
	ok = resets == 0 && timer_arms == 1 && aenq_keep_alives == 0 &&
	    aenq_unlocked == 0 && sc.sc_keep_alive_ts == late;
	return verdict(name, ok);
}

/* After such a tick the device has one more limit to be heard from. */
static int
run_late_then_silent(void)
{
	int ok;

	start(0);
	fake_time = SEC_TO_NSEC(62);
	aenq_keep_alives = 16;
	ena_tick(&sc);
	ok = resets == 0;
	fake_time += SEC_TO_NSEC(6);
	ena_tick(&sc);
	ok = ok && resets == 0 && timer_arms == 2;
	fake_time += 1;
	ena_tick(&sc);
	ok = ok && resets == 1 && timer_arms == 2;
	return verdict("late kernel, then a silent device", ok);
}

/* A device that has queued nothing is silent, however late the tick. */
static int
run_silent(const char *name, uint64_t late)
{
	int ok;

	start(0);
	fake_time = late;
	ena_tick(&sc);
	ok = resets == 1 && timer_arms == 0 && aenq_unlocked == 0;
	return verdict(name, ok);
}

/* A tick inside the limit leaves the event queue to the interrupt. */
static int
run_in_time(void)
{
	int ok;

	start(0);
	fake_time = SEC_TO_NSEC(6);
	aenq_keep_alives = 6;
	ena_tick(&sc);
	ok = resets == 0 && timer_arms == 1 && aenq_calls == 0 &&
	    aenq_keep_alives == 6;
	return verdict("tick inside the limit takes no events", ok);
}

/* The interrupt and the tick take events under the same mutex. */
static int
run_admin_intr(void)
{
	int ok;

	start(0);
	fake_time = SEC_TO_NSEC(3);
	aenq_keep_alives = 3;
	ok = ena_intr_admin(&sc) == 1 && aenq_calls == 1 &&
	    aenq_unlocked == 0 && aenq_keep_alives == 0 && aenq_held == 0 &&
	    sc.sc_keep_alive_ts == fake_time;
	fake_time = SEC_TO_NSEC(60);
	aenq_keep_alives = 16;
	ena_tick(&sc);
	ok = ok && aenq_calls == 2 && aenq_unlocked == 0 && aenq_held == 0;
	return verdict("events are taken under one mutex", ok);
}

/*
 * The queue's interrupt is late: the device completes a packet before
 * every tick and nothing reaps it.  The tick reaps what it finds, restarts
 * a stopped queue, rearms the vector and counts no stall.
 */
static int
run_tx_late(void)
{
	unsigned int i;
	int ok = 1;

	start(0xffff);
	queue.eq_tx_prod = 20;
	queue.oactive = 1;
	for (i = 0; i < 2 * ENA_TX_STALL_TICKS; i++) {
		queue.cq_pending = 1;
		ena_tick(&sc);
		ok = ok && queue.eq_tx_stall_ticks == 0;
	}
	ok = ok && resets == 0 && timer_arms == 2 * ENA_TX_STALL_TICKS &&
	    queue.eq_tx_cons == 2 * ENA_TX_STALL_TICKS &&
	    queue.restarts == 1 && !queue.oactive &&
	    queue.unmasks == 2 * ENA_TX_STALL_TICKS;
	printf("late queue interrupt, completions waiting: %s resets=%u "
	    "reaped=%u restarts=%u rearmed=%u\n", ok ? "PASS" : "FAIL",
	    resets, queue.eq_tx_cons, queue.restarts, queue.unmasks);
	return !ok;
}

/* The device then completes nothing more: stalled after the usual ticks. */
static int
run_tx_late_then_silent(void)
{
	unsigned int i;
	int ok;

	start(0xffff);
	queue.eq_tx_prod = 20;
	queue.cq_pending = 3;
	ena_tick(&sc);
	ok = resets == 0 && queue.eq_tx_cons == 3;
	for (i = 0; i < ENA_TX_STALL_TICKS - 1; i++)
		ena_tick(&sc);
	ok = ok && resets == 0 && queue.eq_tx_stall_ticks ==
	    ENA_TX_STALL_TICKS - 1;
	ena_tick(&sc);
	ok = ok && resets == 1 && queue.unmasks == 1;
	printf("late queue interrupt, then a silent device: %s resets=%u "
	    "stall ticks=%u\n", ok ? "PASS" : "FAIL", resets,
	    queue.eq_tx_stall_ticks);
	return !ok;
}

/* The tick reaps nothing for a queue whose interrupt keeps up. */
static int
run_tx_in_time(void)
{
	unsigned int i;
	int ok;

	start(0xffff);
	for (i = 0; i < 2 * ENA_TX_STALL_TICKS; i++) {
		/* A packet sent and one reaped by the interrupt. */
		queue.eq_tx_prod++;
		queue.eq_tx_completions++;
		if (i > 0)
			queue.eq_tx_cons++;
		ena_tick(&sc);
	}
	ok = resets == 0 && queue.reaps == 0 && queue.unmasks == 0;
	printf("queue interrupt keeps up: %s resets=%u tick reaps=%u\n",
	    ok ? "PASS" : "FAIL", resets, queue.reaps);
	return !ok;
}

int
main(void)
{
	int failed = 0;
	failed += run_case("keep-alive group absent", false, 0, 7000, false, 0);
	failed += run_case("no-timeout hint", true, 0xffff, 7000, false, 0);
	failed += run_case(
	    "15-second hint before deadline", true, 15000, 7000, false, 0);
	failed += run_case(
	    "2-second hint after deadline", true, 2000, 3000, false, 1);
	failed += run_ns("2-second hint at deadline", true, 2000,
	    MSEC_TO_NSEC(2000), false, 0);
	failed += run_ns("2-second hint 1ns past deadline", true, 2000,
	    MSEC_TO_NSEC(2000) + 1, false, 1);
	failed += run_ns(
	    "zero hint at 6s deadline", true, 0, SEC_TO_NSEC(6), false, 0);
	failed += run_ns(
	    "zero hint 1ns past 6s", true, 0, SEC_TO_NSEC(6) + 1, false, 1);
	failed += run_ns("max finite hint 65534ms at deadline", true, 0xfffe,
	    MSEC_TO_NSEC(0xfffe), false, 0);
	failed += run_ns("max finite hint 65534ms 1ns past", true, 0xfffe,
	    MSEC_TO_NSEC(0xfffe) + 1, false, 1);
	failed += run_case("1ms hint after deadline", true, 1, 2, false, 1);
	failed += run_case(
	    "no-timeout hint long idle", true, 0xffff, 3600000, false, 0);
	failed += run_case(
	    "KA absent, TX stall still resets", false, 0, 1000, true, 1);
	failed += run_case("KA no-timeout, TX stall still resets", true, 0xffff,
	    1000, true, 1);
	failed += run_reinit();
	failed +=
	    run_case("zero hint retains default", true, 0, 7000, false, 1);
	failed += run_case(
	    "TX watchdog with keep-alive group absent", false, 0, 100, true, 1);
	failed += run_admin_dead();
	dev.admin_dead = false;
	failed += run_moder("interrupt intervals, 1us units", true, 1, 0, 20,
	    64);
	failed += run_moder("interrupt intervals, 4us units", true, 4, 0, 5,
	    16);
	failed += run_moder("interrupt intervals, units too coarse", true,
	    100, 0, 0, 0);
	failed += run_moder("interrupt intervals, query fails", true, 1, -1,
	    0, 0);
	failed += run_moder("no interrupt moderation after a reset", false, 0,
	    0, 0, 0);
	failed += run_late("tick 62 s late, 16 keep-alives waiting",
	    SEC_TO_NSEC(62), 16);
	failed += run_late("tick 1ns past the limit, 1 keep-alive waiting",
	    SEC_TO_NSEC(6) + 1, 1);
	failed += run_late_then_silent();
	failed += run_silent("silent device, tick on time", SEC_TO_NSEC(7));
	failed += run_silent("silent device, tick 62 s late",
	    SEC_TO_NSEC(62));
	failed += run_in_time();
	failed += run_admin_intr();
	failed += run_tx_late();
	failed += run_tx_late_then_silent();
	failed += run_tx_in_time();
	printf("failed=%d cases=33\n", failed);
	return failed != 0;
}
