/* Interrupt regression: the queues left when vectors run out. */
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IPL_NET 0
#define IPL_MPSAFE 0
#define INTRMAP_POWEROF2 1
#define M_DEVBUF 0
#define M_WAITOK 0
#define M_ZERO 0
#define ENA_DEVNAME(sc) "ena-test"
#define MAXVEC 256

typedef int pci_chipset_tag_t;
typedef int pci_intr_handle_t;
struct pci_attach_args {
	int unused;
};
struct device {
	int dv_unit;
};
struct cpu_info;
struct mutex {
	int unused;
};
struct mbuf_list {
	int unused;
};
struct timeout {
	int pending;
};
struct intrmap {
	unsigned int count;
};
struct ena_com_dev {
	bool polling;
};
struct ena_softc;
struct ena_queue {
	struct ena_softc *eq_sc;
	unsigned int eq_idx, eq_intr;
	void *eq_ih;
	char eq_intrname[16];
	unsigned int eq_tx_ring_size, eq_rx_ring_size;
	struct timeout eq_rx_refill;
	struct mutex eq_tx_mtx, eq_rx_mtx;
	struct mbuf_list eq_rx_held;
};
struct ena_softc {
	struct device sc_dev;
	struct ena_com_dev *sc_ena_dev;
	pci_chipset_tag_t sc_pc;
	void *sc_admin_ih;
	struct intrmap *sc_intrmap;
	unsigned int sc_nqueues, sc_max_io_queues;
	unsigned int sc_tx_ring_size, sc_rx_ring_size;
	struct ena_queue *sc_queues;
};

/*
 * The platform: the device's MSI-X table, the CPUs, and how many vectors
 * the interrupt controller has for one device and whether it takes them
 * back.
 */
static struct {
	int msix, ncpus, vectors;
	bool keeps;
	int live, used, bad, maps;
	size_t alloc;
	char handle[MAXVEC];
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
pci_intr_msix_count(struct pci_attach_args *pa)
{
	(void)pa;
	return hw.msix;
}

static int
pci_intr_map_msix(struct pci_attach_args *pa, int vec, pci_intr_handle_t *ih)
{
	(void)pa;
	if (vec < 0 || vec >= hw.msix || vec >= MAXVEC)
		return 1;
	*ih = vec;
	return 0;
}

static const char *
pci_intr_string(pci_chipset_tag_t pc, pci_intr_handle_t ih)
{
	(void)pc; (void)ih;
	return "msix";
}

static void *
pci_intr_establish_cpu(pci_chipset_tag_t pc, pci_intr_handle_t ih, int level,
    struct cpu_info *ci, int (*func)(void *), void *arg, const char *name)
{
	(void)pc; (void)level; (void)ci; (void)func; (void)arg; (void)name;
	if (hw.handle[ih] != 0) {
		hw.bad++;
		return NULL;
	}
	if (hw.used >= hw.vectors)
		return NULL;
	hw.used++;
	hw.live++;
	hw.handle[ih] = 1;
	return &hw.handle[ih];
}

static void *
pci_intr_establish(pci_chipset_tag_t pc, pci_intr_handle_t ih, int level,
    int (*func)(void *), void *arg, const char *name)
{
	return pci_intr_establish_cpu(pc, ih, level, NULL, func, arg, name);
}

static void
pci_intr_disestablish(pci_chipset_tag_t pc, void *cookie)
{
	char *h = cookie;

	(void)pc;
	if (h < hw.handle || h >= hw.handle + MAXVEC || *h != 1) {
		hw.bad++;
		return;
	}
	*h = 0;
	hw.live--;
	if (!hw.keeps)
		hw.used--;
}

static struct intrmap *
intrmap_create(const struct device *dv, unsigned int nintrs,
    unsigned int maxintrs, unsigned int flags)
{
	struct intrmap *im = malloc(sizeof(*im));

	(void)dv;
	if (im == NULL)
		abort();
	if (maxintrs != 0 && nintrs > maxintrs)
		nintrs = maxintrs;
	if (nintrs > (unsigned int)hw.ncpus)
		nintrs = hw.ncpus;
	if (flags & INTRMAP_POWEROF2) {
		while (nintrs & (nintrs - 1))
			nintrs &= nintrs - 1;
	}
	im->count = nintrs;
	hw.maps++;
	return im;
}

static unsigned int
intrmap_count(const struct intrmap *im)
{
	return im->count;
}

static struct cpu_info *
intrmap_cpu(const struct intrmap *im, unsigned int i)
{
	if (i >= im->count)
		hw.bad++;
	return NULL;
}

static void
intrmap_destroy(struct intrmap *im)
{
	hw.maps--;
	free(im);
}

static void *
model_mallocarray(size_t n, size_t size)
{
	void *p = calloc(n, size);

	if (p == NULL)
		abort();
	if (hw.alloc != 0)
		hw.bad++;
	hw.alloc = n * size;
	return p;
}

static void
model_free(void *p, size_t size)
{
	if (p == NULL || size != hw.alloc)
		hw.bad++;
	hw.alloc = 0;
	free(p);
}

static void
timeout_set(struct timeout *to, void (*fn)(void *), void *arg)
{
	(void)fn; (void)arg;
	to->pending = 0;
}

static void
timeout_del(struct timeout *to)
{
	to->pending = 0;
}

static void
ena_com_set_admin_polling_mode(struct ena_com_dev *dev, bool polling)
{
	dev->polling = polling;
}

static int
ena_intr_admin(void *arg)
{
	(void)arg;
	return 0;
}

static int
ena_intr_queue(void *arg)
{
	(void)arg;
	return 0;
}

static void
ena_rx_refill(void *arg)
{
	(void)arg;
}

#define printf model_printf
#define mallocarray(n, size, type, flags) model_mallocarray(n, size)
#define free(p, type, size) model_free(p, size)
#define mtx_init(m, ipl) ((void)(m))
#define ml_init(ml) ((void)(ml))
int ena_setup_interrupts(struct ena_softc *, struct pci_attach_args *);
void ena_free_queues(struct ena_softc *, int);
#include "driver.c"
#undef printf
#undef mallocarray
#undef free

static int failed, cases;

/*
 * Attach to a device with maxq queues and an MSI-X table of msix entries on
 * a machine with ncpus CPUs whose interrupt controller has vectors for one
 * device.  queues is how many the driver must come up with, 0 for a failed
 * attach.
 */
static void
intr_case(const char *name, int msix, int ncpus, unsigned int maxq,
    int vectors, bool keeps, unsigned int queues)
{
	struct ena_com_dev dev = { .polling = true };
	struct pci_attach_args pa = { 0 };
	struct ena_softc sc;
	unsigned int i;
	int rc, bad;

	memset(&hw, 0, sizeof(hw));
	memset(&sc, 0, sizeof(sc));
	console[0] = '\0';
	hw.msix = msix;
	hw.ncpus = ncpus;
	hw.vectors = vectors;
	hw.keeps = keeps;
	sc.sc_ena_dev = &dev;
	sc.sc_max_io_queues = maxq;
	sc.sc_tx_ring_size = sc.sc_rx_ring_size = 1024;

	rc = ena_setup_interrupts(&sc, &pa);

	bad = hw.bad != 0;
	if (queues != 0) {
		if (rc != 0 || sc.sc_nqueues != queues ||
		    hw.live != (int)queues + 1 || hw.maps != 1 ||
		    sc.sc_admin_ih == NULL || sc.sc_queues == NULL ||
		    hw.alloc != queues * sizeof(*sc.sc_queues) ||
		    dev.polling || strcmp(console, ": msix") != 0)
			bad = 1;
		for (i = 0; !bad && i < queues; i++) {
			if (sc.sc_queues[i].eq_ih != &hw.handle[i + 1] ||
			    sc.sc_queues[i].eq_idx != i ||
			    sc.sc_queues[i].eq_intr != i + 1 ||
			    sc.sc_queues[i].eq_sc != &sc)
				bad = 1;
		}
	} else if (rc == 0 || sc.sc_nqueues != 0 || hw.live != 0 ||
	    hw.maps != 0 || hw.alloc != 0 || sc.sc_admin_ih != NULL ||
	    sc.sc_queues != NULL || sc.sc_intrmap != NULL || !dev.polling ||
	    console[0] == '\0')
		bad = 1;

	cases++;
	if (bad)
		failed++;
	printf("%s %s: rc=%d queues=%u interrupts=%d maps=%d misuse=%d "
	    "expected queues=%u\n", bad ? "FAIL" : "ok", name, rc,
	    sc.sc_nqueues, hw.live, hw.maps, hw.bad, queues);

	if (rc == 0) {
		for (i = 0; i < sc.sc_nqueues; i++)
			pci_intr_disestablish(0, sc.sc_queues[i].eq_ih);
		pci_intr_disestablish(0, sc.sc_admin_ih);
		intrmap_destroy(sc.sc_intrmap);
		free(sc.sc_queues);
	}
}

int
main(void)
{
	intr_case("8 queues, 16 CPUs, vectors for all", 12, 16, 8, 32, false,
	    8);
	intr_case("32 queues, 64 CPUs, vectors for all", 36, 64, 32, 64,
	    false, 32);
	intr_case("32 queues, 48 CPUs, vectors for all", 36, 48, 32, 64,
	    false, 32);
	intr_case("32 queues, 32 CPUs, 32 vectors", 36, 32, 32, 32, false,
	    16);
	intr_case("32 queues, 32 CPUs, 9 vectors", 36, 32, 32, 9, false, 8);
	intr_case("32 queues, 32 CPUs, 8 vectors", 36, 32, 32, 8, false, 4);
	intr_case("8 queues, 2 vectors", 12, 16, 8, 2, false, 1);
	intr_case("8 queues, 1 vector", 12, 16, 8, 1, false, 0);
	intr_case("8 queues, no vector", 12, 16, 8, 0, false, 0);
	intr_case("32 queues, 32 vectors that are not given back", 36, 32,
	    32, 32, true, 0);
	intr_case("an MSI-X table of 1", 1, 16, 8, 32, false, 0);
	intr_case("an MSI-X table of 5, 16 CPUs", 5, 16, 8, 32, false, 4);
	printf("failed=%d cases=%d\n", failed, cases);
	return failed != 0;
}
