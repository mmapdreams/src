/* Watchdog regression: execute ENA negotiation and tick with fake time. */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define BIT(n) (1U << (n))
#define GENMASK(h, l) (((~0U) - (1U << (l)) + 1) & (~0U >> (32 - 1 - (h))))
#include "ena_common_defs.h"
#include "ena_admin_defs.h"
#include "ena_regs_defs.h"
#define SEC_TO_NSEC(n) ((uint64_t)(n) * 1000000000ULL)
#define ENA_DEVNAME(sc) "ena-test"
#define ENA_TX_STALL_TICKS 6
#define ENA_RX_INTR_USECS 20
#define ENA_TX_INTR_USECS 64
#define MSEC_TO_NSEC(n) ((uint64_t)(n) * 1000000ULL)
#define ENA_HW_HINTS_NO_TIMEOUT 0xFFFF

/*
 * What the HAL's admin command code needs from the platform.  The queue
 * lock and the wait for the admin interrupt are the model's.
 */
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint64_t dma_addr_t;
typedef uint64_t ena_time_t;
typedef uint32_t ena_atomic32_t;
typedef int ena_spinlock_t;
typedef int ena_mem_handle_t;
typedef struct {
	unsigned int done;
} ena_wait_event_t;
#define __iomem
#define unlikely(x) (x)
#define ENA_COM_OK 0
#define ENA_COM_INVAL EINVAL
#define ENA_COM_NO_MEM ENOMEM
#define ENA_COM_NO_SPACE ENOSPC
#define ENA_COM_TRY_AGAIN (-1)
#define ENA_COM_UNSUPPORTED EOPNOTSUPP
#define ENA_COM_NO_DEVICE ENODEV
#define ENA_COM_TIMER_EXPIRED ETIMEDOUT
#define ERR_PTR(e) ((void *)(long)(e))
#define PTR_ERR(p) ((long)(p))
#define IS_ERR(p) ((unsigned long)(p) <= 4095)
#define ENA_MIN32(a, b) ((a) < (b) ? (a) : (b))
#define ENA_MAX32(a, b) ((a) > (b) ? (a) : (b))
#define ATOMIC32_INC(p) ((*(p))++)
#define ATOMIC32_DEC(p) ((*(p))--)
#define ATOMIC32_READ(p) (*(p))
#define dma_rmb() ((void)0)
#define ena_trc_err(dev, ...) ((void)(dev))
#define ena_trc_dbg(dev, ...) ((void)(dev))
#define ENA_WARN(cond, dev, ...) ((void)(cond), (void)(dev))
#define ENA_SPINLOCK_LOCK(lock, flags)					\
	do {								\
		(void)(flags);						\
		mtx_enter(&(lock));					\
	} while (0)
#define ENA_SPINLOCK_UNLOCK(lock, flags)				\
	do {								\
		(void)(flags);						\
		mtx_leave(&(lock));					\
	} while (0)
#define ENA_WAIT_EVENT_CLEAR(wq) ((wq).done = 0)
#define ENA_WAIT_EVENT_SIGNAL(wq) ((wq).done = 1)
#define ENA_WAIT_EVENT_WAIT(wq, us) model_wait(&(wq), (us))
#define ENA_USLEEP(us) model_usleep(us)
#define ENA_GET_SYSTEM_TIMEOUT(us) (fake_time + (uint64_t)(us) * 1000)
#define ENA_TIME_EXPIRE(t) ((int64_t)((t) - fake_time) < 0)
#define ENA_DB_SYNC(handle) ((void)(handle))
#define ENA_REG_WRITE32(bus, value, offset)				\
	model_reg_write((value), (uintptr_t)(offset))
#define READ_ONCE8(x) (model_acq_look(), (x))

struct ena_com_dev;
#include "hal.h"

struct ena_com_dev {
	struct ena_com_admin_queue admin_queue;
	void *bus;
	u8 *reg_bar;
	u32 ena_min_poll_delay_us;
	uint16_t intr_delay_resolution;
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
static struct ena_softc sc;
static struct ena_com_dev dev;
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
ena_dev_present(struct ena_softc *sc)
{
	(void)sc;
	return 1;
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
static unsigned int aenq_keep_alives, aenq_calls, aenq_unlocked;
#define aenq_held sc.sc_aenq_mtx

void ena_aenq_keep_alive(void *, struct ena_admin_aenq_entry *);
int ena_intr_admin(void *);
void mtx_enter(int *);
void mtx_leave(int *);
void ena_com_aenq_intr_handler(struct ena_com_dev *, void *);
unsigned int atomic_load_int(unsigned int *);
void membar_consumer(void);
void membar_sync(void);
int ena_txeof(struct ena_queue *);
int ifq_is_oactive(struct ena_queue *);
void ifq_restart(struct ena_queue *);
void ena_com_update_intr_reg(struct ena_eth_io_intr_reg *, unsigned int,
    unsigned int, bool, bool);
void ena_com_unmask_intr(struct ena_queue *, struct ena_eth_io_intr_reg *);

/* A mutex is the number of times it is held; twice is a deadlock. */
static unsigned int lock_errors;

void
mtx_enter(int *mtx)
{
	if (*mtx != 0)
		lock_errors++;
	(*mtx)++;
}

void
mtx_leave(int *mtx)
{
	(*mtx)--;
}

/*
 * The admin queue.  The device takes a command when the doorbell is
 * written and, unless it is deaf, completes it and raises the admin
 * interrupt: at once, or if it is slow when the command is first waited
 * for.  The kernel delivers that interrupt while the command is waited
 * for, or is late: a wait for the interrupt then times out first, and the
 * interrupt comes when the case lets it.  The completion queue may only
 * be looked at under the queue's lock.
 */
#define ADMIN_DEPTH 32
static struct ena_admin_aq_entry admin_sq[ADMIN_DEPTH];
static struct ena_admin_acq_entry admin_cq[ADMIN_DEPTH];
static struct {
	uint16_t sq_head, sq_tail, cq_tail;
	uint8_t phase;
	bool deaf, slow, intr_pending;
	uint32_t intr_mask;
} hw;
static bool intr_late;
static unsigned int waits, wait_timeouts, polls, acq_unlocked;

static void
device_run(void)
{
	struct ena_admin_acq_entry *cqe;
	struct ena_admin_aq_entry *aqe;

	while (hw.sq_head != hw.sq_tail) {
		aqe = &admin_sq[hw.sq_head++ % ADMIN_DEPTH];
		if (hw.deaf)
			continue;
		cqe = &admin_cq[hw.cq_tail++ % ADMIN_DEPTH];
		memset(cqe, 0, sizeof(*cqe));
		cqe->acq_common_descriptor.command =
		    aqe->aq_common_descriptor.command_id;
		cqe->acq_common_descriptor.flags = hw.phase;
		if (hw.cq_tail % ADMIN_DEPTH == 0)
			hw.phase = !hw.phase;
		hw.intr_pending = true;
	}
}

static void
model_reg_write(uint32_t value, uintptr_t offset)
{
	if (offset == ENA_REGS_INTR_MASK_OFF) {
		hw.intr_mask = value;
		return;
	}
	hw.sq_tail = value;
	if (!hw.slow)
		device_run();
}

static void
model_acq_look(void)
{
	if (dev.admin_queue.q_lock != 1)
		acq_unlocked++;
}

/* The admin interrupt, if the device has raised it. */
static void
deliver(void)
{
	if (hw.intr_pending) {
		hw.intr_pending = false;
		ena_intr_admin(&sc);
	}
}

static void
model_wait(ena_wait_event_t *wq, uint32_t us)
{
	waits++;
	device_run();
	if (!intr_late)
		deliver();
	if (!wq->done) {
		fake_time += (uint64_t)us * 1000;
		wait_timeouts++;
	}
	wq->done = 0;
}

static void
model_usleep(uint32_t us)
{
	polls++;
	fake_time += (uint64_t)us * 1000;
	device_run();
	if (!intr_late)
		deliver();
}

#include "hal.c"

static struct ena_comp_ctx admin_ctx[ADMIN_DEPTH];

/* As the HAL: new rings, the queue running, auto-polling left as it is. */
static int
ena_com_admin_init(struct ena_com_dev *d, int *h)
{
	struct ena_com_admin_queue *aq = &d->admin_queue;

	(void)h;
	memset(admin_sq, 0, sizeof(admin_sq));
	memset(admin_cq, 0, sizeof(admin_cq));
	memset(admin_ctx, 0, sizeof(admin_ctx));
	memset(&hw, 0, sizeof(hw));
	hw.phase = 1;
	aq->ena_dev = d;
	aq->q_depth = ADMIN_DEPTH;
	aq->completion_timeout = 3000000;
	aq->comp_ctx = admin_ctx;
	aq->sq.entries = admin_sq;
	aq->sq.db_addr = (u32 *)(uintptr_t)ENA_REGS_AQ_DB_OFF;
	aq->sq.head = aq->sq.tail = 0;
	aq->sq.phase = 1;
	aq->cq.entries = admin_cq;
	aq->cq.head = 0;
	aq->cq.phase = 1;
	aq->curr_cmd_id = 0;
	aq->outstanding_cmds = 0;
	aq->polling = false;
	aq->running_state = true;
	aq->is_missing_admin_interrupt = false;
	return 0;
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

static struct ena_queue queue;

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
	ena_com_set_admin_running_state(&dev, false);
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

/*
 * A running interface whose admin commands wait for the admin interrupt,
 * as after attach and after a recovery.  Keep-alives are not negotiated.
 */
static void
start_admin(void)
{
	start(0xffff);
	intr_late = false;
	waits = wait_timeouts = polls = acq_unlocked = lock_errors = 0;
	ena_com_set_admin_polling_mode(&dev, false);
}

static int
admin_cmd(void)
{
	struct ena_admin_aq_entry cmd;
	struct ena_admin_acq_entry resp;

	memset(&cmd, 0, sizeof(cmd));
	cmd.aq_common_descriptor.opcode = ENA_ADMIN_SET_FEATURE;
	return ena_com_execute_admin_command(&dev.admin_queue, &cmd,
	    sizeof(cmd), &resp, sizeof(resp));
}

static int
admin_verdict(const char *name, int ok, int rc)
{
	struct ena_com_admin_queue *aq = &dev.admin_queue;

	printf("%s: %s rc=%d resets=%u arms=%u %s %s completed=%llu "
	    "waits timed out=%u polls=%u unlocked looks=%u now=%llu\n", name,
	    ok ? "PASS" : "FAIL", rc, resets, timer_arms,
	    aq->running_state ? "running" : "stopped",
	    aq->polling ? "polling" : "interrupts",
	    (unsigned long long)aq->stats.completed_cmd, wait_timeouts,
	    polls, acq_unlocked, (unsigned long long)fake_time);
	return !ok;
}

/* All the device completed was taken, once, and under the lock. */
static int
admin_consistent(unsigned int completed)
{
	struct ena_com_admin_queue *aq = &dev.admin_queue;

	return aq->stats.completed_cmd == completed &&
	    aq->cq.head == hw.cq_tail && aq->outstanding_cmds == 0 &&
	    acq_unlocked == 0 && lock_errors == 0 && aq->q_lock == 0;
}

/*
 * The kernel was late: the wait for the admin interrupt times out with
 * the device's completion in the queue.  The command has succeeded, the
 * queue goes on, the admin vector stays unmasked for the events it also
 * carries, and the tick has nothing to reset.
 */
static int
run_admin_late(void)
{
	int ok, rc;

	start_admin();
	intr_late = true;
	rc = admin_cmd();
	ok = rc == 0 && wait_timeouts == 1 && fake_time == SEC_TO_NSEC(3) &&
	    ena_com_get_admin_running_state(&dev) && hw.intr_mask == 0;
	deliver();
	ena_tick(&sc);
	ok = ok && resets == 0 && timer_arms == 1 && admin_consistent(1);
	return admin_verdict("late admin interrupt, completion waiting", ok,
	    rc);
}

/* From then on commands are polled for, and still complete. */
static int
run_admin_late_next(void)
{
	unsigned int i;
	int ok, rc;

	start_admin();
	intr_late = true;
	rc = admin_cmd();
	ok = rc == 0;
	deliver();
	for (i = 0; i < 40 && rc == 0; i++) {
		intr_late = (i & 1);
		rc = admin_cmd();
		deliver();
	}
	ena_tick(&sc);
	ok = ok && rc == 0 && wait_timeouts == 1 && waits == 1 &&
	    resets == 0 && ena_com_get_admin_running_state(&dev) &&
	    hw.intr_mask == 0 && admin_consistent(41);
	return admin_verdict("commands after a late admin interrupt", ok, rc);
}

/*
 * While commands are polled for, the admin interrupt still comes.  When it
 * gets to a completion first, the command is completed once all the same.
 */
static int
run_admin_polled_intr(void)
{
	unsigned int i;
	int ok, rc;

	start_admin();
	intr_late = true;
	rc = admin_cmd();
	ok = rc == 0;
	deliver();
	hw.slow = true;
	intr_late = false;
	for (i = 0; i < 40 && rc == 0; i++)
		rc = admin_cmd();
	ena_tick(&sc);
	ok = ok && rc == 0 && wait_timeouts == 1 && polls == 40 &&
	    resets == 0 && ena_com_get_admin_running_state(&dev) &&
	    admin_consistent(41);
	return admin_verdict("polled commands, the interrupt takes them", ok,
	    rc);
}

/* A device that completes nothing: the command fails, the tick resets. */
static int
run_admin_silent(void)
{
	int ok, rc;

	start_admin();
	hw.deaf = true;
	rc = admin_cmd();
	ok = rc == ETIMEDOUT && wait_timeouts == 1 &&
	    fake_time == SEC_TO_NSEC(3) &&
	    !ena_com_get_admin_running_state(&dev);
	ena_tick(&sc);
	ok = ok && resets == 1 && timer_arms == 0;
	rc = admin_cmd();
	ok = ok && rc == ENODEV;
	return admin_verdict("admin command never completed", ok, rc);
}

/* The same once commands are polled for, after the same time. */
static int
run_admin_silent_polled(void)
{
	uint64_t t0;
	int ok, rc;

	start_admin();
	intr_late = true;
	rc = admin_cmd();
	ok = rc == 0;
	deliver();
	hw.deaf = true;
	t0 = fake_time;
	rc = admin_cmd();
	ok = ok && rc == ETIMEDOUT && wait_timeouts == 1 && polls > 0 &&
	    fake_time - t0 > SEC_TO_NSEC(3) &&
	    fake_time - t0 < SEC_TO_NSEC(3) + MSEC_TO_NSEC(10) &&
	    !ena_com_get_admin_running_state(&dev);
	ena_tick(&sc);
	ok = ok && resets == 1 && timer_arms == 0 && acq_unlocked == 0 &&
	    lock_errors == 0;
	return admin_verdict("polled admin command never completed", ok, rc);
}

/*
 * An interrupt on time completes the command from the handler, which
 * looks at the queue under the lock the waiters use.
 */
static int
run_admin_in_time(void)
{
	unsigned int i;
	int ok, rc = 0;

	start_admin();
	for (i = 0; i < 40 && rc == 0; i++)
		rc = admin_cmd();
	ena_tick(&sc);
	ok = rc == 0 && waits == 40 && wait_timeouts == 0 && polls == 0 &&
	    fake_time == 0 && !dev.admin_queue.polling && resets == 0 &&
	    admin_consistent(40);
	return admin_verdict("admin interrupt on time, queue lock held", ok,
	    rc);
}

/* A recovery starts over: the interrupt again, late ones still forgiven. */
static int
run_admin_late_reinit(void)
{
	struct ena_com_dev_get_features_ctx feat;
	int ok, rc;

	start_admin();
	intr_late = true;
	rc = admin_cmd();
	ok = rc == 0 && dev.admin_queue.polling;
	deliver();
	ok = ok && ena_admin_init(&sc, &feat) == 0;
	ena_com_set_admin_polling_mode(&dev, false);
	intr_late = false;
	rc = admin_cmd();
	ok = ok && rc == 0 && wait_timeouts == 1 && !dev.admin_queue.polling;
	intr_late = true;
	rc = admin_cmd();
	ok = ok && rc == 0 && wait_timeouts == 2 && dev.admin_queue.polling;
	deliver();
	ena_tick(&sc);
	ok = ok && resets == 0 && acq_unlocked == 0 && lock_errors == 0;
	return admin_verdict("late admin interrupt after a recovery", ok, rc);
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
	ena_com_set_admin_running_state(&dev, true);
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
	failed += run_admin_late();
	failed += run_admin_late_next();
	failed += run_admin_polled_intr();
	failed += run_admin_silent();
	failed += run_admin_silent_polled();
	failed += run_admin_in_time();
	failed += run_admin_late_reinit();
	printf("failed=%d cases=40\n", failed);
	return failed != 0;
}
