/* TX regression: run the ENA transmit and completion paths on a ring model. */
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RING 1024
#define ENA_DEVNAME(sc) "ena-test"
#define ENA_PKT_MAX_BUFS 19
#define ENA_TX_CLEANUP_BUDGET 128
#define ENA_RX_CLEANUP_BUDGET 256
#define ENA_CLEANUP_PASSES 8
#define ENA_MAX_FRAME_LEN 9216
#define ENA_TX_RING_IDX_NEXT(idx, size) (((idx) + 1) & ((size) - 1))
#define ENA_COM_TRY_AGAIN (-1)
#define ENA_COM_INVAL EINVAL
#define ENA_COM_FAULT EFAULT
#define ETHER_HDR_LEN 14
#define ETHER_VLAN_ENCAP_LEN 4
#ifndef MAX
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#endif
#define MCLBYTES 2048
#define M_DEVBUF 0
#define M_WAITOK 0
#define M_ZERO 0
#define M_DONTWAIT 0
#define BUS_DMA_WAITOK 0
#define BUS_DMA_NOWAIT 0
#define BUS_DMA_64BIT 0
#define BUS_DMA_STREAMING 0
#define BUS_DMASYNC_PREWRITE 0
#define BUS_DMASYNC_POSTWRITE 0
#define bus_dmamap_sync(t, map, off, len, op) ((void)0)

/* Signed, unlike the kernel's: the driver compares one with an int. */
typedef long bus_size_t;
typedef uint64_t bus_addr_t;

struct mbuf {
	struct mbuf *m_next;
	int m_len;
	struct { int len; } m_pkthdr;
};
typedef struct bus_dmamap {
	bus_size_t _dm_size, _dm_maxsegsz, dm_mapsize;
	int _dm_segcnt, dm_nsegs;
	struct {
		bus_addr_t ds_addr;
		bus_size_t ds_len;
	} dm_segs[ENA_PKT_MAX_BUFS];
} *bus_dmamap_t;
struct ifqueue {
	void *ifq_softc;
	struct mbuf *ifq_pkt[2 * RING];
	unsigned int ifq_head, ifq_tail, ifq_errors, ifq_oactive;
};

/* The HAL: a submission queue that counts descriptors, a scripted CQ. */
struct ena_com_buf { bus_addr_t paddr; bus_size_t len; };
struct ena_com_tx_ctx {
	struct ena_com_buf *ena_bufs;
	void *push_header;
	uint16_t num_bufs, req_id, header_len;
};
struct ena_eth_io_intr_reg { uint32_t rx_delay, tx_delay; bool unmask; };
struct ena_com_io_sq { uint16_t tail, next_to_comp, most_bufs; };
struct ena_com_io_cq {
	int id[2 * RING];	/* a negative one is a corrupted descriptor */
	unsigned int head, count, unmasks;
	struct ena_eth_io_intr_reg reg;	/* as last written */
};

struct ena_tx_buf {
	struct mbuf *etx_mbuf;
	bus_dmamap_t etx_map;
	struct ena_com_buf etx_bufs[ENA_PKT_MAX_BUFS];
	uint16_t etx_nb_hw_desc;
};
struct ena_rx_buf { bus_dmamap_t erx_map; };
struct ena_softc {
	void *sc_dmat, *sc_reset_tq;
	int sc_up, sc_dev_quiesced, sc_reset_task;
	unsigned int sc_tx_max_bufs, sc_rx_intr_delay, sc_tx_intr_delay;
	uint32_t sc_max_mtu;
};
struct ena_queue {
	struct ena_softc *eq_sc;
	struct ifqueue *eq_ifq;
	struct ena_com_io_sq *eq_tx_sq;
	struct ena_com_io_cq *eq_tx_cq;
	struct ena_tx_buf *eq_tx_buf;
	struct ena_rx_buf *eq_rx_buf;
	uint16_t *eq_tx_free_ids, *eq_rx_free_ids;
	uint8_t *eq_tx_push_buf;
	unsigned int eq_idx, eq_tx_ring_size, eq_rx_ring_size, eq_tx_push_max;
	unsigned int eq_tx_prod, eq_tx_cons, eq_rx_prod, eq_rx_cons;
	unsigned int eq_tx_stall_ticks;
	int eq_rx_fault;
	uint64_t eq_tx_completions, eq_tx_stall_last;
	uint64_t eq_kst_tx_packets, eq_kst_tx_bytes, eq_kst_tx_errors;
	uint64_t eq_kst_tx_doorbells;
	int eq_tx_mtx;
};

static struct ena_softc sc;
static struct ena_queue eq;
static struct ifqueue ifq;
static struct ena_com_io_sq sq;
static struct ena_com_io_cq cq;
static int mbufs, messages, meta_descs, defrags, defrag_fails;
static int rx_pending, rx_passes;
static int lock_errors, stop_hook;
static int marked, reaped, order_errors;
struct ena_queue;
int ena_txeof(struct ena_queue *);
int ena_intr_queue(void *);

/* Not static: the driver under test may not call these two. */
int
model_printf(const char *fmt, ...)
{
	va_list ap;

	messages++;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	return 0;
}

int
task_add(void *tq, int *task)
{
	(void)tq;
	if (*task)
		return 0;
	*task = 1;
	return 1;
}

static void *
mallocarray(size_t n, size_t size, int type, int flags)
{
	void *p = calloc(n, size);

	(void)type;
	(void)flags;
	if (p == NULL)
		abort();
	return p;
}

static void
ena_queue_free(struct ena_softc *s, struct ena_queue *q, int rx_acked)
{
	(void)s;
	(void)q;
	(void)rx_acked;
}

/* mbufs: lengths only, counted so that a leak shows. */
static struct mbuf *
m_freem(struct mbuf *m)
{
	struct mbuf *n;

	for (; m != NULL; m = n) {
		n = m->m_next;
		free(m);
		mbufs--;
	}
	return NULL;
}

static int
m_defrag(struct mbuf *m, int how)
{
	(void)how;
	if (defrag_fails)
		return ENOBUFS;
	m_freem(m->m_next);
	m->m_next = NULL;
	m->m_len = m->m_pkthdr.len;
	defrags++;
	return 0;
}

static void
m_copydata(struct mbuf *m, int off, int len, void *p)
{
	(void)m;
	(void)off;
	(void)len;
	(void)p;
}

/*
 * bus_dma as on amd64 and arm64: a packet longer than the map is EINVAL,
 * one needing more segments than the map has is EFBIG.  Each mbuf is one
 * contiguous run, split where it exceeds the map's segment size.
 */
static int
bus_dmamap_create(void *t, bus_size_t size, int nsegments, bus_size_t maxsegsz,
    bus_size_t boundary, int flags, bus_dmamap_t *mapp)
{
	bus_dmamap_t map = mallocarray(1, sizeof(*map), 0, 0);

	(void)t;
	(void)boundary;
	(void)flags;
	if (nsegments < 1 || nsegments > ENA_PKT_MAX_BUFS)
		abort();
	map->_dm_size = size;
	map->_dm_segcnt = nsegments;
	map->_dm_maxsegsz = maxsegsz;
	*mapp = map;
	return 0;
}

static void
bus_dmamap_unload(void *t, bus_dmamap_t map)
{
	(void)t;
	map->dm_mapsize = 0;
	map->dm_nsegs = 0;
}

static int
bus_dmamap_load_mbuf(void *t, bus_dmamap_t map, struct mbuf *m0, int flags)
{
	struct mbuf *m;
	bus_size_t left, len;
	int seg = 0;

	(void)flags;
	bus_dmamap_unload(t, map);
	if (m0->m_pkthdr.len > map->_dm_size)
		return EINVAL;
	for (m = m0; m != NULL; m = m->m_next) {
		for (left = m->m_len; left > 0; left -= len) {
			if (seg == map->_dm_segcnt)
				return EFBIG;
			len = left < map->_dm_maxsegsz ? left :
			    map->_dm_maxsegsz;
			map->dm_segs[seg].ds_addr = 0x1000 * (seg + 1);
			map->dm_segs[seg++].ds_len = len;
		}
	}
	map->dm_mapsize = m0->m_pkthdr.len;
	map->dm_nsegs = seg;
	return 0;
}

static struct mbuf *
ifq_dequeue(struct ifqueue *q)
{
	return q->ifq_head == q->ifq_tail ? NULL : q->ifq_pkt[q->ifq_head++];
}

static void
ifq_purge(struct ifqueue *q)
{
	while (q->ifq_head != q->ifq_tail)
		m_freem(q->ifq_pkt[q->ifq_head++]);
}

/* The lock on completion reaping: never taken twice, never left open. */
static void
mtx_enter(int *mtx)
{
	if ((*mtx)++ != 0)
		lock_errors++;
}

static void
mtx_leave(int *mtx)
{
	if (--(*mtx) != 0)
		lock_errors++;
}

/*
 * ena_start() marks the queue and then reads the ring; the interrupt frees
 * the ring and then reads the mark.  Each needs a barrier between its
 * store and its load, or both can miss the other's store.
 */
static void
membar_sync(void)
{
	marked = reaped = 0;
}

/*
 * With stop_hook set, the device completes everything in flight and its
 * interrupt runs just before the queue is marked as stopped.
 */
static void complete(unsigned int);
static unsigned int inflight(void);

static void
ifq_set_oactive(struct ifqueue *q)
{
	if (stop_hook) {
		stop_hook = 0;
		complete(inflight());
		ena_intr_queue(q->ifq_softc);
	}
	q->ifq_oactive = 1;
	marked = 1;
}

static void
ifq_clr_oactive(struct ifqueue *q)
{
	q->ifq_oactive = 0;
	marked = 0;
}

static unsigned int
ifq_is_oactive(struct ifqueue *q)
{
	if (reaped)
		order_errors++;
	return q->ifq_oactive;
}

/* Restarting runs ena_start(), which may reap: not with the lock held. */
static void
ifq_restart(struct ifqueue *q)
{
	if (((struct ena_queue *)q->ifq_softc)->eq_tx_mtx != 0)
		lock_errors++;
	q->ifq_oactive = 0;
}

/* Host placement only: nothing is pushed, the driver maps every byte. */
static unsigned int
ena_tx_push_len(struct ena_queue *q, struct mbuf *m)
{
	(void)q;
	(void)m;
	return 0;
}

static void
ena_tx_csum(struct ena_com_tx_ctx *ctx, struct mbuf *m)
{
	(void)ctx;
	(void)m;
}

static bool
ena_com_sq_have_enough_space(struct ena_com_io_sq *s, uint16_t descs)
{
	uint16_t used = s->tail - s->next_to_comp;

	if (marked)
		order_errors++;
	return RING - 1 - used >= descs;
}

static bool
ena_com_is_doorbell_needed(struct ena_com_io_sq *s, struct ena_com_tx_ctx *ctx)
{
	(void)s;
	(void)ctx;
	return false;
}

static void
ena_com_write_sq_doorbell(struct ena_com_io_sq *s)
{
	(void)s;
}

static int
ena_com_prepare_tx(struct ena_com_io_sq *s, struct ena_com_tx_ctx *ctx,
    int *nb_hw_desc)
{
	*nb_hw_desc = ctx->num_bufs + meta_descs;
	s->tail += *nb_hw_desc;
	if (ctx->num_bufs > s->most_bufs)
		s->most_bufs = ctx->num_bufs;
	return 0;
}

static void
ena_com_comp_ack(struct ena_com_io_sq *s, uint16_t descs)
{
	s->next_to_comp += descs;
	reaped = 1;
}

/* As the HAL: only a well-formed completion moves the head. */
static int
ena_com_tx_comp_req_id_get(struct ena_com_io_cq *c, uint16_t *req_id)
{
	if (c->head == c->count)
		return ENA_COM_TRY_AGAIN;
	if (c->id[c->head] < 0)
		return ENA_COM_FAULT;
	*req_id = c->id[c->head];
	if (*req_id >= RING)
		return ENA_COM_INVAL;
	c->head++;
	return 0;
}

static void
ena_com_update_intr_reg(struct ena_eth_io_intr_reg *reg, uint32_t rx_delay,
    uint32_t tx_delay, bool unmask, bool no_moderation)
{
	reg->rx_delay = rx_delay;
	reg->tx_delay = tx_delay;
	reg->unmask = unmask;
	(void)no_moderation;
}

static void
ena_com_unmask_intr(struct ena_com_io_cq *c, struct ena_eth_io_intr_reg *reg)
{
	c->reg = *reg;
	c->unmasks++;
}

/* The RX half of the interrupt: reaps up to a budget of what is pending. */
static int
ena_rxeof(struct ena_queue *q)
{
	int done = rx_pending < ENA_RX_CLEANUP_BUDGET ? rx_pending :
	    ENA_RX_CLEANUP_BUDGET;

	(void)q;
	rx_passes++;
	rx_pending -= done;
	return done;
}

#define printf model_printf
#include "driver.c"
#undef printf

static void
setup(unsigned int max_bufs, uint32_t max_mtu)
{
	memset(&sc, 0, sizeof(sc));
	memset(&eq, 0, sizeof(eq));
	memset(&ifq, 0, sizeof(ifq));
	memset(&sq, 0, sizeof(sq));
	memset(&cq, 0, sizeof(cq));
	mbufs = messages = defrags = defrag_fails = rx_pending = rx_passes = 0;
	lock_errors = stop_hook = 0;
	marked = reaped = order_errors = 0;
	meta_descs = 1;
	sc.sc_up = 1;
	sc.sc_reset_tq = &sc;
	sc.sc_tx_max_bufs = max_bufs;
	sc.sc_max_mtu = max_mtu;
	eq.eq_sc = &sc;
	eq.eq_ifq = &ifq;
	eq.eq_tx_sq = &sq;
	eq.eq_tx_cq = &cq;
	eq.eq_tx_ring_size = RING;
	eq.eq_rx_ring_size = 1;
	ifq.ifq_softc = &eq;
	if (ena_queue_alloc(&sc, &eq) != 0)
		abort();
}

/* Queue n packets of len bytes in chains of nm mbufs and start the queue. */
static void
xmit(int n, int nm, int len)
{
	struct mbuf *m, **mp;
	int i;

	while (n-- > 0) {
		mp = &ifq.ifq_pkt[ifq.ifq_tail++];
		for (i = 0; i < nm; i++) {
			m = mallocarray(1, sizeof(*m), 0, 0);
			m->m_len = len / nm + (i == 0 ? len % nm : 0);
			m->m_pkthdr.len = len;
			*mp = m;
			mp = &m->m_next;
			mbufs++;
		}
	}
	ena_start(&ifq);
}

/* The device completes the n oldest packets in flight. */
static void
complete(unsigned int n)
{
	unsigned int i = eq.eq_tx_cons + (cq.count - cq.head);

	while (n-- > 0)
		cq.id[cq.count++] = eq.eq_tx_free_ids[i++ & (RING - 1)];
}

static unsigned int
inflight(void)
{
	unsigned int i, n = 0;

	for (i = 0; i < RING; i++)
		n += eq.eq_tx_buf[i].etx_mbuf != NULL;
	return n;
}

static int
sq_free(void)
{
	return RING - 1 - (uint16_t)(sq.tail - sq.next_to_comp);
}

/*
 * The ring accounting: every posted descriptor belongs to a packet in
 * flight, each free req_id is free and is in the free ring once, and
 * every mbuf is either in flight or still queued.
 */
static bool
consistent(void)
{
	bool seen[RING] = { false };
	unsigned int i, id, n = inflight(), descs = 0;
	struct mbuf *m;
	int live = 0;

	for (i = 0; i < RING; i++) {
		if (eq.eq_tx_buf[i].etx_mbuf != NULL)
			descs += eq.eq_tx_buf[i].etx_nb_hw_desc;
		for (m = eq.eq_tx_buf[i].etx_mbuf; m != NULL; m = m->m_next)
			live++;
	}
	for (i = ifq.ifq_head; i < ifq.ifq_tail; i++) {
		for (m = ifq.ifq_pkt[i]; m != NULL; m = m->m_next)
			live++;
	}
	if (((eq.eq_tx_prod - eq.eq_tx_cons) & (RING - 1)) != n ||
	    (uint16_t)(sq.tail - sq.next_to_comp) != descs || live != mbufs)
		return false;
	for (i = 0; i < RING - n; i++) {
		id = eq.eq_tx_free_ids[(eq.eq_tx_prod + i) & (RING - 1)];
		if (seen[id] || eq.eq_tx_buf[id].etx_mbuf != NULL)
			return false;
		seen[id] = true;
	}
	return true;
}

static int
result(const char *name, bool ok)
{
	printf("%s: %s inflight=%u pending=%u sqfree=%d bufs=%u defrags=%d "
	    "reset=%d errors=%u rxleft=%d passes=%d\n", name,
	    ok ? "PASS" : "FAIL", inflight(), cq.count - cq.head, sq_free(),
	    sq.most_bufs, defrags, sc.sc_reset_task,
	    (unsigned int)eq.eq_kst_tx_errors, rx_pending, rx_passes);
	return !ok;
}

/*
 * With some of the packets sent already reaped, the device writes a
 * completion that names no packet in flight, then valid ones.  It must be
 * counted and answered with one reset request, and the ring must stay
 * usable and intact however often it happens.
 */
static int
run_bad(const char *name, int sent, int reaped, int id)
{
	bool ok;

	setup(ENA_PKT_MAX_BUFS, 9001);
	xmit(sent, 1, 100);
	complete(reaped);
	ena_intr_queue(&eq);
	cq.id[cq.count++] = id;
	complete(sent - reaped);
	ena_intr_queue(&eq);
	ok = consistent() && inflight() == (unsigned int)(sent - reaped) &&
	    sc.sc_reset_task == 1 && messages == 1 &&
	    eq.eq_kst_tx_errors == 1;
	xmit(5, 1, 100);
	ok = ok && !ifq.ifq_oactive && ifq.ifq_head == ifq.ifq_tail;
	cq.id[cq.count++] = id;
	ena_intr_queue(&eq);
	ena_intr_queue(&eq);
	ok = ok && consistent() && messages == 1;
	return result(name, ok);
}

/*
 * One interrupt, then silence: the device does not signal again for what
 * the handler leaves in the completion queues, so nothing may be left.
 */
static int
run_burst(const char *name, int packets, int with_meta, int rx)
{
	unsigned int sent;
	bool ok;

	setup(ENA_PKT_MAX_BUFS, 9001);
	meta_descs = with_meta;
	xmit(packets, 1, 100);
	sent = inflight();
	complete(sent);
	rx_pending = rx;
	ok = ena_intr_queue(&eq) == (sent > 0 || rx > 0);
	ok = ok && cq.head == cq.count && inflight() == 0 && consistent() &&
	    rx_pending == 0 && cq.unmasks == 1 && !ifq.ifq_oactive;
	return result(name, ok);
}

/*
 * A full ring whose packets the device has completed, with no interrupt
 * yet: the next start reaps them itself and the queue does not stay
 * stopped.
 */
static int
run_reap(void)
{
	unsigned int sent, queued;
	bool ok;

	setup(ENA_PKT_MAX_BUFS, 9001);
	xmit(RING / 2 + 64, 1, 100);
	sent = inflight();
	queued = ifq.ifq_tail - ifq.ifq_head;
	ok = ifq.ifq_oactive && queued > 0 && queued < sent;
	ifq.ifq_oactive = 0;
	complete(sent);
	ena_start(&ifq);
	ok = ok && !ifq.ifq_oactive && ifq.ifq_head == ifq.ifq_tail &&
	    cq.head > 0 && eq.eq_tx_completions == cq.head &&
	    inflight() == sent - cq.head + queued && consistent() &&
	    lock_errors == 0 && cq.unmasks == 0;
	return result("full ring already completed, start reaps", ok);
}

/*
 * The interrupt reaps the whole ring between the last look at it and the
 * queue being marked as stopped.  No completion is left to restart the
 * queue, so start must notice by itself.
 */
static int
run_stop_race(void)
{
	bool ok;

	setup(ENA_PKT_MAX_BUFS, 9001);
	stop_hook = 1;
	xmit(RING / 2 + 64, 1, 100);
	ok = stop_hook == 0 && !ifq.ifq_oactive &&
	    ifq.ifq_head == ifq.ifq_tail && inflight() > 0 &&
	    inflight() < RING / 2 && consistent() && lock_errors == 0;
	return result("ring reaped while the queue was being stopped", ok);
}

/*
 * Stopping the queue and restarting it from the interrupt: a barrier sits
 * between the mark and the second look at the ring, and between freeing
 * the ring and reading the mark.
 */
static int
run_order(void)
{
	bool ok;

	setup(ENA_PKT_MAX_BUFS, 9001);
	xmit(RING / 2 + 64, 1, 100);
	ok = ifq.ifq_oactive && order_errors == 0;
	complete(inflight());
	ena_intr_queue(&eq);
	ok = ok && !ifq.ifq_oactive && order_errors == 0 && consistent();
	return result("stop and restart are ordered by barriers", ok);
}

/* The vector is rearmed with the intervals negotiated with the device. */
static int
run_rearm(const char *name, unsigned int rx, unsigned int tx)
{
	bool ok;

	setup(ENA_PKT_MAX_BUFS, 9001);
	sc.sc_rx_intr_delay = rx;
	sc.sc_tx_intr_delay = tx;
	xmit(4, 1, 100);
	complete(inflight());
	ena_intr_queue(&eq);
	ok = cq.unmasks == 1 && cq.reg.unmask && cq.reg.rx_delay == rx &&
	    cq.reg.tx_delay == tx;
	return result(name, ok);
}

/* Completions that never stop arriving must not keep the handler. */
static int
run_bounded(void)
{
	bool ok;

	setup(ENA_PKT_MAX_BUFS, 9001);
	rx_pending = 1 << 30;
	ena_intr_queue(&eq);
	ok = rx_passes >= RING / ENA_RX_CLEANUP_BUDGET && rx_passes <= 64 &&
	    cq.unmasks == 1;
	return result("endless RX completions, bounded passes", ok);
}

/*
 * One packet in a chain of nm mbufs on a device that takes max_bufs data
 * buffers per packet: it goes out in at most that many, or not at all.
 */
static int
run_chain(const char *name, unsigned int max_bufs, int nm, int fail,
    int expect_defrags)
{
	bool ok;

	setup(max_bufs, 9001);
	defrag_fails = fail;
	xmit(1, nm, 1400);
	ok = consistent() && sq.most_bufs <= max_bufs &&
	    defrags == expect_defrags && inflight() == (fail ? 0U : 1U) &&
	    ifq.ifq_errors == (fail ? 1U : 0U);
	return result(name, ok);
}

/*
 * The queue stops only when a packet of the most buffers the device takes
 * may no longer fit, and never overruns the ring.
 */
static int
run_reserve(unsigned int max_bufs)
{
	bool ok;

	setup(max_bufs, 9001);
	xmit(RING, max_bufs, 1400);
	ok = consistent() && ifq.ifq_oactive && sq.most_bufs == max_bufs &&
	    sq_free() >= 0 && sq_free() < (int)max_bufs + 2;
	return result("ring space reserved for the device limit", ok);
}

/*
 * The device's LLQ window takes an entry once.  A region copy may store a
 * word more than once; the model's counts itself.
 */
struct ena_bus {
	int mem_bar_t;
	uint64_t *mem_bar_h;
};
typedef uintptr_t vaddr_t;
static int region_copies;

static void
bus_space_write_region_8(int t, uint64_t *h, bus_size_t o,
    const uint64_t *src, bus_size_t n)
{
	(void)t;
	region_copies++;
	memmove((char *)h + o, src, n * 8);
}

static void *
bus_space_vaddr(int t, uint64_t *h)
{
	(void)t;
	return h;
}

#include "plat.h"

/* The stores must be ones the compiler may not merge into a string copy. */
void (*const llq_write)(volatile uint64_t *, const uint64_t *, size_t) =
    ena_llq_write;

static int
run_llq(const char *name, unsigned int size, unsigned int slot)
{
	uint64_t window[4 * 32 + 2], entry[32];
	struct ena_bus bus = { 0, window + 1 };
	unsigned int i, words = size / 8;
	bool ok = true;

	(void)bus;
	(void)bus_space_write_region_8;
	(void)bus_space_vaddr;
	for (i = 0; i < sizeof(window) / sizeof(window[0]); i++)
		window[i] = 0xdeadbeef00000000ULL + i;
	for (i = 0; i < 32; i++)
		entry[i] = 0x0102030405060708ULL * (i + 1);
	region_copies = 0;

	ENA_MEMCPY_TO_DEVICE_64(&bus, (uint8_t *)(window + 1) + slot * size,
	    (uint8_t *)entry, size);

	for (i = 0; i < sizeof(window) / sizeof(window[0]); i++) {
		unsigned int first = 1 + slot * words;

		if (i >= first && i < first + words)
			ok = ok && window[i] == entry[i - first];
		else
			ok = ok && window[i] == 0xdeadbeef00000000ULL + i;
	}
	for (i = 0; i < 32; i++)
		ok = ok && entry[i] == 0x0102030405060708ULL * (i + 1);
	return result(name, ok && region_copies == 0);
}

/* The longest frame the interface can be set to send, VLAN tag included. */
static int
run_mtu(const char *name, unsigned int max_bufs, uint32_t max_mtu, int nm)
{
	bool ok;

	setup(max_bufs, max_mtu);
	xmit(1, nm, max_mtu + ETHER_HDR_LEN + ETHER_VLAN_ENCAP_LEN);
	ok = consistent() && inflight() == 1 && ifq.ifq_errors == 0 &&
	    eq.eq_kst_tx_errors == 0 && sq.most_bufs <= max_bufs;
	return result(name, ok);
}

int
main(void)
{
	int failed = 0;

	failed += run_bad("repeated completion, idle queue", 1, 1, 0);
	failed += run_bad("repeated completion, busy queue", 8, 4, 1);
	failed += run_bad("completion for a slot never used", 8, 4, 500);
	failed += run_bad("out-of-range completion", 8, 4, RING);
	failed += run_bad("corrupted completion", 8, 4, -1);
	failed += run_burst("interrupt with nothing pending", 0, 1, 0);
	failed += run_burst("300 TX completions, one interrupt", 300, 1, 0);
	failed += run_burst("full TX ring completed, one interrupt", 2 * RING,
	    0, 0);
	failed += run_burst("600 RX buffers, one interrupt", 0, 1, 600);
	failed += run_bounded();
	failed += run_reap();
	failed += run_stop_race();
	failed += run_order();
	failed += run_rearm("rearm with the negotiated intervals", 5, 16);
	failed += run_rearm("rearm without interrupt moderation", 0, 0);
	failed += run_chain("chain at the device limit", 4, 4, 0, 0);
	failed += run_chain("chain longer than the device limit", 4, 10, 0, 1);
	failed += run_chain("chain too long, m_defrag fails", 4, 10, 1, 0);
	failed += run_reserve(4);
	failed += run_mtu("frame at the largest MTU", ENA_PKT_MAX_BUFS, 9216,
	    5);
	failed += run_mtu("frame at the largest MTU, one buffer", 1, 9216, 5);
	failed += run_llq("LLQ entry of 128 bytes, stored once", 128, 0);
	failed += run_llq("LLQ entry of 128 bytes, last slot", 128, 3);
	failed += run_llq("LLQ entry of 256 bytes, stored once", 256, 1);
	printf("failed=%d cases=24\n", failed);
	return failed != 0;
}
