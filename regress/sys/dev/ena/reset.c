/*
 * Stop and recovery regression: run the driver's own functions, and the
 * HAL's queue teardown, against a device whose admin queue can stop
 * answering, refuse a command, or fail to reset.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint16_t u16;
typedef unsigned long u_long;
typedef char *caddr_t;

enum { SIOCSIFADDR = 1, SIOCSIFFLAGS, SIOCSIFMTU, SIOCGIFMEDIA, SIOCSIFMEDIA,
    SIOCGIFRXR };

#define NQ 2				/* queue pairs */
#define ENA_TOTAL_NUM_QUEUES (2 * NQ)
#define ENA_IO_TXQ_IDX(q) (2 * (q))
#define ENA_IO_RXQ_IDX(q) (2 * (q) + 1)
#define ENA_COM_INVAL EINVAL
#define ENA_COM_TRY_AGAIN (-1)
#define ENA_TX_STALL_TICKS 6
#define ENA_RECOVER_MAX_SHIFT 6
#define ENA_MIN_MTU 128
#define PCI_ID_REG 0
#define PCI_COMMAND_STATUS_REG 4
#define PCI_COMMAND_MEM_ENABLE 2
#define NKSTAT 0
#define DETACH_FORCE 1
#define IFM_INST_ANY (-1)
#define M_DEVBUF 0
#define free(p, t, s) ((void)(p))
#define DEVICE_ID 0xec201d0fU
#define ETHER_ADDR_LEN 6
#define IFF_UP 1
#define IFF_RUNNING 2
#define LINK_STATE_DOWN 2
#define LINK_STATE_UP 4
#define LINK_STATE_FULL_DUPLEX 6
#define IFM_AVALID 1
#define IFM_ACTIVE 2
#define IFM_ETHER 0x100
#define IFM_AUTO 0
#define NET_ASSERT_LOCKED() ((void)0)
#define ISSET(v, f) ((v) & (f))
#define SET(v, f) ((v) |= (f))
#define ENA_DEVNAME(sc) "ena-test"
#define NET_LOCK() ((void)0)
#define NET_UNLOCK() ((void)0)
#define membar_producer() ((void)0)
#define membar_consumer() ((void)0)
#define membar_sync() ((void)0)
#define unlikely(x) (x)
#define ena_trc_err(dev, ...) ((void)(dev))

enum ena_regs_reset_reason_types {
	ENA_REGS_RESET_NORMAL = 0,
	ENA_REGS_RESET_ADMIN_TO = 2,
	ENA_REGS_RESET_GENERIC = 13
};

/* One direction of a queue as the HAL holds it. */
struct ena_com_io_sq { int rings, dev_live; };
struct ena_com_io_cq { int rings, dev_live; };
struct mutex { int unused; };
struct ena_com_dev {
	bool running, polling;
	struct { struct mutex q_lock; } admin_queue;
	struct ena_com_io_sq io_sq_queues[ENA_TOTAL_NUM_QUEUES];
	struct ena_com_io_cq io_cq_queues[ENA_TOTAL_NUM_QUEUES];
};
struct ena_eth_io_intr_reg { int unused; };
struct ifqueue { int unused; };
struct if_rxring { int lwm, hwm; };
struct timeout { int armed, delay; };
struct device { int unused; };
struct ifnet {
	int if_flags, if_link_state;
	unsigned int if_mtu, if_hardmtu;
	struct ifqueue *if_ifqs[NQ];
	void *if_softc;
};
struct ifreq { unsigned int ifr_mtu; void *ifr_data; };
struct if_rxrinfo { int unused; };
struct ifmediareq { int ifm_status, ifm_active; };
struct ena_queue {
	unsigned int eq_idx, eq_rx_ring_size, eq_kst_resets;
	unsigned int eq_tx_prod, eq_tx_cons, eq_tx_stall_ticks;
	uint64_t eq_tx_completions, eq_tx_stall_last;
	struct ena_com_io_sq *eq_tx_sq, *eq_rx_sq;
	struct ena_com_io_cq *eq_tx_cq, *eq_rx_cq;
	struct ifqueue *eq_ifq;
	struct if_rxring eq_rx_ring;
	struct mutex eq_rx_mtx;
	void *eq_ih;
	int posted, held;		/* RX clusters with the device, parked */
	int fills, fills_up;		/* ring fills, of them while up */
};
struct ena_softc {
	struct device sc_dev;
	struct { struct ifnet ac_if; unsigned char ac_enaddr[6]; } sc_arpcom;
	struct { int reg_bar_t, mem_bar_t; long reg_bar_h, mem_bar_h; } sc_bus;
	size_t sc_reg_ios, sc_mem_ios;
	void *sc_intrmap;
	int sc_link_task, sc_detaching;
	struct ena_com_dev *sc_ena_dev;
	struct ena_queue *sc_queues;
	unsigned int sc_nqueues, sc_tx_ring_size, sc_rx_ring_size;
	unsigned int sc_tx_offload_cap;
	unsigned int sc_rx_intr_delay, sc_tx_intr_delay;
	unsigned int sc_admin_up;
	struct mutex sc_aenq_mtx;
	int sc_admin_initialized, sc_rss_ready, sc_up, sc_dev_quiesced;
	int sc_io_unacked;
	int sc_link_state, sc_link_pending, sc_recover, sc_recover_error;
	int sc_media, sc_reset_task;
	struct timeout sc_tick;
	uint64_t sc_keep_alive_ts, sc_keep_alive_timeout;
	void *sc_admin_ih, *sc_reset_tq;
	int sc_pc, sc_tag;
	uint32_t sc_pci_id;
	unsigned char sc_dev_enaddr[ETHER_ADDR_LEN];
};
struct ena_com_dev_get_features_ctx {
	struct { unsigned char mac_addr[6]; unsigned int max_mtu; } dev_attr;
	struct { unsigned int tx; } offload;
};

/* What the device does. */
static int admin_wedged;	/* admin commands are never completed */
static int admin_refuse;	/* DESTROY is answered with an error */
static int dev_gone;		/* taken off the bus */
static int dev_unconfigured;	/* put back, memory decoding off */
static int reset_error, init_error, feature_changed;
/* What happened. */
static int resets, admin_inits, interrupts, violations, failed;
static int clusters_freed;
static int task_pending, detached;
static void *systq;
static uint64_t now_ns;
static int admin_live;
static struct ena_softc *current;
static struct ifqueue ifqs[NQ];

static void
violation(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	printf("  violation: ");
	vprintf(fmt, ap);
	printf("\n");
	va_end(ap);
	violations++;
}

int ena_init(struct ena_softc *);
void ena_stop(struct ena_softc *);
void ena_destroy_io_queues(struct ena_softc *);
int ena_hw_reset(struct ena_softc *, enum ena_regs_reset_reason_types);
int ena_dev_present(struct ena_softc *);
int ena_reset_device(struct ena_softc *);
void ena_reset_task(void *);
int ena_intr_admin(void *);
void ena_link_update(struct ena_softc *);
void ena_link_task(void *);
void ena_media_status(struct ifnet *, struct ifmediareq *);
void ena_recover_later(struct ena_softc *, int);
void ena_tick(void *);
int ena_ioctl(struct ifnet *, u_long, caddr_t);
int ena_detach(struct device *, int);

int splnet(void) { return 0; }
void splx(int s) { (void)s; }
unsigned int atomic_load_int(unsigned int *p) { return *p; }
void atomic_store_int(unsigned int *p, unsigned int v) { *p = v; }
void intr_barrier(void *p) { (void)p; }
void if_link_state_change(struct ifnet *p) { (void)p; }
uint64_t getnsecuptime(void) { return now_ns; }
uint32_t
pci_conf_read(int pc, int tag, int reg)
{
	(void)pc; (void)tag;
	if (dev_gone)
		return 0xffffffffU;
	if (reg == PCI_COMMAND_STATUS_REG)
		return dev_unconfigured ? 0 : PCI_COMMAND_MEM_ENABLE;
	return DEVICE_ID;
}
void timeout_add_sec(struct timeout *t, int s) { t->armed = 1; t->delay = s; }
void timeout_del(struct timeout *t) { t->armed = 0; }
void task_add(void *tq, int *t) { (void)tq; (void)t; task_pending = 1; }
void taskq_del_barrier(void *tq, int *t)
{ (void)t; if (tq != systq) task_pending = 0; }
void taskq_destroy(void *tq) { (void)tq; }
void pci_intr_disestablish(int pc, void *ih) { (void)pc; (void)ih; }
void ifmedia_delete_instance(int *m, int i) { (void)m; (void)i; }
void ether_ifdetach(struct ifnet *i) { (void)i; }
void if_detach(struct ifnet *i) { (void)i; detached = 1; }
void intrmap_destroy(void *m) { (void)m; }
void bus_space_unmap(int t, long h, size_t s) { (void)t; (void)h; (void)s; }
int ifmedia_ioctl(struct ifnet *i, struct ifreq *r, int *m, u_long c)
{ (void)i; (void)r; (void)m; (void)c; return 0; }
int ether_ioctl(struct ifnet *i, void *a, u_long c, caddr_t d)
{ (void)i; (void)a; (void)c; (void)d; return 0; }
int ena_rxrinfo(struct ena_softc *s, struct if_rxrinfo *r)
{ (void)s; (void)r; return 0; }
void mtx_enter(struct mutex *m) { (void)m; }
void mtx_leave(struct mutex *m) { (void)m; }
void if_rxr_init(struct if_rxring *r, int l, int h) { r->lwm = l; r->hwm = h; }
void ifq_clr_oactive(struct ifqueue *q) { (void)q; }
void ifq_restart(struct ifqueue *q) { (void)q; }
int ifq_is_oactive(struct ifqueue *q) { (void)q; return 0; }
int ena_txeof(struct ena_queue *eq) { (void)eq; return 0; }
void ena_com_update_intr_reg(struct ena_eth_io_intr_reg *r, int a, int b,
    bool u, bool n) { (void)r; (void)a; (void)b; (void)u; (void)n; }
void ena_com_unmask_intr(struct ena_com_io_cq *cq,
    struct ena_eth_io_intr_reg *r) { (void)cq; (void)r; }
void ena_rss_configure(struct ena_softc *sc) { (void)sc; }
int ena_com_set_dev_mtu(struct ena_com_dev *d, unsigned int mtu)
{ (void)d; (void)mtu; return 0; }

bool ena_com_get_admin_running_state(struct ena_com_dev *d)
{ return d->running; }
void ena_com_set_admin_running_state(struct ena_com_dev *d, bool v)
{ d->running = v; }
void ena_com_set_admin_polling_mode(struct ena_com_dev *d, bool v)
{ d->polling = v; }
void ena_com_admin_aenq_enable(struct ena_com_dev *d)
{ if (!d->running) violation("AENQ enabled on a dead admin queue"); }
void ena_com_admin_q_comp_intr_handler(struct ena_com_dev *d)
{
	(void)d;
	if (!admin_live)
		violation("admin handler used destroyed rings");
	interrupts++;
}
void ena_com_aenq_intr_handler(struct ena_com_dev *d, void *p)
{
	(void)d; (void)p;
	if (!admin_live)
		violation("events taken from destroyed rings");
}

void
ena_quiesce(struct ena_softc *sc)
{
	sc->sc_up = 0;
	sc->sc_arpcom.ac_if.if_flags &= ~IFF_RUNNING;
	timeout_del(&sc->sc_tick);
}

/* An admin command: 0 when the device carried it out. */
static int
admin_cmd(struct ena_com_dev *d)
{
	if (!d->running)
		return ENODEV;
	if (admin_wedged) {
		d->running = false;
		return ETIMEDOUT;
	}
	if (admin_refuse)
		return EIO;
	return 0;
}

static int
ena_com_destroy_io_sq(struct ena_com_dev *d, struct ena_com_io_sq *io_sq)
{
	int rc = admin_cmd(d);

	if (rc == 0)
		io_sq->dev_live = 0;
	return rc;
}

static int
ena_com_destroy_io_cq(struct ena_com_dev *d, struct ena_com_io_cq *io_cq)
{
	int rc = admin_cmd(d);

	if (rc == 0)
		io_cq->dev_live = 0;
	return rc;
}

/* The device writes completions into these rings for as long as it lives. */
static void
ena_com_io_queue_free(struct ena_com_dev *d, struct ena_com_io_sq *io_sq,
    struct ena_com_io_cq *io_cq)
{
	(void)d;
	if (!dev_gone && ((io_sq->rings && io_sq->dev_live) ||
	    (io_cq->rings && io_cq->dev_live)))
		violation("ring memory freed under a live device queue");
	io_sq->rings = io_cq->rings = 0;
}

#include "hal.c"

int
ena_com_dev_reset(struct ena_com_dev *d, enum ena_regs_reset_reason_types r)
{
	int i;

	(void)r;
	if (current->sc_up || current->sc_admin_up || d->running)
		violation("device reset while still in use");
	resets++;
	if (reset_error || dev_gone || dev_unconfigured)
		return reset_error ? reset_error : ETIMEDOUT;
	for (i = 0; i < ENA_TOTAL_NUM_QUEUES; i++)
		d->io_sq_queues[i].dev_live = d->io_cq_queues[i].dev_live = 0;
	admin_wedged = 0;
	return 0;
}

/* The device also writes to the admin rings and the register-read buffer. */
static void
admin_mem_free(const char *what)
{
	if (current->sc_admin_up || !current->sc_dev_quiesced)
		violation("%s freed under a live device", what);
}

void ena_com_rss_destroy(struct ena_com_dev *d) { (void)d; }
void ena_com_delete_host_info(struct ena_com_dev *d)
{ (void)d; admin_mem_free("host info"); }
void ena_com_mmio_reg_read_request_destroy(struct ena_com_dev *d)
{ (void)d; admin_mem_free("register-read buffer"); }
void
ena_com_admin_destroy(struct ena_com_dev *d)
{
	(void)d;
	admin_mem_free("admin rings");
	admin_live = 0;
}

int
ena_admin_init(struct ena_softc *sc, struct ena_com_dev_get_features_ctx *feat)
{
	if (sc->sc_admin_up || admin_live)
		violation("admin queue rebuilt while live");
	admin_inits++;
	admin_live = 1;
	sc->sc_admin_initialized = 1;
	sc->sc_ena_dev->running = true;
	sc->sc_ena_dev->polling = true;
	memset(feat, 0, sizeof(*feat));
	feat->dev_attr.max_mtu = 9000;
	feat->offload.tx = sc->sc_tx_offload_cap;
	if (feature_changed)
		feat->dev_attr.mac_addr[0] = 1;
	return init_error;
}

unsigned int
ena_calc_max_io_queues(struct ena_softc *sc,
    struct ena_com_dev_get_features_ctx *feat)
{ (void)feat; return sc->sc_nqueues; }
int
ena_calc_io_queue_size(struct ena_softc *sc,
    struct ena_com_dev_get_features_ctx *feat)
{ (void)sc; (void)feat; return 0; }

static void
queue_up(struct ena_com_dev *d, int qid)
{
	if (d->io_sq_queues[qid].dev_live || d->io_cq_queues[qid].dev_live)
		violation("queue %d created while the device still has it", qid);
	if (d->io_sq_queues[qid].rings || d->io_cq_queues[qid].rings)
		violation("queue %d created over rings never freed", qid);
	d->io_sq_queues[qid].rings = d->io_sq_queues[qid].dev_live = 1;
	d->io_cq_queues[qid].rings = d->io_cq_queues[qid].dev_live = 1;
}

int
ena_create_io_queues(struct ena_softc *sc)
{
	struct ena_com_dev *d = sc->sc_ena_dev;
	unsigned int i;

	sc->sc_dev_quiesced = 0;
	if (!d->running)
		return ENXIO;
	for (i = 0; i < sc->sc_nqueues; i++) {
		struct ena_queue *eq = &sc->sc_queues[i];

		queue_up(d, ENA_IO_TXQ_IDX(i));
		queue_up(d, ENA_IO_RXQ_IDX(i));
		eq->eq_tx_sq = &d->io_sq_queues[ENA_IO_TXQ_IDX(i)];
		eq->eq_tx_cq = &d->io_cq_queues[ENA_IO_TXQ_IDX(i)];
		eq->eq_rx_sq = &d->io_sq_queues[ENA_IO_RXQ_IDX(i)];
		eq->eq_rx_cq = &d->io_cq_queues[ENA_IO_RXQ_IDX(i)];
	}
	return 0;
}

/* A retry of a fill that comes up short is only armed while up. */
void
ena_rx_fill(struct ena_queue *eq)
{
	eq->posted = 4;
	eq->fills++;
	eq->fills_up += current->sc_up;
}

/* The device writes received frames into posted clusters while it lives. */
void
ena_queue_free(struct ena_softc *sc, struct ena_queue *eq, int rx_acked)
{
	struct ena_com_dev *d = sc->sc_ena_dev;
	int qid = ENA_IO_RXQ_IDX(eq->eq_idx);

	eq->held += eq->posted;
	eq->posted = 0;
	if (!rx_acked)
		return;
	if (eq->held && !dev_gone && (d->io_sq_queues[qid].dev_live ||
	    d->io_cq_queues[qid].dev_live))
		violation("RX clusters freed under a live device queue");
	clusters_freed += eq->held;
	eq->held = 0;
}

#include "driver.c"

static struct ena_softc sc;
static struct ena_com_dev dev;
static struct ena_queue queues[NQ];

static int
dev_queues(void)
{
	int i, n = 0;

	for (i = 0; i < ENA_TOTAL_NUM_QUEUES; i++)
		n += dev.io_sq_queues[i].dev_live || dev.io_cq_queues[i].dev_live;
	return n;
}

static int
host_rings(void)
{
	int i, n = 0;

	for (i = 0; i < ENA_TOTAL_NUM_QUEUES; i++)
		n += dev.io_sq_queues[i].rings || dev.io_cq_queues[i].rings;
	return n;
}

static int
parked(void)
{
	return queues[0].held + queues[1].held;
}

/* A running interface with NQ queue pairs. */
static void
setup(void)
{
	unsigned int i;

	memset(&sc, 0, sizeof(sc));
	memset(&dev, 0, sizeof(dev));
	memset(queues, 0, sizeof(queues));
	current = &sc;
	sc.sc_ena_dev = &dev;
	sc.sc_queues = queues;
	sc.sc_nqueues = NQ;
	for (i = 0; i < NQ; i++) {
		queues[i].eq_idx = i;
		queues[i].eq_rx_ring_size = 1024;
		sc.sc_arpcom.ac_if.if_ifqs[i] = &ifqs[i];
	}
	sc.sc_admin_up = sc.sc_admin_initialized = 1;
	sc.sc_rss_ready = 1;
	sc.sc_arpcom.ac_if.if_flags = IFF_UP;
	sc.sc_arpcom.ac_if.if_mtu = 1500;
	sc.sc_arpcom.ac_if.if_hardmtu = 9000;
	sc.sc_arpcom.ac_if.if_softc = &sc;
	sc.sc_reset_tq = &sc;
	sc.sc_pci_id = DEVICE_ID;
	dev_gone = dev_unconfigured = 0;
	task_pending = detached = 0;
	now_ns = 0;
	dev.running = true;
	admin_wedged = admin_refuse = reset_error = init_error = 0;
	feature_changed = 0;
	resets = admin_inits = interrupts = violations = clusters_freed = 0;
	admin_live = 1;
	if (ena_init(&sc) != 0 || violations != 0)
		printf("  setup failed\n");
}

/* Let time pass: the tick fires when due and queued recoveries run. */
static void
advance(int sec)
{
	while (sec-- > 0) {
		now_ns += 1000000000ULL;
		if (sc.sc_tick.armed && --sc.sc_tick.delay <= 0) {
			sc.sc_tick.armed = 0;
			ena_tick(&sc);
		}
		if (task_pending) {
			task_pending = 0;
			ena_reset_task(&sc);
		}
	}
}

/* ifconfig up / down */
static int
ifconfig(int up)
{
	struct ifnet *ifp = &sc.sc_arpcom.ac_if;

	if (up)
		ifp->if_flags |= IFF_UP;
	else
		ifp->if_flags &= ~IFF_UP;
	return ena_ioctl(ifp, SIOCSIFFLAGS, NULL);
}

/* The device announces its link; the admin handler queues the link task. */
static void
link_event(int state)
{
	sc.sc_link_pending = state;
	ena_link_task(&sc);
}

/* What ifconfig shows as "status: active". */
static int
active(void)
{
	struct ifmediareq ifmr;

	ena_media_status(&sc.sc_arpcom.ac_if, &ifmr);
	return (ifmr.ifm_status & IFM_ACTIVE) != 0 &&
	    sc.sc_arpcom.ac_if.if_link_state == LINK_STATE_FULL_DUPLEX;
}

static int
running(void)
{
	return sc.sc_up && ISSET(sc.sc_arpcom.ac_if.if_flags, IFF_RUNNING);
}

static void
result(const char *name, int ok)
{
	ok = ok && violations == 0;
	printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
	if (!ok) {
		printf("  running=%d admin_up=%u hal_running=%d quiesced=%d "
		    "unacked=%d resets=%d admin_inits=%d dev_queues=%d "
		    "host_rings=%d parked=%d freed=%d violations=%d\n",
		    running(), sc.sc_admin_up, dev.running, sc.sc_dev_quiesced,
		    sc.sc_io_unacked, resets, admin_inits, dev_queues(),
		    host_rings(), parked(), clusters_freed, violations);
		failed++;
	}
}

/* The low watermark of every RX ring is the whole ring. */
static int
rings_kept_full(void)
{
	unsigned int i;

	for (i = 0; i < NQ; i++) {
		if (queues[i].eq_rx_ring.lwm != 1023 ||
		    queues[i].eq_rx_ring.hwm != 1023)
			return 0;
	}
	return 1;
}

/* Every ring is filled before the interface is up, and again after. */
static int
rings_filled_again(void)
{
	unsigned int i;

	for (i = 0; i < NQ; i++) {
		if (queues[i].fills - queues[i].fills_up != 1 ||
		    queues[i].fills_up != 1)
			return 0;
	}
	return 1;
}

int
main(void)
{
	/* bring-up */
	setup();
	result("up: the RX rings are kept full", rings_kept_full());
	result("up: a ring left short is tried again once retries run",
	    rings_filled_again());

	/* ifconfig down */
	setup();
	ena_stop(&sc);
	result("down: queues destroyed, memory freed, no reset",
	    !running() && resets == 0 && dev_queues() == 0 &&
	    host_rings() == 0 && parked() == 0 && clusters_freed == 8 &&
	    sc.sc_admin_up && !sc.sc_io_unacked);

	setup();
	admin_wedged = 1;
	ena_stop(&sc);
	result("down, admin queue not answering: device reset before "
	    "anything is freed", !running() && resets == 1 &&
	    dev_queues() == 0 && host_rings() == 0 && parked() == 0 &&
	    !sc.sc_io_unacked);
	ena_init(&sc);
	result("up again after that: admin queue rebuilt", running() &&
	    resets == 2 && admin_inits == 1 && dev_queues() == 4);

	setup();
	admin_refuse = 1;
	ena_stop(&sc);
	result("down, device refuses DESTROY: device reset before anything "
	    "is freed", !running() && resets == 1 && dev_queues() == 0 &&
	    host_rings() == 0 && parked() == 0);

	setup();
	admin_wedged = 1;
	reset_error = ETIMEDOUT;
	ena_stop(&sc);
	result("down, device neither answers nor resets: its memory is kept",
	    !running() && resets == 1 && dev_queues() == 4 &&
	    host_rings() == 4 && parked() == 8 && clusters_freed == 0 &&
	    sc.sc_io_unacked);
	ena_init(&sc);
	result("up while it still does not reset: stays down, memory kept",
	    !running() && host_rings() == 4 && parked() == 8);
	reset_error = 0;
	ena_init(&sc);
	result("up once it resets: old memory freed, new queues created",
	    running() && dev_queues() == 4 && host_rings() == 4 &&
	    parked() == 0 && clusters_freed == 8 && !sc.sc_io_unacked);

	/* the HAL's part of it */
	setup();
	admin_wedged = 1;
	(void)ena_com_destroy_io_queue(&dev, 0);
	result("HAL: an unacknowledged DESTROY keeps the queue's rings",
	    dev.io_sq_queues[0].rings && dev.io_cq_queues[0].rings);
	admin_wedged = 0;
	dev.running = true;
	result("HAL: an acknowledged DESTROY frees them",
	    ena_com_destroy_io_queue(&dev, 0) == 0 &&
	    !dev.io_sq_queues[0].rings && !dev.io_cq_queues[0].rings);

	/* watchdog recovery */
	setup();
	admin_wedged = 1;
	ena_reset_task(&sc);
	result("recovery with a timed-out admin queue: rebuilt before I/O "
	    "restarts", running() && resets == 1 && admin_inits == 1 &&
	    dev_queues() == 4 && sc.sc_admin_up && !dev.polling &&
	    queues[0].eq_kst_resets == 1 && queues[1].eq_kst_resets == 1);
	admin_wedged = 1;
	ena_reset_task(&sc);
	result("repeated recovery", running() && resets == 2 &&
	    admin_inits == 2 && queues[0].eq_kst_resets == 2);

	setup();
	dev.running = false;
	ena_reset_task(&sc);
	result("recovery with the admin queue already marked dead",
	    running() && resets == 1 && admin_inits == 1);

	setup();
	reset_error = ETIMEDOUT;
	ena_reset_task(&sc);
	result("failed hardware reset: memory kept, admin handler masked",
	    !running() && !sc.sc_admin_up && !dev.running &&
	    host_rings() == 4 && clusters_freed == 0 && admin_live &&
	    admin_inits == 0 &&
	    sc.sc_arpcom.ac_if.if_link_state == LINK_STATE_DOWN &&
	    ena_intr_admin(&sc) == 0 && interrupts == 0);
	reset_error = 0;
	ena_init(&sc);
	result("retry after it: recovers", running() && resets == 2 &&
	    clusters_freed == 8);

	/* link state across a failed recovery */
	setup();
	link_event(LINK_STATE_FULL_DUPLEX);
	result("link up is reported", active());
	reset_error = ETIMEDOUT;
	ena_reset_task(&sc);
	result("failed recovery: link and media report down", !active() &&
	    sc.sc_arpcom.ac_if.if_link_state == LINK_STATE_DOWN &&
	    sc.sc_link_state == LINK_STATE_DOWN);
	link_event(LINK_STATE_FULL_DUPLEX);
	result("a link event while it is failed does not raise the link",
	    !active() &&
	    sc.sc_arpcom.ac_if.if_link_state == LINK_STATE_DOWN);
	reset_error = 0;
	ena_init(&sc);
	result("retry that works: link reported up again", running() &&
	    active());

	/* nobody at the console */
	setup();
	link_event(LINK_STATE_FULL_DUPLEX);
	reset_error = ETIMEDOUT;
	ena_reset_task(&sc);
	advance(20);
	result("device silent for 20s: recovery is tried again, less often",
	    !running() && !active() && resets >= 4 && resets <= 6);
	reset_error = 0;
	advance(30);
	result("device answers again: recovered without the operator",
	    running() && active() && !sc.sc_recover);

	setup();
	reset_error = ETIMEDOUT;
	ena_reset_task(&sc);
	advance(3600);
	result("device silent for an hour: attempts stay bounded",
	    !running() && resets >= 30 && resets <= 70);

	setup();
	reset_error = ETIMEDOUT;
	ena_reset_task(&sc);
	advance(5);
	ifconfig(0);
	resets = 0;
	advance(600);
	result("ifconfig down while it fails: retries stop", resets == 0 &&
	    !running());
	reset_error = 0;
	result("ifconfig up once it answers: comes up", ifconfig(1) == 0 &&
	    running());

	setup();
	ifconfig(0);
	sc.sc_admin_up = 0;
	reset_error = ETIMEDOUT;
	result("ifconfig up on a device that does not reset: fails",
	    ifconfig(1) != 0 && !running());
	reset_error = 0;
	advance(10);
	result("and comes up by itself once the device answers", running());

	/* the device is taken off the bus */
	setup();
	link_event(LINK_STATE_FULL_DUPLEX);
	dev_gone = 1;
	advance(3);
	result("device leaves the bus: noticed, link down, registers left "
	    "alone", !running() && !active() && resets == 0 &&
	    sc.sc_recover);
	advance(600);
	result("while it is gone: still no register access", resets == 0 &&
	    !running());
	dev_gone = 0;
	dev_unconfigured = 1;
	advance(600);
	result("a device put back unconfigured: registers still left alone",
	    resets == 0 && !running() && !active());
	dev_unconfigured = 0;
	advance(70);
	result("device is back and decoding: recovered", running() &&
	    active() && resets == 1);

	setup();
	init_error = EIO;
	ena_reset_task(&sc);
	result("failed admin initialization: interrupt-safe until a retry",
	    !running() && !sc.sc_admin_up && !dev.running &&
	    dev_queues() == 0 && admin_live && ena_intr_admin(&sc) == 0 &&
	    interrupts == 0);
	init_error = 0;
	ena_init(&sc);
	result("retry after it: recovers", running() && resets == 2 &&
	    admin_inits == 2);

	setup();
	feature_changed = 1;
	ena_reset_task(&sc);
	result("changed device identity is rejected", !running() &&
	    !sc.sc_admin_up && !dev.running && admin_live &&
	    dev_queues() == 0);

	setup();
	sc.sc_arpcom.ac_enaddr[0] = 2;		/* ifconfig lladdr, trunk(4) */
	ena_reset_task(&sc);
	result("recovery with the lladdr changed: same device, accepted",
	    running() && resets == 1);

	setup();
	ena_stop(&sc);
	ena_reset_task(&sc);
	result("stale recovery request leaves a stopped interface alone",
	    resets == 0 && admin_inits == 0 && !running());

	/* detach */
	setup();
	result("detach: device reset, everything freed",
	    ena_detach(&sc.sc_dev, 0) == 0 && detached && resets == 1 &&
	    host_rings() == 0 && parked() == 0 && clusters_freed == 8 &&
	    !admin_live);

	setup();
	dev_gone = 1;
	result("forced detach of a device that is off the bus: everything "
	    "freed", ena_detach(&sc.sc_dev, DETACH_FORCE) == 0 && detached &&
	    host_rings() == 0 && parked() == 0 && clusters_freed == 8);

	setup();
	reset_error = ETIMEDOUT;
	result("forced detach of a device that will not reset: detached, its "
	    "memory given up, not freed",
	    ena_detach(&sc.sc_dev, DETACH_FORCE) == 0 && detached &&
	    host_rings() == 4 && clusters_freed == 0 && admin_live);

	setup();
	reset_error = ETIMEDOUT;
	result("plain detach of a device that will not reset: refused",
	    ena_detach(&sc.sc_dev, 0) == EBUSY && !detached &&
	    host_rings() == 4 && clusters_freed == 0);

	setup();
	sc.sc_detaching = 1;
	ena_reset_task(&sc);
	ena_stop(&sc);
	result("no recovery and no bring-up once a detach has started",
	    resets == 0 && ena_init(&sc) == ENXIO && !running());

	setup();
	result("admin handler runs while the admin queue is up",
	    ena_intr_admin(&sc) == 1 && interrupts == 1);
	sc.sc_admin_up = 0;
	admin_live = 0;
	result("masked admin handler never touches destroyed rings",
	    ena_intr_admin(&sc) == 0 && interrupts == 1);

	printf("failed=%d\n", failed);
	return failed != 0;
}
