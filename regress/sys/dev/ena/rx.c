/*
 * RX regression: run ena_rxeof() on scripted ena_com_rx_pkt() results, and
 * ena_rx_fill() and its retry on a ring whose clusters can run out.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MCLBYTES 2048
#define M_PKTHDR 0x0002
#define M_IPV4_CSUM_IN_OK 0x0008
#define M_TCP_CSUM_IN_OK 0x0020
#define M_UDP_CSUM_IN_OK 0x0080
#define IFXF_LRO 0x200
#define BUS_DMASYNC_POSTREAD 0x02
#define BUS_DMASYNC_PREREAD 0x01
#define BUS_DMA_NOWAIT 0x0001
#define M_DONTWAIT 0x0002
#define SET(v, f) ((v) |= (f))
#define ISSET(v, f) ((v) & (f))
#define MBUF_LIST_INITIALIZER() { NULL, NULL, 0 }
#define ENA_PKT_MAX_BUFS 19
#define ENA_RX_CLEANUP_BUDGET 256
#define ENA_RX_RING_IDX_NEXT(idx, size) (((idx) + 1) & ((size) - 1))
#define ENA_DEVNAME(sc) "ena-test"
#define RING 8

enum ena_eth_io_l3_proto_index {
	ENA_ETH_IO_L3_PROTO_UNKNOWN = 0,
	ENA_ETH_IO_L3_PROTO_IPV4 = 8,
	ENA_ETH_IO_L3_PROTO_IPV6 = 11
};
enum ena_eth_io_l4_proto_index {
	ENA_ETH_IO_L4_PROTO_UNKNOWN = 0,
	ENA_ETH_IO_L4_PROTO_TCP = 12,
	ENA_ETH_IO_L4_PROTO_UDP = 13
};
struct ena_com_rx_buf_info {
	uint16_t len, req_id;
};
struct ena_com_rx_ctx {
	struct ena_com_rx_buf_info *ena_bufs;
	enum ena_eth_io_l3_proto_index l3_proto;
	enum ena_eth_io_l4_proto_index l4_proto;
	bool l3_csum_err, l4_csum_err;
	uint8_t l4_csum_checked;
	bool frag;
	uint32_t hash;
	uint16_t descs, max_bufs;
	uint8_t pkt_offset;
};
struct mbuf {
	struct mbuf *m_next, *m_nextpkt;
	char *m_data;
	unsigned int m_len;
	int m_flags;
	struct {
		int len;
		uint16_t csum_flags;
	} m_pkthdr;
	char cluster[MCLBYTES];
};
struct mbuf_list {
	struct mbuf *ml_head, *ml_tail;
	unsigned int ml_len;
};
struct bus_dmamap {
	unsigned int dm_mapsize;
	int loaded;
	struct {
		uint64_t ds_addr;
		unsigned int ds_len;
	} dm_segs[1];
};
struct ena_com_buf {
	uint64_t paddr;
	uint16_t len;
};
struct ena_rx_buf {
	struct mbuf *erx_mbuf;
	struct bus_dmamap *erx_map;
};
struct ifnet {
	int if_xflags;
};
struct ena_softc {
	struct {
		struct ifnet ac_if;
	} sc_arpcom;
	int sc_dmat, sc_reset_task, sc_up;
	int *sc_reset_tq;
};
struct ena_queue {
	struct ena_softc *eq_sc;
	struct ena_rx_buf *eq_rx_buf;
	uint16_t *eq_rx_free_ids;
	unsigned int eq_idx, eq_rx_ring_size, eq_rx_cons, eq_rx_prod;
	int *eq_ifiq, *eq_rx_sq, *eq_rx_cq;
	int eq_rx_ring, eq_rx_mtx, eq_rx_fault;
	int eq_rx_refill;		/* the retry timeout: 1 while pending */
	struct mbuf_list eq_rx_held;
	uint64_t eq_kst_rx_packets, eq_kst_rx_bytes, eq_kst_rx_errors;
	uint64_t eq_kst_rx_nobufs, eq_kst_rx_doorbells;
};

/* One scripted ena_com_rx_pkt() result. */
struct step {
	int rc;
	struct ena_com_rx_ctx ctx;
	struct ena_com_rx_buf_info bufs[2];
};

static struct step script[4];
static unsigned int nsteps, pos, hal_calls, resets, messages, refills, put;
static unsigned int lro_calls;
static char message[128];
static struct mbuf_list stack;
static struct mbuf pool[RING];
static struct bus_dmamap maps[RING];
static struct ena_rx_buf slots[RING];
static uint16_t free_ids[RING];
static struct ena_softc sc;
static struct ena_queue eq;
static int bad;

#define CHECK(c) do {							\
	if (!(c)) {							\
		printf("  failed: %s\n", #c);				\
		bad = 1;						\
	}								\
} while (0)

static void
ml_enqueue(struct mbuf_list *ml, struct mbuf *m)
{
	m->m_nextpkt = NULL;
	if (ml->ml_tail == NULL)
		ml->ml_head = m;
	else
		ml->ml_tail->m_nextpkt = m;
	ml->ml_tail = m;
	ml->ml_len++;
}

static void
ml_enlist(struct mbuf_list *to, struct mbuf_list *from)
{
	if (from->ml_head == NULL)
		return;
	if (to->ml_tail == NULL)
		to->ml_head = from->ml_head;
	else
		to->ml_tail->m_nextpkt = from->ml_head;
	to->ml_tail = from->ml_tail;
	to->ml_len += from->ml_len;
	memset(from, 0, sizeof(*from));
}

/* As the HAL does, an error leaves descs clear but may have filled bufs. */
static int
ena_com_rx_pkt(int *cq, int *sq, struct ena_com_rx_ctx *ctx)
{
	struct ena_com_rx_buf_info *bufs = ctx->ena_bufs;
	const struct step *s;

	(void)cq;
	(void)sq;
	hal_calls++;
	if (pos == nsteps)
		return 0;
	s = &script[pos++];
	memcpy(bufs, s->bufs, sizeof(s->bufs));
	if (s->rc != 0)
		return s->rc;
	*ctx = s->ctx;
	ctx->ena_bufs = bufs;
	return 0;
}

static void
bus_dmamap_sync(int tag, struct bus_dmamap *map, int off, unsigned int len,
    int ops)
{
	(void)tag;
	(void)map;
	(void)off;
	(void)len;
	(void)ops;
}

static void
bus_dmamap_unload(int tag, struct bus_dmamap *map)
{
	(void)tag;
	map->loaded = 0;
}

static int
task_add(int *tq, int *pending)
{
	(void)tq;
	if (*pending)
		return 0;
	*pending = 1;
	resets++;
	return 1;
}

static void
mtx_enter(int *mtx)
{
	(*mtx)++;
}

static void
mtx_leave(int *mtx)
{
	(*mtx)--;
}

static int
ifiq_input(int *ifiq, struct mbuf_list *ml)
{
	(void)ifiq;
	ml_enlist(&stack, ml);
	return 0;
}

static void
if_rxr_livelocked(int *rxr)
{
	(void)rxr;
}

static void
if_rxr_put(int *rxr, unsigned int n)
{
	*rxr -= n;
	put += n;
}

static void
ena_rx_fill(struct ena_queue *q)
{
	(void)q;
	refills++;
}

static void
tcp_softlro_glue(struct mbuf_list *ml, struct mbuf *m, struct ifnet *ifp)
{
	(void)ifp;
	lro_calls++;
	ml_enqueue(ml, m);
}

static int
drv_printf(const char *fmt, ...)
{
	va_list ap;
	size_t len;

	va_start(ap, fmt);
	vsnprintf(message, sizeof(message), fmt, ap);
	va_end(ap);
	len = strlen(message);
	if (len > 0 && strchr(message, '\n') == &message[len - 1]) {
		message[len - 1] = '\0';
		messages++;
	} else
		messages += 2;
	return 0;
}

#define printf drv_printf
#include "driver.c"
#undef printf

/*
 * The ring fill.  The model has clusters_left clusters to give, fails
 * load_failures DMA loads, and wants ring_target buffers in the ring.  The
 * retry timeout is pending while eq_rx_refill is set.
 */
static unsigned int clusters_left, load_failures, ring_target;
static unsigned int descs, doorbells, retry_adds, unlocked_fills;

static struct mbuf *
mclgetl(void)
{
	unsigned int i;

	if (clusters_left == 0)
		return NULL;
	for (i = 0; i < RING; i++) {
		if (pool[i].m_flags == 0) {
			clusters_left--;
			pool[i].m_flags = M_PKTHDR;
			pool[i].m_data = pool[i].cluster;
			return &pool[i];
		}
	}
	return NULL;
}
#define MCLGETL(m, how, len) mclgetl()

static void
m_freem(struct mbuf *m)
{
	m->m_flags = 0;
}

static unsigned int
if_rxr_get(int *rxr, unsigned int max)
{
	unsigned int n = ring_target - *rxr;

	if (n > max)
		n = max;
	*rxr += n;
	return n;
}

static unsigned int
if_rxr_inuse(int *rxr)
{
	return *rxr;
}

static int
bus_dmamap_load_mbuf(int tag, struct bus_dmamap *map, struct mbuf *m,
    int flags)
{
	(void)tag;
	(void)flags;
	if (load_failures > 0) {
		load_failures--;
		return ENOMEM;
	}
	map->loaded = 1;
	map->dm_mapsize = MCLBYTES;
	map->dm_segs[0].ds_addr = (uintptr_t)m->cluster;
	map->dm_segs[0].ds_len = MCLBYTES;
	return 0;
}

static int
ena_com_add_single_rx_desc(int *sq, struct ena_com_buf *buf, uint16_t req_id)
{
	(void)sq;
	if (req_id >= RING || slots[req_id].erx_mbuf == NULL ||
	    buf->paddr != (uintptr_t)slots[req_id].erx_mbuf->cluster ||
	    buf->len != MCLBYTES)
		return EINVAL;
	descs++;
	return 0;
}

static void
ena_com_write_sq_doorbell(int *sq)
{
	(void)sq;
	doorbells++;
}

/* Declared here: a driver that never looks is a driver that fails. */
int timeout_pending(int *);
int
timeout_pending(int *to)
{
	return *to;
}

static void
timeout_add(int *to, int ticks)
{
	(void)ticks;
	retry_adds++;
	*to = 1;
}

#define MUTEX_ASSERT_LOCKED(mtx) do {					\
	if (*(mtx) != 1)						\
		unlocked_fills++;					\
} while (0)

typedef unsigned int u_int;
#define ena_rx_fill drv_rx_fill
#define printf drv_printf
#include "fill.c"
#undef printf
#undef ena_rx_fill

/* A ring with a cluster posted in every slot. */
static void
setup(int lro)
{
	unsigned int i;

	memset(script, 0, sizeof(script));
	memset(&stack, 0, sizeof(stack));
	memset(&sc, 0, sizeof(sc));
	memset(&eq, 0, sizeof(eq));
	nsteps = pos = hal_calls = resets = messages = refills = put = 0;
	lro_calls = 0;
	for (i = 0; i < RING; i++) {
		struct mbuf *m = &pool[i];

		memset(m, 0, sizeof(*m));
		memset(m->cluster, 0xee, MCLBYTES);
		m->m_data = m->cluster;
		m->m_len = m->m_pkthdr.len = MCLBYTES;
		m->m_flags = M_PKTHDR;
		maps[i].dm_mapsize = MCLBYTES;
		maps[i].loaded = 1;
		slots[i].erx_mbuf = m;
		slots[i].erx_map = &maps[i];
		free_ids[i] = 0xffff;
	}
	sc.sc_arpcom.ac_if.if_xflags = lro ? IFXF_LRO : 0;
	sc.sc_reset_tq = &sc.sc_dmat;
	eq.eq_sc = &sc;
	eq.eq_rx_buf = slots;
	eq.eq_rx_free_ids = free_ids;
	eq.eq_rx_ring_size = RING;
}

static uint8_t
frame_byte(unsigned int n)
{
	return (uint8_t)(n * 7 + n / 253);
}

/*
 * The device stores a len-byte frame in n buffers starting at slot id,
 * the first of them off bytes in, and completes it.
 */
static struct step *
rx_frame(unsigned int id, unsigned int n, unsigned int off, unsigned int len)
{
	struct step *s = &script[nsteps++];
	unsigned int i, k, part, room, sent = 0;

	s->ctx.descs = n;
	s->ctx.pkt_offset = off;
	for (i = 0; i < n; i++, off = 0) {
		room = MCLBYTES - off;
		part = len - sent < room ? len - sent : room;
		for (k = 0; k < part; k++)
			pool[id + i].cluster[off + k] =
			    (char)frame_byte(sent + k);
		s->bufs[i].req_id = id + i;
		s->bufs[i].len = part;
		sent += part;
	}
	return s;
}

static void
rx_error(int rc)
{
	struct step *s = &script[nsteps++];

	s->rc = rc;
	s->bufs[0].req_id = RING - 1;
	s->bufs[0].len = 60;
}

static unsigned int
count(const struct mbuf_list *ml)
{
	const struct mbuf *m;
	unsigned int n = 0;

	for (m = ml->ml_head; m != NULL && n <= RING; m = m->m_nextpkt)
		n++;
	return n;
}

static const struct mbuf *
nth(const struct mbuf_list *ml, unsigned int n)
{
	const struct mbuf *m = ml->ml_head;

	while (m != NULL && n-- > 0)
		m = m->m_nextpkt;
	return m;
}

/* Is the packet the len-byte frame, all of it inside its clusters? */
static int
intact(const struct mbuf *m0, unsigned int len)
{
	const struct mbuf *m;
	unsigned int i, n = 0;

	if (m0 == NULL || !(m0->m_flags & M_PKTHDR) ||
	    m0->m_pkthdr.len != (int)len)
		return 0;
	for (m = m0; m != NULL; m = m->m_next) {
		if (m->m_data < m->cluster ||
		    (size_t)(m->m_data - m->cluster) + m->m_len > MCLBYTES)
			return 0;
		for (i = 0; i < m->m_len; i++, n++)
			if ((uint8_t)m->m_data[i] != frame_byte(n))
				return 0;
	}
	return n == len;
}

static int
slot_posted(unsigned int id)
{
	const struct mbuf *m = &pool[id];

	return slots[id].erx_mbuf == m && maps[id].loaded &&
	    m->m_data == m->cluster && m->m_len == MCLBYTES;
}

/*
 * A device fault: the ring is faulted and no longer reaped, the reset is
 * requested once with one line, nothing reaches the stack and the packets
 * reaped so far are parked.
 */
static void
check_fault(unsigned int held)
{
	unsigned int calls = hal_calls;

	CHECK(eq.eq_rx_fault == 1);
	CHECK(resets == 1);
	CHECK(messages == 1);
	CHECK(eq.eq_kst_rx_errors == 1);
	CHECK(stack.ml_len == 0);
	CHECK(count(&eq.eq_rx_held) == held && eq.eq_rx_held.ml_len == held);
	CHECK(ena_rxeof(&eq) == 0 && hal_calls == calls);
}

static int
verdict(const char *name)
{
	int failed = bad;

	printf("%s: %s", name, failed ? "FAIL" : "PASS");
	if (messages > 0)
		printf(" | %s", message);
	printf("\n");
	bad = 0;
	return failed;
}

static int
test_good(void)
{
	unsigned int i;

	setup(0);
	rx_frame(0, 1, 0, 60);
	rx_frame(1, 2, 0, 3000);
	rx_frame(3, 1, 0, MCLBYTES);
	CHECK(ena_rxeof(&eq) == 4);
	CHECK(eq.eq_rx_fault == 0 && resets == 0 && messages == 0);
	CHECK(stack.ml_len == 3);
	CHECK(intact(nth(&stack, 0), 60));
	CHECK(intact(nth(&stack, 1), 3000));
	CHECK(intact(nth(&stack, 2), MCLBYTES));
	CHECK(refills == 1 && put == 4 && eq.eq_rx_cons == 4);
	for (i = 0; i < 4; i++) {
		CHECK(free_ids[i] == i);
		CHECK(slots[i].erx_mbuf == NULL && !maps[i].loaded);
	}
	CHECK(slot_posted(4));
	CHECK(eq.eq_kst_rx_packets == 3);
	CHECK(eq.eq_kst_rx_bytes == 60 + 3000 + MCLBYTES);
	return verdict("frames in one and two buffers");
}

static int
test_error(const char *name, int rc, int lro)
{
	setup(lro);
	rx_frame(0, 1, 0, 60)->ctx.l4_proto = ENA_ETH_IO_L4_PROTO_TCP;
	rx_error(rc);
	rx_frame(1, 1, 0, 60);
	ena_rxeof(&eq);
	check_fault(1);
	CHECK(slot_posted(1));
	return verdict(name);
}

static int
test_error_quiet(void)
{
	setup(0);
	sc.sc_reset_task = 1;
	rx_error(EIO);
	ena_rxeof(&eq);
	CHECK(eq.eq_rx_fault == 1);
	CHECK(eq.eq_kst_rx_errors == 1);
	CHECK(resets == 0 && messages == 0);
	return verdict("error with the reset already requested");
}

static int
test_length(const char *name, unsigned int len, int second)
{
	unsigned int id = second ? 2 : 1;

	setup(0);
	rx_frame(0, 1, 0, 60);
	rx_frame(1, id, 0, second ? 3000 : 60)->bufs[id - 1].len = len;
	ena_rxeof(&eq);
	check_fault(id);
	CHECK(slot_posted(id));
	return verdict(name);
}

static int
test_offset(const char *name, unsigned int off, unsigned int n,
    unsigned int len)
{
	setup(0);
	rx_frame(0, n, off, len);
	CHECK(ena_rxeof(&eq) == (int)n);
	CHECK(eq.eq_rx_fault == 0 && messages == 0);
	CHECK(stack.ml_len == 1);
	CHECK(intact(stack.ml_head, len));
	return verdict(name);
}

static int
test_offset_overrun(const char *name, unsigned int off, unsigned int len)
{
	setup(0);
	rx_frame(0, 1, 0, 60);
	rx_frame(1, 1, 0, len)->ctx.pkt_offset = off;
	ena_rxeof(&eq);
	check_fault(1);
	CHECK(slot_posted(1));
	return verdict(name);
}

/*
 * Every combination of the completion's protocol and checksum bits, with
 * LRO off and on.  The L4 result counts only for an unfragmented TCP or
 * UDP packet the device says it checked, and only for that protocol.
 */
static int
test_csum(void)
{
	static const enum ena_eth_io_l3_proto_index l3s[] = {
		ENA_ETH_IO_L3_PROTO_UNKNOWN, ENA_ETH_IO_L3_PROTO_IPV4,
		ENA_ETH_IO_L3_PROTO_IPV6
	};
	static const enum ena_eth_io_l4_proto_index l4s[] = {
		ENA_ETH_IO_L4_PROTO_UNKNOWN, ENA_ETH_IO_L4_PROTO_TCP,
		ENA_ETH_IO_L4_PROTO_UDP
	};
	unsigned int n, a, b, lro, want, got, want_lro, wrong = 0;
	struct ena_com_rx_ctx *c;

	for (n = 0; n < 288; n++) {
		a = n / 96;
		b = n / 32 % 3;
		lro = (n & 16) != 0;
		setup(lro);
		c = &rx_frame(0, 1, 0, 60)->ctx;
		c->l3_proto = l3s[a];
		c->l4_proto = l4s[b];
		c->frag = n & 1;
		c->l3_csum_err = n & 2;
		c->l4_csum_err = n & 4;
		c->l4_csum_checked = (n & 8) != 0;

		want = 0;
		if (a == 1 && !c->l3_csum_err)
			want |= M_IPV4_CSUM_IN_OK;
		if (c->l4_csum_checked && !c->l4_csum_err && !c->frag)
			want |= b == 1 ? M_TCP_CSUM_IN_OK :
			    b == 2 ? M_UDP_CSUM_IN_OK : 0;
		want_lro = lro && b == 1 && !c->frag;

		ena_rxeof(&eq);
		got = stack.ml_len == 1 ?
		    stack.ml_head->m_pkthdr.csum_flags : 0xffff;
		if (got == want && lro_calls == want_lro)
			continue;
		if (wrong++ < 4)
			printf("  l3=%d l4=%d frag=%d l3_err=%d l4_err=%d "
			    "checked=%d lro=%u: flags 0x%x, expected 0x%x\n",
			    l3s[a], l4s[b], c->frag, c->l3_csum_err,
			    c->l4_csum_err, c->l4_csum_checked, lro, got,
			    want);
	}
	if (wrong > 0)
		printf("  %u of 288 completions wrong\n", wrong);
	CHECK(wrong == 0);
	return verdict("checksum flags by protocol, fragment and result");
}

/* An empty ring of RING entries that should hold RING - 1 buffers. */
static void
fill_setup(unsigned int clusters)
{
	unsigned int i;

	memset(&sc, 0, sizeof(sc));
	memset(&eq, 0, sizeof(eq));
	memset(pool, 0, sizeof(pool));
	memset(maps, 0, sizeof(maps));
	resets = messages = put = 0;
	descs = doorbells = retry_adds = unlocked_fills = load_failures = 0;
	clusters_left = clusters;
	ring_target = RING - 1;
	for (i = 0; i < RING; i++) {
		slots[i].erx_mbuf = NULL;
		slots[i].erx_map = &maps[i];
		free_ids[i] = i;
	}
	sc.sc_up = 1;
	sc.sc_reset_tq = &sc.sc_dmat;
	eq.eq_sc = &sc;
	eq.eq_rx_buf = slots;
	eq.eq_rx_free_ids = free_ids;
	eq.eq_rx_ring_size = RING;
}

/* As the interrupt handler does after reaping. */
static void
fill(void)
{
	mtx_enter(&eq.eq_rx_mtx);
	drv_rx_fill(&eq);
	mtx_leave(&eq.eq_rx_mtx);
}

/* The retry timeout comes due, if it is pending. */
static int
tick(void)
{
	if (!eq.eq_rx_refill)
		return 0;
	eq.eq_rx_refill = 0;
	ena_rx_refill(&eq);
	return 1;
}

static unsigned int
posted(void)
{
	unsigned int i, n = 0;

	for (i = 0; i < RING; i++)
		n += slots[i].erx_mbuf != NULL && maps[i].loaded;
	return n;
}

static int
test_fill_short(void)
{
	fill_setup(3);
	fill();
	CHECK(posted() == 3 && descs == 3 && eq.eq_rx_ring == 3);
	CHECK(eq.eq_kst_rx_nobufs == 1 && doorbells == 1);
	CHECK(eq.eq_rx_refill == 1 && retry_adds == 1);
	CHECK(unlocked_fills == 0);
	return verdict("no cluster for a ring part full: retry armed");
}

static int
test_fill_recovers(void)
{
	fill_setup(3);
	fill();
	clusters_left = RING;
	CHECK(tick() == 1);
	CHECK(posted() == RING - 1 && descs == RING - 1);
	CHECK(eq.eq_rx_ring == RING - 1 && doorbells == 2);
	CHECK(eq.eq_rx_refill == 0 && retry_adds == 1);
	CHECK(tick() == 0 && unlocked_fills == 0);
	return verdict("clusters are back: the retry fills the ring");
}

static int
test_fill_empty(void)
{
	fill_setup(0);
	fill();
	CHECK(posted() == 0 && doorbells == 0 && eq.eq_rx_refill == 1);
	clusters_left = RING;
	CHECK(tick() == 1 && posted() == RING - 1 && eq.eq_rx_refill == 0);
	return verdict("no cluster for an empty ring: retry armed");
}

/* While memory stays short there is one try a tick, and never two armed. */
static int
test_fill_stays_short(void)
{
	unsigned int i;

	fill_setup(3);
	fill();
	for (i = 0; i < 5; i++) {
		CHECK(tick() == 1);
		CHECK(eq.eq_rx_refill == 1 && posted() == 3);
	}
	CHECK(retry_adds == 6 && eq.eq_kst_rx_nobufs == 6);
	/* Interrupts of the queue meanwhile add no timeout of their own. */
	for (i = 0; i < 5; i++)
		fill();
	CHECK(retry_adds == 6 && eq.eq_rx_refill == 1);
	clusters_left = 1;
	CHECK(tick() == 1 && posted() == 4 && eq.eq_rx_refill == 1);
	CHECK(retry_adds == 7);
	return verdict("clusters stay short: one retry a tick");
}

static int
test_fill_load_fails(void)
{
	fill_setup(RING);
	load_failures = 1;
	fill();
	CHECK(posted() == 0 && eq.eq_kst_rx_nobufs == 1);
	CHECK(clusters_left == RING - 1 && pool[0].m_flags == 0);
	CHECK(eq.eq_rx_refill == 1);
	CHECK(tick() == 1 && posted() == RING - 1 && eq.eq_rx_refill == 0);
	return verdict("DMA load fails: cluster freed, retry armed");
}

/* Nothing is armed for an interface that is going down, short or empty. */
static int
test_fill_down(void)
{
	fill_setup(3);
	sc.sc_up = 0;
	fill();
	CHECK(posted() == 3 && eq.eq_rx_refill == 0 && retry_adds == 0);
	fill_setup(0);
	sc.sc_up = 0;
	fill();
	CHECK(posted() == 0 && eq.eq_rx_refill == 0 && retry_adds == 0);
	/* A retry that was pending when it went down posts nothing. */
	fill_setup(3);
	fill();
	sc.sc_up = 0;
	clusters_left = RING;
	CHECK(tick() == 1);
	CHECK(posted() == 3 && eq.eq_rx_refill == 0 && retry_adds == 1);
	return verdict("interface going down: no retry armed");
}

static int
test_fill_fault(void)
{
	fill_setup(3);
	eq.eq_rx_fault = 1;
	fill();
	CHECK(posted() == 0 && eq.eq_rx_refill == 0 && doorbells == 0);
	/* A slot that still holds a cluster faults the ring: no retry. */
	fill_setup(RING);
	fill();
	free_ids[eq.eq_rx_prod] = 0;
	eq.eq_rx_ring--;
	fill();
	CHECK(eq.eq_rx_fault == 1 && resets == 1 && eq.eq_rx_refill == 0);
	return verdict("faulted ring: nothing posted, no retry");
}

static int
test_fill_full(void)
{
	fill_setup(2 * RING);
	fill();
	CHECK(posted() == RING - 1 && doorbells == 1);
	CHECK(eq.eq_rx_refill == 0 && eq.eq_kst_rx_nobufs == 0);
	fill();
	CHECK(clusters_left == RING + 1 && doorbells == 1);
	CHECK(eq.eq_rx_refill == 0 && retry_adds == 0);
	return verdict("full ring: no allocation, no retry");
}

int
main(void)
{
	int failed = 0;

	failed += test_good();
	failed += test_error("ena_com_rx_pkt fails with EFAULT", EFAULT, 0);
	failed += test_error("ena_com_rx_pkt fails with ENOSPC", ENOSPC, 0);
	failed += test_error("ena_com_rx_pkt fails with EIO", EIO, 0);
	failed += test_error("ena_com_rx_pkt fails with LRO on", EIO, 1);
	failed += test_error_quiet();
	failed += test_length("length one above the cluster", MCLBYTES + 1, 0);
	failed += test_length("length 65535", 65535, 0);
	failed += test_length("second buffer too long", MCLBYTES + 1, 1);
	failed += test_offset("offset 2", 2, 1, 60);
	failed += test_offset("offset 255", 255, 1, 60);
	failed += test_offset("offset 2, two buffers", 2, 2, 3000);
	failed += test_offset("offset 64 fills the cluster", 64, 1,
	    MCLBYTES - 64);
	failed += test_offset_overrun("offset 1 with a full cluster", 1,
	    MCLBYTES);
	failed += test_offset_overrun("offset 255 one byte too far", 255,
	    MCLBYTES - 254);
	failed += test_csum();
	failed += test_fill_short();
	failed += test_fill_recovers();
	failed += test_fill_empty();
	failed += test_fill_stays_short();
	failed += test_fill_load_fails();
	failed += test_fill_down();
	failed += test_fill_fault();
	failed += test_fill_full();
	printf("failed=%d\n", failed);
	return failed != 0;
}
