/* Config regression: what the driver makes of the device's limits. */
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define BIT(n) (1UL << (n))
#define GENMASK(h, l) (((~0U) - (1U << (l)) + 1) & (~0U >> (32 - 1 - (h))))
#include "ena_common_defs.h"
#include "ena_admin_defs.h"
#include "driver.h"

#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#define powerof2(x) ((((x) - 1) & (x)) == 0)
#define ISSET(t, f) ((t) & (f))
#define SET(t, f) ((t) |= (f))
#define CLR(t, f) ((t) &= ~(f))
#define u_long unsigned long
#define caddr_t char *

#define ENA_DEVNAME(sc) "ena-test"
#define ENA_COM_TRY_AGAIN (-1)
#define ETHER_ADDR_LEN 6
#define ETHERMTU 1500
#define IFNAMSIZ 16
#define IFF_UP 0x1
#define IFF_BROADCAST 0x2
#define IFF_RUNNING 0x40
#define IFF_SIMPLEX 0x800
#define IFF_MULTICAST 0x8000
#define IFXF_MPSAFE 0x1
#define IFXF_LRO 0x200
#define IFCAP_CSUM_IPv4 0x1
#define IFCAP_CSUM_TCPv4 0x2
#define IFCAP_CSUM_UDPv4 0x4
#define IFCAP_VLAN_MTU 0x10
#define IFCAP_CSUM_TCPv6 0x80
#define IFCAP_CSUM_UDPv6 0x100
#define IFCAP_LRO 0x4000
#define IFM_IMASK 0
#define IFM_ETHER 0
#define IFM_AUTO 0
enum {
	SIOCSIFADDR = 1,
	SIOCSIFFLAGS,
	SIOCSIFMTU,
	SIOCGIFMEDIA,
	SIOCSIFMEDIA,
	SIOCGIFRXR
};

struct ifqueue {
	int unused;
};
struct ifnet {
	char if_xname[IFNAMSIZ];
	void *if_softc;
	unsigned short if_flags;
	int if_xflags;
	int (*if_ioctl)(struct ifnet *, u_long, caddr_t);
	void (*if_qstart)(struct ifqueue *);
	void (*if_watchdog)(struct ifnet *);
	uint32_t if_mtu, if_hardmtu, if_capabilities;
	struct ifqueue if_snd, *if_ifqs[1];
};
struct ifreq {
	int ifr_mtu;
	void *ifr_data;
};
struct arpcom {
	struct ifnet ac_if;
	uint8_t ac_enaddr[ETHER_ADDR_LEN];
};
struct ena_eth_io_intr_reg {
	uint32_t intr_control;
};
struct ena_com_dev {
	uint32_t supported_features;
	enum ena_admin_placement_policy_type tx_mem_queue_type;
};
struct ena_queue {
	int eq_rx_ring, eq_rx_mtx, eq_tx_cq, eq_rx_cq;
	unsigned int eq_rx_ring_size;
};
struct ena_softc {
	struct arpcom sc_arpcom;
	struct ena_com_dev *sc_ena_dev;
	struct ena_queue *sc_queues;
	unsigned int sc_nqueues, sc_admin_up;
	unsigned int sc_tx_ring_size, sc_rx_ring_size, sc_tx_max_bufs;
	uint32_t sc_max_mtu, sc_tx_offload_cap;
	int sc_media, sc_up, sc_tick;
	int sc_detaching, sc_io_unacked, sc_recover;
	uint64_t sc_keep_alive_ts;
};

/* The device: its MTU, how it answers the MTU command, what it was asked. */
static struct {
	uint32_t mtu;
	int mtu_answer;
	unsigned int mtu_cmds, creates, stops;
} hw;

static char console[256];

/* Not static: the driver code below may have no printf() to redirect. */
int model_printf(const char *, ...);

int
model_printf(const char *fmt, ...)
{
	size_t len = strlen(console);
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(console + len, sizeof(console) - len, fmt, ap);
	va_end(ap);
	return 0;
}

static int
model_fls(unsigned int v)
{
	int bit = 0;

	for (; v != 0; v >>= 1)
		bit++;
	return bit;
}

int ena_ioctl(struct ifnet *, u_long, caddr_t);
int ena_init(struct ena_softc *);

static void
ena_start(struct ifqueue *ifq)
{
	(void)ifq;
}

/* As ether_ifattach() in sys/net/if_ethersubr.c treats the two MTUs. */
static void
ether_ifattach(struct ifnet *ifp)
{
	ifp->if_mtu = ETHERMTU;
	if (ifp->if_hardmtu == 0)
		ifp->if_hardmtu = ETHERMTU;
}

static int
ether_ioctl(struct ifnet *ifp, struct arpcom *ac, u_long cmd, caddr_t data)
{
	(void)ifp;
	(void)ac;
	(void)cmd;
	(void)data;
	return ENOTTY;
}

/* Recovery is not under test here: the device is present and healthy. */
static int
ena_dev_present(struct ena_softc *sc)
{
	(void)sc;
	return 1;
}

static void
ena_link_update(struct ena_softc *sc)
{
	(void)sc;
}

static void
ena_recover_later(struct ena_softc *sc, int error)
{
	(void)sc;
	(void)error;
}

static void
timeout_del(int *t)
{
	*t = 0;
}

static int
ena_com_set_dev_mtu(struct ena_com_dev *d, uint32_t mtu)
{
	(void)d;
	hw.mtu_cmds++;
	if (hw.mtu_answer == 0)
		hw.mtu = mtu;
	return hw.mtu_answer;
}

static int
ena_create_io_queues(struct ena_softc *softc)
{
	(void)softc;
	hw.creates++;
	return 0;
}

static void
ena_stop(struct ena_softc *softc)
{
	CLR(softc->sc_arpcom.ac_if.if_flags, IFF_RUNNING);
	softc->sc_up = 0;
	hw.stops++;
}

/* <string.h> may or may not offer strlcpy() under -std=c99. */
#undef strlcpy
#define strlcpy(dst, src, len) snprintf((dst), (len), "%s", (src))
#define ifq_init_maxlen(ifq, len) ((void)(ifq))
#define ifmedia_init(media, mask, change, status) ((void)(media))
#define ifmedia_add(media, word, data, aux) ((void)(media))
#define ifmedia_set(media, word) ((void)(media))
#define ifmedia_ioctl(ifp, ifr, media, cmd) 0
#define if_attach(ifp) ((void)(ifp))
#define if_attach_iqueues(ifp, n) ((void)(ifp))
#define if_attach_queues(ifp, n) ((void)(ifp))
#define splnet() 0
#define splx(s) ((void)(s))
#define ena_rxrinfo(softc, info) 0
#define atomic_load_int(p) (*(p))
#define ena_com_get_admin_running_state(d) true
#define ena_reset_device(softc) 0
#define ena_rss_configure(softc) ((void)(softc))
#define if_rxr_init(ring, lwm, hwm) ((void)(ring))
#define mtx_enter(mtx) ((void)(mtx))
#define mtx_leave(mtx) ((void)(mtx))
#define ena_rx_fill(eq) ((void)(eq))
#define ena_com_update_intr_reg(reg, rx, tx, unmask, noupd) ((void)(reg))
#define ena_com_unmask_intr(cq, reg) ((void)(cq))
#define ifq_clr_oactive(ifq) ((void)(ifq))
#define ifq_restart(ifq) ((void)(ifq))
#define getnsecuptime() 0
#define timeout_add_sec(to, secs) ((void)(to))

/* The kernel is built without -Wsign-compare; ena_ioctl() relies on that. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#define printf model_printf
#define fls model_fls
#include "driver.c"
#undef printf
#undef fls
#pragma GCC diagnostic pop

static struct ena_com_dev dev;
static struct ena_softc sc;
static struct ena_com_dev_get_features_ctx feat;
static struct ena_admin_queue_ext_feature_fields *const ext =
    &feat.max_queue_ext.max_queue_ext;
static struct ena_admin_queue_feature_desc *const legacy = &feat.max_queues;
static const char *layout;
static int failed, cases;

/* A device with the same host-memory limits for TX and RX. */
static void
device(bool use_ext, uint32_t num, uint32_t depth)
{
	memset(&dev, 0, sizeof(dev));
	memset(&sc, 0, sizeof(sc));
	memset(&feat, 0, sizeof(feat));
	console[0] = '\0';
	sc.sc_ena_dev = &dev;
	dev.tx_mem_queue_type = ENA_ADMIN_PLACEMENT_POLICY_HOST;
	if (use_ext) {
		layout = "ext";
		dev.supported_features = BIT(ENA_ADMIN_MAX_QUEUES_EXT);
		ext->max_tx_sq_num = ext->max_tx_cq_num = num;
		ext->max_rx_sq_num = ext->max_rx_cq_num = num;
		ext->max_tx_sq_depth = ext->max_tx_cq_depth = depth;
		ext->max_rx_sq_depth = ext->max_rx_cq_depth = depth;
	} else {
		layout = "legacy";
		legacy->max_sq_num = legacy->max_cq_num = num;
		legacy->max_sq_depth = legacy->max_cq_depth = depth;
	}
}

static void
llq(bool in_use, uint32_t num, uint32_t depth)
{
	feat.llq.max_llq_num = num;
	feat.llq.max_llq_depth = depth;
	if (in_use)
		dev.tx_mem_queue_type = ENA_ADMIN_PLACEMENT_POLICY_DEV;
}

static void
verdict(const char *name, int bad)
{
	cases++;
	failed += bad;
	printf("%s, %s: %s", layout, name, bad ? "FAIL" : "PASS");
}

static void
depth_case(const char *name, bool usable, unsigned int tx, unsigned int rx)
{
	int rc = ena_calc_io_queue_size(&sc, &feat);

	if (usable)
		verdict(name, rc != 0 || sc.sc_tx_ring_size != tx ||
		    sc.sc_rx_ring_size != rx);
	else
		verdict(name, rc == 0);
	printf(" rc=%d tx=%u rx=%u expected=", rc, sc.sc_tx_ring_size,
	    sc.sc_rx_ring_size);
	if (usable)
		printf("%u/%u\n", tx, rx);
	else
		printf("refused\n");
}

static void
count_case(const char *name, unsigned int expected)
{
	unsigned int n = ena_calc_max_io_queues(&sc, &feat);

	verdict(name, n != expected);
	printf(" queues=%u expected=%u\n", n, expected);
}

static void
llq_cases(bool use_ext)
{
	device(use_ext, 8, 1024);
	llq(true, 8, 512);
	depth_case("LLQ in use, depth 512 below host 1024", true, 512, 1024);
	device(use_ext, 8, 1024);
	llq(false, 8, 512);
	depth_case("LLQ not in use, depth 512", true, 1024, 1024);
	device(use_ext, 8, 1024);
	llq(true, 8, 600);
	depth_case("LLQ in use, depth 600 rounds down", true, 512, 1024);
	device(use_ext, 8, 1024);
	llq(true, 8, 128);
	depth_case("LLQ in use, depth 128 below the minimum", false, 0, 0);

	/* The legacy layout has one SQ depth for both directions. */
	device(use_ext, 8, 1024);
	llq(true, 8, 1024);
	if (use_ext)
		ext->max_tx_sq_depth = 512;
	else
		legacy->max_sq_depth = 512;
	depth_case("LLQ in use, depth 1024 above host SQ 512", true, 1024,
	    use_ext ? 1024 : 512);
	device(use_ext, 8, 1024);
	llq(true, 8, 1024);
	if (use_ext)
		ext->max_tx_cq_depth = 512;
	else
		legacy->max_cq_depth = 512;
	depth_case("LLQ in use, depth 1024 above TX CQ 512", true, 512,
	    use_ext ? 1024 : 512);

	device(use_ext, 8, 1024);
	llq(true, 4, 1024);
	count_case("LLQ in use, 4 LLQs below 8 host queues", 4);
	device(use_ext, 8, 1024);
	llq(false, 4, 1024);
	count_case("LLQ not in use, 4 LLQs", 8);
	device(use_ext, 8, 1024);
	llq(true, 16, 1024);
	count_case("LLQ in use, 16 LLQs above 8 host queues", 8);
}

/* Each layout has its own field; the other one must not be read. */
static void
bufs_case(bool use_ext, uint16_t descs, unsigned int expected)
{
	char name[64];
	int rc;

	device(use_ext, 8, 1024);
	ext->max_per_packet_tx_descs = use_ext ? descs : 3;
	legacy->max_packet_tx_descs = use_ext ? 3 : descs;
	sc.sc_tx_max_bufs = 0xdead;
	rc = ena_calc_io_queue_size(&sc, &feat);
	snprintf(name, sizeof(name), "%u descriptors per TX packet", descs);
	verdict(name, rc != 0 || sc.sc_tx_max_bufs != expected);
	printf(" rc=%d bufs=%u expected=%u\n", rc, sc.sc_tx_max_bufs,
	    expected);
}

static void
bufs_cases(bool use_ext)
{
	bufs_case(use_ext, 0, ENA_PKT_MAX_BUFS);
	bufs_case(use_ext, 1, 1);
	bufs_case(use_ext, 2, 1);
	bufs_case(use_ext, 8, 7);
	bufs_case(use_ext, ENA_PKT_MAX_BUFS, ENA_PKT_MAX_BUFS - 1);
	bufs_case(use_ext, ENA_PKT_MAX_BUFS + 1, ENA_PKT_MAX_BUFS);
	bufs_case(use_ext, 0xffff, ENA_PKT_MAX_BUFS);
}

/*
 * Sizing runs at every reset, away from the attach line, so it must not
 * print; the ring sizes it leaves are all its caller has to go on.
 */
static void
silent_case(bool use_ext, uint32_t depth, bool usable, unsigned int size)
{
	char name[64];
	const char *p;
	int rc;

	device(use_ext, 8, depth);
	sc.sc_tx_ring_size = sc.sc_rx_ring_size = 0xdead;
	rc = ena_calc_io_queue_size(&sc, &feat);
	snprintf(name, sizeof(name), "depth %u sized quietly", depth);
	verdict(name, console[0] != '\0' || (rc == 0) != usable ||
	    sc.sc_tx_ring_size != size || sc.sc_rx_ring_size != size);
	printf(" rc=%d tx=%u rx=%u console=\"", rc, sc.sc_tx_ring_size,
	    sc.sc_rx_ring_size);
	for (p = console; *p != '\0'; p++) {
		if (*p == '\n')
			printf("\\n");
		else
			putchar(*p);
	}
	printf("\" expected=%s %u/%u \"\"\n", usable ? "accepted" : "refused",
	    size, size);
}

static void
silent_cases(bool use_ext)
{
	silent_case(use_ext, 1024, true, 1024);
	silent_case(use_ext, 512, true, 512);
	silent_case(use_ext, 128, false, 128);
	silent_case(use_ext, 0, false, 0);
}

static struct ena_queue queue;
static struct ifnet *const ifp = &sc.sc_arpcom.ac_if;

/* What ena_attach() leaves behind, for a device with this maximum MTU. */
static void
attach(uint32_t max_mtu)
{
	static uint8_t mac[ETHER_ADDR_LEN] = { 0x02, 0, 0, 0, 0, 0x01 };

	device(true, 1, 1024);
	layout = "mtu";
	memset(&hw, 0, sizeof(hw));
	memset(&queue, 0, sizeof(queue));
	hw.mtu = ETHERMTU;
	sc.sc_queues = &queue;
	sc.sc_nqueues = 1;
	sc.sc_admin_up = 1;
	sc.sc_max_mtu = max_mtu;
	ena_setup_ifp(&sc, mac);
}

static int
up(void)
{
	struct ifreq ifr;

	memset(&ifr, 0, sizeof(ifr));
	SET(ifp->if_flags, IFF_UP);
	return ena_ioctl(ifp, SIOCSIFFLAGS, (caddr_t)&ifr);
}

static int
set_mtu(int mtu)
{
	struct ifreq ifr;

	memset(&ifr, 0, sizeof(ifr));
	ifr.ifr_mtu = mtu;
	return ena_ioctl(ifp, SIOCSIFMTU, (caddr_t)&ifr);
}

static void
attach_case(uint32_t max_mtu, uint32_t mtu, uint32_t hardmtu)
{
	char name[64];

	attach(max_mtu);
	snprintf(name, sizeof(name), "attach to max_mtu %u", max_mtu);
	verdict(name, ifp->if_mtu != mtu || ifp->if_hardmtu != hardmtu);
	printf(" if_mtu=%u if_hardmtu=%u expected=%u,%u\n", ifp->if_mtu,
	    ifp->if_hardmtu, mtu, hardmtu);
}

/*
 * SIOCSIFMTU on an interface that is up or down, against a device that
 * answers the MTU command with the given status.  The queues must never
 * be torn down or created for it.
 */
static void
mtu_case(const char *name, bool running, int answer, int mtu, int rc,
    uint32_t if_mtu, uint32_t dev_mtu, unsigned int cmds)
{
	unsigned int creates, stops;
	int error, bad;

	attach(9001);
	bad = running && up() != 0;
	creates = hw.creates;
	stops = hw.stops;
	hw.mtu_cmds = 0;
	hw.mtu_answer = answer;
	error = set_mtu(mtu);
	creates = hw.creates - creates;
	stops = hw.stops - stops;
	if (error != rc || ifp->if_mtu != if_mtu || hw.mtu != dev_mtu ||
	    hw.mtu_cmds != cmds || creates != 0 || stops != 0 ||
	    !ISSET(ifp->if_flags, IFF_RUNNING) != !running)
		bad = 1;
	verdict(name, bad);
	printf(" rc=%d if_mtu=%u dev_mtu=%u cmds=%u creates=%u stops=%u "
	    "expected=%d,%u,%u,%u,0,0\n", error, ifp->if_mtu, hw.mtu,
	    hw.mtu_cmds, creates, stops, rc, if_mtu, dev_mtu, cmds);
}

/* An MTU set while down reaches the device with the next bring-up. */
static void
bringup_case(void)
{
	int error, bad;

	attach(9001);
	bad = set_mtu(9001) != 0 || hw.mtu_cmds != 0;
	error = up();
	if (error != 0 || ifp->if_mtu != 9001 || hw.mtu != 9001 ||
	    hw.creates != 1 || !ISSET(ifp->if_flags, IFF_RUNNING))
		bad = 1;
	verdict("MTU set while down, then up", bad);
	printf(" rc=%d if_mtu=%u dev_mtu=%u creates=%u expected=0,9001,"
	    "9001,1\n", error, ifp->if_mtu, hw.mtu, hw.creates);
}

/* Received TCP segments are coalesced unless the operator turns it off. */
static void
lro_case(void)
{
	attach(9001);
	layout = "lro";
	verdict("offered and on at attach",
	    !ISSET(ifp->if_capabilities, IFCAP_LRO) ||
	    !ISSET(ifp->if_xflags, IFXF_LRO));
	printf(" capabilities=0x%x xflags=0x%x\n", ifp->if_capabilities,
	    ifp->if_xflags);
}

static void
mtu_cases(void)
{
	attach_case(1300, 1300, 1300);
	attach_case(1500, 1500, 1500);
	attach_case(9001, 1500, 9001);

	mtu_case("running, device refuses", true, EINVAL, 9001, EINVAL,
	    1500, 1500, 1);
	mtu_case("running, device busy", true, ENA_COM_TRY_AGAIN, 9001,
	    EBUSY, 1500, 1500, 1);
	mtu_case("running, device accepts", true, 0, 9001, 0, 9001, 9001, 1);
	mtu_case("running, MTU unchanged", true, 0, 1500, 0, 1500, 1500, 0);
	mtu_case("running, below the minimum", true, 0, ENA_MIN_MTU - 1,
	    EINVAL, 1500, 1500, 0);
	mtu_case("running, above the device maximum", true, 0, 9002, EINVAL,
	    1500, 1500, 0);
	mtu_case("running, negative", true, 0, -1, EINVAL, 1500, 1500, 0);
	mtu_case("down, device would refuse", false, EINVAL, 9001, 0, 9001,
	    1500, 0);
	bringup_case();
}

int
main(void)
{
	llq_cases(true);
	llq_cases(false);
	bufs_cases(true);
	bufs_cases(false);
	silent_cases(true);
	silent_cases(false);
	mtu_cases();
	lro_case();
	printf("failed=%d cases=%d\n", failed, cases);
	return failed != 0;
}
