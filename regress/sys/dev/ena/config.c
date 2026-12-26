/* Config regression: what the driver makes of the device's limits. */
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

struct ena_com_dev {
	uint32_t supported_features;
	enum ena_admin_placement_policy_type tx_mem_queue_type;
};
struct ena_softc {
	struct ena_com_dev *sc_ena_dev;
	unsigned int sc_tx_ring_size, sc_rx_ring_size, sc_tx_max_bufs;
};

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

#define printf model_printf
#define fls model_fls
#include "driver.c"
#undef printf
#undef fls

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

int
main(void)
{
	llq_cases(true);
	llq_cases(false);
	bufs_cases(true);
	bufs_cases(false);
	silent_cases(true);
	silent_cases(false);
	printf("failed=%d cases=%d\n", failed, cases);
	return failed != 0;
}
