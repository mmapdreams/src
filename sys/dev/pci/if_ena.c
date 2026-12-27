/*	$OpenBSD$	*/

/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2015-2024 Amazon.com, Inc. or its affiliates.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * Copyright (c) 2024 mmap <mmapdreams@users.noreply.github.com>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * Driver for the Amazon Elastic Network Adapter (ENA), the paravirtual NIC
 * found on AWS EC2 "Nitro" instances.  The device-independent ena-com HAL
 * (sys/dev/pci/ena-com/) is Amazon's, with one local change: the teardown of
 * an IO queue reports whether the device acknowledged it and keeps the
 * queue's rings when it did not.  This file is the OpenBSD-native glue
 * (autoconf, PCI/MSI-X, bus_dma, ifnet datapath) over it.
 *
 * One TX and one RX queue per CPU, as far as the device and its MSI-X
 * vectors allow, with RSS spreading RX across them.  TX descriptors go
 * through the Low Latency Queue in device memory where the device offers
 * one, otherwise through host memory.  RX checksum results from the device
 * are honoured, TX IPv4/TCP/UDP checksum offload is advertised when the
 * device reports the capability, and RX TCP segments are coalesced in
 * software (LRO) unless that is turned off.  There is no TSO.
 */

#include "bpfilter.h"
#include "kstat.h"

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sockio.h>
#include <sys/mbuf.h>
#include <sys/malloc.h>
#include <sys/device.h>
#include <sys/socket.h>
#include <sys/timeout.h>
#include <sys/task.h>
#include <sys/atomic.h>
#include <sys/intrmap.h>
#include <sys/kstat.h>

#include <net/if.h>
#include <net/if_media.h>
#include <net/route.h>
#include <net/toeplitz.h>

#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <netinet/tcp_timer.h>
#include <netinet/tcp_var.h>
#include <netinet/udp.h>
#include <netinet/if_ether.h>

#if NBPFILTER > 0
#include <net/bpf.h>
#endif

#include <machine/bus.h>
#include <machine/intr.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>
#include <dev/pci/pcidevs.h>

#include <dev/pci/if_enavar.h>

/*
 * ena-com expects the OS log level as a global; ENA_ERR (0) keeps the device
 * quiet except for real errors.
 */
int ena_log_level = ENA_ERR;

const char *
ena_dev_name(void *arg)
{
	struct ena_softc *sc = arg;

	return (ENA_DEVNAME(sc));
}

/*
 * ENA_MSLEEP()/ENA_USLEEP(): yield between polls of the device.  The admin
 * command, device reset and abort polls run in process context -- attach,
 * ioctl under the net lock, and the reset task -- where a busy delay() would
 * hold the CPU, and from the reset taskq the kernel lock, for up to the
 * device's command timeout (3s by default) per poll.  tsleep_nsec() returns
 * at once during autoconfiguration and after a panic, which would turn those
 * timeouts into tight spins, so delay() stays for them.  Sub-millisecond
 * waits stay busy too: the backoff starts at 100us to catch a prompt
 * completion, and a tick is far coarser than that.
 *
 * The system clock stands still during autoconfiguration and after a panic,
 * so the time spent in delay() there is counted here: ena_poll_nsec() is the
 * clock the HAL's poll deadlines run on, and without this they never expire.
 *
 * Otherwise that clock is the timecounter, not the time hardclock last made
 * of it.  That time is behind by as long as hardclock has been held off and
 * makes it all up at once: a deadline set meanwhile would have passed at
 * that moment, seconds early.  The timecounter cannot run ahead.
 */
uint64_t ena_delayed_nsec;

void
ena_sleep_us(unsigned int us)
{
	if (cold || panicstr) {
		delay(us);
		ena_delayed_nsec += USEC_TO_NSEC(us);
	} else if (us < 1000)
		delay(us);
	else
		tsleep_nsec(&nowake, PWAIT, "enaslp", USEC_TO_NSEC(us));
}

uint64_t
ena_poll_nsec(void)
{
	if (cold || panicstr)
		return (getnsecuptime() + ena_delayed_nsec);

	return (nsecuptime() + ena_delayed_nsec);
}

/*
 * ENA_WAIT_EVENT_WAIT(): sleep until an admin command's completion is
 * signalled, for as long as the command may take.  The timeout of a sleep
 * counts ticks, and the ticks hardclock was kept from all come at once, so
 * that a sleep begun meanwhile ends when they do, however long it was to
 * last.  The time is therefore taken from the timecounter and the sleep is
 * gone back to until it is up.  During autoconfiguration and after a panic
 * nothing sleeps, and one attempt is all there is.
 */
void
ena_wait_event(const volatile void *ident, struct mutex *mtx,
    unsigned int *done, unsigned int us)
{
	uint64_t now = nsecuptime(), end = now + USEC_TO_NSEC(us);

	while (!*done && now < end) {
		msleep_nsec(ident, mtx, PZERO, "enaadm", end - now);
		if (cold || panicstr)
			break;
		now = nsecuptime();
	}
}

/* autoconf */
int	ena_match(struct device *, void *, void *);
void	ena_attach(struct device *, struct device *, void *);
int	ena_detach(struct device *, int);

/* setup */
int	ena_map_pci(struct ena_softc *, struct pci_attach_args *);
void	ena_config_host_info(struct ena_softc *);
void	ena_config_llq(struct ena_softc *,
	    struct ena_com_dev_get_features_ctx *);
unsigned int ena_tx_push_len(struct ena_queue *, struct mbuf *);
int	ena_device_init(struct ena_softc *,
	    struct ena_com_dev_get_features_ctx *);
int	ena_admin_init(struct ena_softc *,
	    struct ena_com_dev_get_features_ctx *);
int	ena_reset_device(struct ena_softc *);
int	ena_hw_reset(struct ena_softc *, enum ena_regs_reset_reason_types);
int	ena_dev_present(struct ena_softc *);
int	ena_setup_interrupts(struct ena_softc *, struct pci_attach_args *);
void	ena_free_queues(struct ena_softc *, int);
void	ena_setup_ifp(struct ena_softc *, uint8_t *);
unsigned int ena_calc_max_io_queues(struct ena_softc *,
	    struct ena_com_dev_get_features_ctx *);
int	ena_calc_io_queue_size(struct ena_softc *,
	    struct ena_com_dev_get_features_ctx *);
int	ena_rss_init(struct ena_softc *);
void	ena_rss_configure(struct ena_softc *);

/* ena-com platform callbacks (referenced from ena_plat.h). */
/* ena_dma_alloc / ena_dma_free / ena_rss_key_fill are below. */

/* ifnet */
int	ena_ioctl(struct ifnet *, u_long, caddr_t);
int	ena_init(struct ena_softc *);
void	ena_stop(struct ena_softc *);
void	ena_quiesce(struct ena_softc *);
void	ena_start(struct ifqueue *);
int	ena_media_change(struct ifnet *);
void	ena_media_status(struct ifnet *, struct ifmediareq *);
int	ena_rxrinfo(struct ena_softc *, struct if_rxrinfo *);

/* IO queues */
int	ena_create_io_queues(struct ena_softc *);
void	ena_destroy_io_queues(struct ena_softc *);
int	ena_queue_alloc(struct ena_softc *, struct ena_queue *);
void	ena_queue_free(struct ena_softc *, struct ena_queue *, int);

/* datapath */
void	ena_rx_fill(struct ena_queue *);
void	ena_rx_refill(void *);
int	ena_rxeof(struct ena_queue *);
int	ena_txeof(struct ena_queue *);
int	ena_encap(struct ena_queue *, struct mbuf *);
void	ena_tx_csum(struct ena_com_tx_ctx *, struct mbuf *);
int	ena_intr_queue(void *);
int	ena_intr_admin(void *);

/* control */
void	ena_aenq_link_change(void *, struct ena_admin_aenq_entry *);
void	ena_aenq_keep_alive(void *, struct ena_admin_aenq_entry *);
void	ena_aenq_default(void *, struct ena_admin_aenq_entry *);
void	ena_aenq_poll(struct ena_softc *);
void	ena_tick(void *);
void	ena_reset_task(void *);
void	ena_link_task(void *);
void	ena_link_update(struct ena_softc *);
void	ena_recover_later(struct ena_softc *, int);

#if NKSTAT > 0
/* per-queue statistics (kstat) */
void	ena_kstat_attach(struct ena_softc *, struct ena_queue *);
void	ena_kstat_detach(struct ena_queue *);
int	ena_kstat_tx_read(struct kstat *);
int	ena_kstat_rx_read(struct kstat *);
#endif /* NKSTAT > 0 */

const struct pci_matchid ena_devices[] = {
	{ PCI_VENDOR_AMAZON, PCI_PRODUCT_AMAZON_ENA_PF },
	{ PCI_VENDOR_AMAZON, PCI_PRODUCT_AMAZON_ENA_PF_RSERV0 },
	{ PCI_VENDOR_AMAZON, PCI_PRODUCT_AMAZON_ENA_VF },
	{ PCI_VENDOR_AMAZON, PCI_PRODUCT_AMAZON_ENA_VF_RSERV0 },
};

const struct cfattach ena_ca = {
	sizeof(struct ena_softc), ena_match, ena_attach, ena_detach
};

struct cfdriver ena_cd = {
	NULL, "ena", DV_IFNET
};

/* ------------------------------------------------------------------------ *
 * ena-com platform callbacks
 * ------------------------------------------------------------------------ */

/*
 * Allocate coherent DMA memory for an ena-com object and fill its mem handle.
 * OpenBSD has no per-allocation bus_dma_tag_create; the parent tag is used and
 * the constraints are passed to bus_dmamap_create.
 */
int
ena_dma_alloc(void *dmadev, bus_size_t size, ena_mem_handle_t *dma,
    int mapflags, bus_size_t alignment, int domain)
{
	struct ena_softc *sc = dmadev;
	int nseg;

	dma->tag = sc->sc_dmat;

	if (bus_dmamap_create(dma->tag, size, 1, size, 0,
	    BUS_DMA_WAITOK | BUS_DMA_ALLOCNOW | BUS_DMA_64BIT, &dma->map) != 0)
		return (ENOMEM);
	if (bus_dmamem_alloc(dma->tag, size, alignment, 0, &dma->seg, 1,
	    &nseg, BUS_DMA_WAITOK | BUS_DMA_ZERO | BUS_DMA_64BIT) != 0)
		goto destroy;
	dma->nseg = nseg;
	if (bus_dmamem_map(dma->tag, &dma->seg, nseg, size,
	    &dma->vaddr, BUS_DMA_WAITOK | BUS_DMA_COHERENT) != 0)
		goto free;
	if (bus_dmamap_load(dma->tag, dma->map, dma->vaddr, size, NULL,
	    BUS_DMA_WAITOK) != 0)
		goto unmap;

	dma->paddr = dma->map->dm_segs[0].ds_addr;
	return (0);

unmap:
	bus_dmamem_unmap(dma->tag, dma->vaddr, size);
free:
	bus_dmamem_free(dma->tag, &dma->seg, 1);
destroy:
	bus_dmamap_destroy(dma->tag, dma->map);
	dma->tag = NULL;
	dma->vaddr = NULL;
	return (ENOMEM);
}

void
ena_dma_free(void *dmadev, bus_size_t size, ena_mem_handle_t *dma)
{
	if (dma->tag == NULL)
		return;
	bus_dmamap_unload(dma->tag, dma->map);
	bus_dmamem_unmap(dma->tag, dma->vaddr, size);
	bus_dmamem_free(dma->tag, &dma->seg, 1);
	bus_dmamap_destroy(dma->tag, dma->map);
	dma->tag = NULL;
	dma->vaddr = NULL;
}

void
ena_rss_key_fill(void *key, size_t size)
{
	stoeplitz_to_key(key, size);
}

/* ------------------------------------------------------------------------ *
 * AENQ (async event) handlers
 * ------------------------------------------------------------------------ */

void
ena_aenq_link_change(void *data, struct ena_admin_aenq_entry *aenq_e)
{
	struct ena_softc *sc = data;
	struct ena_admin_aenq_link_change_desc *desc;

	desc = (struct ena_admin_aenq_link_change_desc *)aenq_e;
	sc->sc_link_pending =
	    (desc->flags & ENA_ADMIN_AENQ_LINK_CHANGE_DESC_LINK_STATUS_MASK) ?
	    LINK_STATE_FULL_DUPLEX : LINK_STATE_DOWN;

	/*
	 * AENQ callbacks run in the admin interrupt at IPL_NET without the
	 * KERNEL_LOCK; if_link_state_change() must run from a task instead.
	 */
	task_add(systq, &sc->sc_link_task);
}

void
ena_aenq_keep_alive(void *data, struct ena_admin_aenq_entry *aenq_e)
{
	struct ena_softc *sc = data;

	sc->sc_keep_alive_ts = getnsecuptime();
}

void
ena_aenq_default(void *data, struct ena_admin_aenq_entry *aenq_e)
{
	/* Notifications and warnings: nothing to act on. */
}

static struct ena_aenq_handlers ena_aenq_handlers = {
	.handlers = {
		[ENA_ADMIN_LINK_CHANGE] = ena_aenq_link_change,
		[ENA_ADMIN_KEEP_ALIVE] = ena_aenq_keep_alive,
	},
	.unimplemented_handler = ena_aenq_default,
};

/*
 * Take the events the device has queued.  The admin interrupt does, and
 * so does ena_tick() before it decides that the device has gone silent.
 */
void
ena_aenq_poll(struct ena_softc *sc)
{
	mtx_enter(&sc->sc_aenq_mtx);
	ena_com_aenq_intr_handler(sc->sc_ena_dev, sc);
	mtx_leave(&sc->sc_aenq_mtx);
}

/* ------------------------------------------------------------------------ *
 * autoconf
 * ------------------------------------------------------------------------ */

int
ena_match(struct device *parent, void *match, void *aux)
{
	return (pci_matchbyid(aux, ena_devices, nitems(ena_devices)));
}

void
ena_attach(struct device *parent, struct device *self, void *aux)
{
	struct ena_softc *sc = (struct ena_softc *)self;
	struct pci_attach_args *pa = aux;
	struct ena_com_dev_get_features_ctx feat;
	struct ena_com_dev *ena_dev;

	sc->sc_pc = pa->pa_pc;
	sc->sc_tag = pa->pa_tag;
	sc->sc_pci_id = pa->pa_id;
	sc->sc_dmat = pa->pa_dmat;
	sc->sc_link_state = LINK_STATE_UNKNOWN;

	if (ena_map_pci(sc, pa) != 0)
		return;

	ena_dev = malloc(sizeof(*ena_dev), M_DEVBUF, M_WAITOK | M_ZERO);
	sc->sc_ena_dev = ena_dev;
	ena_dev->dmadev = sc;
	ena_dev->bus = &sc->sc_bus;

	if (ena_device_init(sc, &feat) != 0) {
		printf(": device init failed\n");
		goto free_dev;
	}

	/*
	 * Queue sizing.  The number of IO queues is bounded by the device's
	 * advertised maximum, the available MSI-X vectors and the CPU count
	 * (see ena_setup_interrupts); ring depth by what the device accepts.
	 */
	sc->sc_max_mtu = feat.dev_attr.max_mtu;
	sc->sc_tx_offload_cap = feat.offload.tx;
	memcpy(sc->sc_dev_enaddr, feat.dev_attr.mac_addr, ETHER_ADDR_LEN);
	sc->sc_max_io_queues = ena_calc_max_io_queues(sc, &feat);

	if (ena_calc_io_queue_size(sc, &feat) != 0) {
		if (sc->sc_tx_ring_size == 0)
			printf(": device advertises no ring depth\n");
		else
			printf(": ring depth %u tx / %u rx below the minimum "
			    "%u\n", sc->sc_tx_ring_size, sc->sc_rx_ring_size,
			    ENA_MIN_RING_SIZE);
		goto destroy_dev;
	}
	if (sc->sc_tx_ring_size != ENA_DEFAULT_TX_DESC ||
	    sc->sc_rx_ring_size != ENA_DEFAULT_RX_DESC)
		printf(": %u tx / %u rx descriptors", sc->sc_tx_ring_size,
		    sc->sc_rx_ring_size);

	/*
	 * The admin interrupt queues the link task as soon as it is enabled,
	 * so everything it can reach is set up first.
	 *
	 * Recovery takes the net lock itself and touches nothing that needs
	 * the kernel lock.  Holding it across a recovery that sleeps on the
	 * device would stall every kernel-locked thread for the duration.
	 */
	mtx_init(&sc->sc_aenq_mtx, IPL_NET);
	timeout_set(&sc->sc_tick, ena_tick, sc);
	task_set(&sc->sc_link_task, ena_link_task, sc);
	sc->sc_reset_tq = taskq_create(ENA_DEVNAME(sc), 1, IPL_NET,
	    TASKQ_MPSAFE);
	if (sc->sc_reset_tq != NULL)
		task_set(&sc->sc_reset_task, ena_reset_task, sc);

	membar_producer();
	atomic_store_int(&sc->sc_admin_up, 1);
	if (ena_setup_interrupts(sc, pa) != 0) {
		printf(": interrupt setup failed\n");
		goto destroy_tq;
	}

	ena_com_admin_aenq_enable(ena_dev);

	ena_setup_ifp(sc, feat.dev_attr.mac_addr);

#if NKSTAT > 0
	{
		/*
		 * Per-queue statistics.  sc_queues is stable for the life of
		 * the device (allocated in ena_setup_interrupts, freed in
		 * ena_detach), so the kstats live from here until ena_detach
		 * tears them down.
		 */
		unsigned int i;

		mtx_init(&sc->sc_kstat_mtx, IPL_SOFTCLOCK);
		for (i = 0; i < sc->sc_nqueues; i++)
			ena_kstat_attach(sc, &sc->sc_queues[i]);
	}
#endif

	printf(", address %s\n",
	    ether_sprintf(sc->sc_arpcom.ac_enaddr));
	return;

destroy_tq:
	atomic_store_int(&sc->sc_admin_up, 0);
	if (sc->sc_reset_tq != NULL) {
		taskq_destroy(sc->sc_reset_tq);
		sc->sc_reset_tq = NULL;
	}
destroy_dev:
	ena_com_delete_host_info(ena_dev);
	ena_com_admin_destroy(ena_dev);
	ena_com_mmio_reg_read_request_destroy(ena_dev);
free_dev:
	free(ena_dev, M_DEVBUF, sizeof(*ena_dev));
	sc->sc_ena_dev = NULL;
	bus_space_unmap(sc->sc_bus.reg_bar_t, sc->sc_bus.reg_bar_h,
	    sc->sc_reg_ios);
	if (sc->sc_mem_ios != 0) {
		bus_space_unmap(sc->sc_bus.mem_bar_t, sc->sc_bus.mem_bar_h,
		    sc->sc_mem_ios);
		sc->sc_mem_ios = 0;
	}
}

int
ena_detach(struct device *self, int flags)
{
	struct ena_softc *sc = (struct ena_softc *)self;
	struct ena_com_dev *ena_dev = sc->sc_ena_dev;
	struct ifnet *ifp = &sc->sc_arpcom.ac_if;
	unsigned int i;
	int leak = 0;

	/*
	 * An attach that failed before ena_setup_interrupts left sc_ena_dev
	 * NULL and fully unwound everything it had allocated (see the
	 * destroy_dev/free_dev and ena_setup_interrupts fail paths), so there
	 * is nothing to undo.  Past that point attach is infallible, hence a
	 * non-NULL sc_ena_dev means the device is fully attached.
	 */
	if (ena_dev == NULL)
		return (0);

	/*
	 * No recovery or bring-up may start from here on, and a recovery
	 * already running has to finish first: it would bring the interface
	 * back up underneath the teardown.
	 */
	sc->sc_detaching = 1;
	if (sc->sc_reset_tq != NULL)
		taskq_del_barrier(sc->sc_reset_tq, &sc->sc_reset_task);

	/*
	 * Quiesce software users, retaining DMA memory until the device has
	 * stopped.  A previous recovery may have failed to reset the device.
	 */
	ena_quiesce(sc);

	/*
	 * The device keeps posting keep-alive AENQs ~1/s regardless of
	 * IFF_RUNNING, and the admin interrupt handler task_add()s the link
	 * task.  Stop new admin completions and reset the device (pure MMIO, no
	 * admin/AENQ dependency) before tearing the admin path down.
	 */
	if (ena_hw_reset(sc, ENA_REGS_RESET_NORMAL) != 0) {
		/*
		 * No acknowledgement.  A device that is off the bus can write
		 * to nothing.  One that is still there might, so a detach that
		 * may fail does, and one that may not gives up the memory the
		 * device can reach rather than free it.
		 */
		if (!ena_dev_present(sc))
			sc->sc_dev_quiesced = 1;
		else if (!ISSET(flags, DETACH_FORCE)) {
			sc->sc_detaching = 0;
			return (EBUSY);
		} else
			leak = 1;
	}
	if (leak) {
		for (i = 0; i < sc->sc_nqueues; i++)
			ena_queue_free(sc, &sc->sc_queues[i], 0);
	} else
		ena_destroy_io_queues(sc);

	/*
	 * The admin handler can no longer touch its rings or queue link tasks.
	 */
	intr_barrier(sc->sc_admin_ih);
	pci_intr_disestablish(sc->sc_pc, sc->sc_admin_ih);
	sc->sc_admin_ih = NULL;

	/* The admin handler is dead; drain a possibly-queued link task. */
	taskq_del_barrier(systq, &sc->sc_link_task);
	if (sc->sc_reset_tq != NULL) {
		taskq_destroy(sc->sc_reset_tq);
		sc->sc_reset_tq = NULL;
	}

	/* Detach the interface before freeing the resources it can reach. */
	ifmedia_delete_instance(&sc->sc_media, IFM_INST_ANY);
	ether_ifdetach(ifp);
	if_detach(ifp);

	if (!leak) {
		/*
		 * RSS host state is allocated lazily on the first up; free it
		 * (DMA memory only, issues no admin commands).
		 */
		if (sc->sc_rss_ready) {
			ena_com_rss_destroy(ena_dev);
			sc->sc_rss_ready = 0;
		}

		/* The admin queues and the mmio readless mechanism. */
		ena_com_delete_host_info(ena_dev);
		if (sc->sc_admin_initialized)
			ena_com_admin_destroy(ena_dev);
		ena_com_mmio_reg_read_request_destroy(ena_dev);
	}

	/* Release the per-queue interrupts, the queue array and the map. */
	for (i = 0; i < sc->sc_nqueues; i++) {
		pci_intr_disestablish(sc->sc_pc, sc->sc_queues[i].eq_ih);
#if NKSTAT > 0
		ena_kstat_detach(&sc->sc_queues[i]);
#endif
	}
	free(sc->sc_queues, M_DEVBUF,
	    sc->sc_nqueues * sizeof(*sc->sc_queues));
	sc->sc_queues = NULL;
	intrmap_destroy(sc->sc_intrmap);
	sc->sc_intrmap = NULL;
	sc->sc_nqueues = 0;

	free(ena_dev, M_DEVBUF, sizeof(*ena_dev));
	sc->sc_ena_dev = NULL;
	bus_space_unmap(sc->sc_bus.reg_bar_t, sc->sc_bus.reg_bar_h,
	    sc->sc_reg_ios);
	if (sc->sc_mem_ios != 0) {
		bus_space_unmap(sc->sc_bus.mem_bar_t, sc->sc_bus.mem_bar_h,
		    sc->sc_mem_ios);
		sc->sc_mem_ios = 0;
	}

	return (0);
}

int
ena_map_pci(struct ena_softc *sc, struct pci_attach_args *pa)
{
	pcireg_t memtype;

	memtype = pci_mapreg_type(pa->pa_pc, pa->pa_tag, ENA_REG_BAR);
	if (pci_mapreg_map(pa, ENA_REG_BAR, memtype, 0,
	    &sc->sc_bus.reg_bar_t, &sc->sc_bus.reg_bar_h, NULL,
	    &sc->sc_reg_ios, 0) != 0) {
		printf(": can't map registers\n");
		return (1);
	}

	/*
	 * BAR2 is the Low Latency Queue descriptor window.  A device without
	 * one cannot do device-memory placement, so failing to map it is not
	 * an error: sc_mem_ios stays 0 and ena_config_llq() leaves TX in host
	 * memory.  It is mapped LINEAR because the HAL addresses it through a
	 * plain pointer, and PREFETCHABLE so the descriptor stores combine.
	 */
	memtype = pci_mapreg_type(pa->pa_pc, pa->pa_tag, ENA_MEM_BAR);
	if (pci_mapreg_map(pa, ENA_MEM_BAR, memtype, BUS_SPACE_MAP_LINEAR |
	    BUS_SPACE_MAP_PREFETCHABLE, &sc->sc_bus.mem_bar_t,
	    &sc->sc_bus.mem_bar_h, NULL, &sc->sc_mem_ios, 0) != 0)
		sc->sc_mem_ios = 0;

	return (0);
}

/*
 * Select a TX placement policy.  Devices from the m8i generation on refuse
 * CREATE_SQ for host-memory placement (admin status 6) and accept only the
 * Low Latency Queue, where the descriptor list and packet header live in
 * device memory behind BAR2.  Older generations accept either.
 *
 * The device advertises what it supports; ena_com_config_dev_mode() picks a
 * configuration and leaves tx_mem_queue_type at HOST when there is no LLQ.
 * Without a mapped BAR2 there is nowhere to put the descriptors, so that case
 * stays on host memory too.
 */
void
ena_config_llq(struct ena_softc *sc, struct ena_com_dev_get_features_ctx *feat)
{
	struct ena_com_dev *ena_dev = sc->sc_ena_dev;
	struct ena_llq_configurations cfg;

	if (sc->sc_mem_ios == 0) {
		ena_dev->tx_mem_queue_type = ENA_ADMIN_PLACEMENT_POLICY_HOST;
		return;
	}

	ena_dev->mem_bar = bus_space_vaddr(sc->sc_bus.mem_bar_t,
	    sc->sc_bus.mem_bar_h);
	if (ena_dev->mem_bar == NULL) {
		ena_dev->tx_mem_queue_type = ENA_ADMIN_PLACEMENT_POLICY_HOST;
		return;
	}

	memset(&cfg, 0, sizeof(cfg));
	cfg.llq_header_location = ENA_ADMIN_INLINE_HEADER;
	cfg.llq_stride_ctrl = ENA_ADMIN_MULTIPLE_DESCS_PER_ENTRY;
	cfg.llq_num_decs_before_header =
	    ENA_ADMIN_LLQ_NUM_DESCS_BEFORE_HEADER_2;
	cfg.llq_ring_entry_size = ENA_ADMIN_LIST_ENTRY_SIZE_128B;
	cfg.llq_ring_entry_size_value = 128;

	if (ena_com_config_dev_mode(ena_dev, &feat->llq, &cfg) != 0)
		ena_dev->tx_mem_queue_type = ENA_ADMIN_PLACEMENT_POLICY_HOST;
}

/*
 * Publish host attributes to the device (SET_HOST_ATTRIBUTES), which is what
 * declares the ENA spec version the driver speaks.  Newer ENA generations
 * (m6i and later) refuse CREATE_CQ until this has been issued, so it must
 * run before any IO queue is created.  FreeBSD and Linux both do it here.
 */
void
ena_config_host_info(struct ena_softc *sc)
{
	struct ena_com_dev *ena_dev = sc->sc_ena_dev;
	struct ena_admin_host_info *hi;
	int bus, dev, func;

	if (ena_com_allocate_host_info(ena_dev) != 0) {
		printf("%s: can't allocate host info\n", ENA_DEVNAME(sc));
		return;
	}

	pci_decompose_tag(sc->sc_pc, sc->sc_tag, &bus, &dev, &func);

	hi = ena_dev->host_attr.host_info;
	hi->os_type = ENA_ADMIN_OS_FREEBSD;
	hi->kernel_ver = osrelease[0];
	strlcpy(hi->kernel_ver_str, osrelease, sizeof(hi->kernel_ver_str));
	hi->os_dist = 0;
	strlcpy(hi->os_dist_str, ostype, sizeof(hi->os_dist_str));
	hi->driver_version = 1;
	hi->num_cpus = ncpus;

	/*
	 * Where the device sits, and the optional datapath features it may
	 * only enable once the driver has said it implements them.  Only claim
	 * what this port actually does: the RX descriptor offset, the interrupt
	 * intervals written when a vector is rearmed, and a configurable RSS
	 * hash key.  ena_com_allocate_host_info() has already filled in
	 * ena_spec_version.
	 */
	hi->bdf = (bus << ENA_ADMIN_HOST_INFO_BUS_SHIFT) |
	    (dev << ENA_ADMIN_HOST_INFO_DEVICE_SHIFT) | func;
	hi->driver_supported_features =
	    ENA_ADMIN_HOST_INFO_RX_OFFSET_MASK |
	    ENA_ADMIN_HOST_INFO_INTERRUPT_MODERATION_MASK |
	    ENA_ADMIN_HOST_INFO_RSS_CONFIGURABLE_FUNCTION_KEY_MASK;

	if (ena_com_set_host_attributes(ena_dev) != 0) {
		printf("%s: can't set host attributes\n", ENA_DEVNAME(sc));
		ena_com_delete_host_info(ena_dev);
	}
}

/*
 * Bring up the ena-com device: mirror FreeBSD's ena_device_init.  Admin runs
 * in polling mode through this path; the caller switches to interrupt-driven
 * admin after the MSI-X handlers are established.
 */
int
ena_device_init(struct ena_softc *sc, struct ena_com_dev_get_features_ctx *feat)
{
	struct ena_com_dev *ena_dev = sc->sc_ena_dev;
	int rc;
	bool readless = true;

	rc = ena_com_mmio_reg_read_request_init(ena_dev);
	if (rc != 0)
		return (rc);

	ena_com_set_mmio_read_mode(ena_dev, readless);

	rc = ena_com_dev_reset(ena_dev, ENA_REGS_RESET_NORMAL);
	if (rc != 0)
		goto err_mmio;

	rc = ena_admin_init(sc, feat);
	if (rc == 0)
		return (0);

	ena_com_delete_host_info(ena_dev);
	if (sc->sc_admin_initialized) {
		ena_com_admin_destroy(ena_dev);
		sc->sc_admin_initialized = 0;
	}
err_mmio:
	ena_com_mmio_reg_read_request_destroy(ena_dev);
	return (rc);
}

/* The caller owns cleanup; recovery must stop DMA before freeing rings. */
int
ena_admin_init(struct ena_softc *sc, struct ena_com_dev_get_features_ctx *feat)
{
	struct ena_com_dev *ena_dev = sc->sc_ena_dev;
	uint32_t aenq_groups;
	uint16_t hint;
	int rc, dma_width;

	rc = ena_com_validate_version(ena_dev);
	if (rc != 0)
		return (rc);

	dma_width = ena_com_get_dma_width(ena_dev);
	if (dma_width < 0)
		return (dma_width);

	rc = ena_com_admin_init(ena_dev, &ena_aenq_handlers);
	if (rc != 0)
		return (rc);
	sc->sc_admin_initialized = 1;

	/* Polled admin keeps the bring-up path free of wait-events. */
	ena_com_set_admin_polling_mode(ena_dev, true);

	/*
	 * Later, commands wait for the admin interrupt.  A wait that times
	 * out with the completion in the queue was let down by the kernel,
	 * whose interrupt is late or lost, not by the device: the HAL then
	 * takes the completion and polls from there on, instead of leaving
	 * the queue stopped for ena_tick() to reset a working device.
	 */
	ena_com_set_admin_auto_polling_mode(ena_dev, true);

	ena_config_host_info(sc);

	rc = ena_com_get_dev_attr_feat(ena_dev, feat);
	if (rc != 0)
		return (rc);

	/*
	 * The intervals ena_intr_queue() asks for, in the device's units.  A
	 * device without the feature takes no interval.
	 */
	sc->sc_rx_intr_delay = sc->sc_tx_intr_delay = 0;
	if (ena_com_init_interrupt_moderation(ena_dev) == 0 &&
	    ena_com_interrupt_moderation_supported(ena_dev)) {
		sc->sc_rx_intr_delay = ENA_RX_INTR_USECS /
		    ena_dev->intr_delay_resolution;
		sc->sc_tx_intr_delay = ENA_TX_INTR_USECS /
		    ena_dev->intr_delay_resolution;
	}

	aenq_groups = BIT(ENA_ADMIN_LINK_CHANGE) | BIT(ENA_ADMIN_KEEP_ALIVE) |
	    BIT(ENA_ADMIN_FATAL_ERROR) | BIT(ENA_ADMIN_WARNING);
	aenq_groups &= feat->aenq.supported_groups;
	rc = ena_com_set_aenq_config(ena_dev, aenq_groups);
	if (rc != 0)
		return (rc);

	/* Arm keep-alive only if negotiated; a 0 hint means driver default. */
	sc->sc_keep_alive_timeout = 0;
	hint = feat->hw_hints.driver_watchdog_timeout;
	if (aenq_groups & BIT(ENA_ADMIN_KEEP_ALIVE)) {
		if (hint == 0)
			sc->sc_keep_alive_timeout = SEC_TO_NSEC(6);
		else if (hint != ENA_HW_HINTS_NO_TIMEOUT)
			sc->sc_keep_alive_timeout = MSEC_TO_NSEC(hint);
	}

	ena_config_llq(sc, feat);

	return (0);
}

/*
 * MSI-X: vector 0 == admin/AENQ, vectors 1..N == IO queues distributed over
 * CPUs by intrmap.
 */
int
ena_setup_interrupts(struct ena_softc *sc, struct pci_attach_args *pa)
{
	struct ena_com_dev *ena_dev = sc->sc_ena_dev;
	pci_intr_handle_t ih;
	const char *intrstr;
	unsigned int maxq;
	int msix, nvec, i;

	msix = pci_intr_msix_count(pa);
	if (msix < 2) {
		printf(": not enough MSI-X vectors");
		return (1);
	}

	/* Admin/AENQ on vector 0. */
	if (pci_intr_map_msix(pa, 0, &ih) != 0) {
		printf(": can't map admin interrupt");
		return (1);
	}
	intrstr = pci_intr_string(sc->sc_pc, ih);
	sc->sc_admin_ih = pci_intr_establish(sc->sc_pc, ih,
	    IPL_NET | IPL_MPSAFE, ena_intr_admin, sc, ENA_DEVNAME(sc));
	if (sc->sc_admin_ih == NULL) {
		printf(": can't establish admin interrupt");
		return (1);
	}
	if (intrstr != NULL)
		printf(": %s", intrstr);

	/*
	 * IO queue vectors over the remaining MSI-X.  intrmap clamps the
	 * count to the CPU count; cap it at the device's IO-queue limit so
	 * the indirection table and queue creation stay within range.
	 */
	nvec = msix - 1;
	maxq = sc->sc_max_io_queues;
again:
	sc->sc_intrmap = intrmap_create(&sc->sc_dev, nvec, maxq,
	    INTRMAP_POWEROF2);
	sc->sc_nqueues = intrmap_count(sc->sc_intrmap);

	sc->sc_queues = mallocarray(sc->sc_nqueues, sizeof(*sc->sc_queues),
	    M_DEVBUF, M_WAITOK | M_ZERO);

	for (i = 0; i < sc->sc_nqueues; i++) {
		struct ena_queue *eq = &sc->sc_queues[i];
		int vec = i + 1;

		eq->eq_sc = sc;
		eq->eq_idx = i;
		eq->eq_intr = vec;
		eq->eq_tx_ring_size = sc->sc_tx_ring_size;
		eq->eq_rx_ring_size = sc->sc_rx_ring_size;
		mtx_init(&eq->eq_tx_mtx, IPL_NET);
		mtx_init(&eq->eq_rx_mtx, IPL_NET);
		ml_init(&eq->eq_rx_held);
		timeout_set(&eq->eq_rx_refill, ena_rx_refill, eq);

		if (pci_intr_map_msix(pa, vec, &ih) != 0) {
			printf(": can't map queue interrupt %d\n", vec);
			goto fail;
		}
		snprintf(eq->eq_intrname, sizeof(eq->eq_intrname), "%s:%d",
		    ENA_DEVNAME(sc), i);
		eq->eq_ih = pci_intr_establish_cpu(sc->sc_pc, ih,
		    IPL_NET | IPL_MPSAFE, intrmap_cpu(sc->sc_intrmap, i),
		    ena_intr_queue, eq, eq->eq_intrname);
		if (eq->eq_ih == NULL) {
			/*
			 * The interrupt controller may give one device
			 * fewer vectors than the device has queues.
			 */
			if (sc->sc_nqueues > 1) {
				maxq = sc->sc_nqueues / 2;
				ena_free_queues(sc, i);
				goto again;
			}
			printf(": can't establish queue interrupt %d\n", vec);
			goto fail;
		}
	}

	/* Admin completions are interrupt-driven from here on. */
	ena_com_set_admin_polling_mode(ena_dev, false);

	return (0);

fail:
	ena_free_queues(sc, i);
	pci_intr_disestablish(sc->sc_pc, sc->sc_admin_ih);
	sc->sc_admin_ih = NULL;
	return (1);
}

/*
 * Undo ena_setup_interrupts for the queues: the interrupts of the first n,
 * the queue array and the map.
 */
void
ena_free_queues(struct ena_softc *sc, int n)
{
	while (n-- > 0) {
		pci_intr_disestablish(sc->sc_pc, sc->sc_queues[n].eq_ih);
		timeout_del(&sc->sc_queues[n].eq_rx_refill);
	}
	free(sc->sc_queues, M_DEVBUF,
	    sc->sc_nqueues * sizeof(*sc->sc_queues));
	sc->sc_queues = NULL;
	intrmap_destroy(sc->sc_intrmap);
	sc->sc_intrmap = NULL;
	sc->sc_nqueues = 0;
}

/*
 * Number of IO queues the device can support.  Mirror the ena-com feature
 * selection: prefer the "max queue ext" descriptor when the device offers
 * it, otherwise fall back to the legacy queue feature.  The result still
 * gets clamped by the MSI-X vector and CPU count in ena_setup_interrupts.
 */
unsigned int
ena_calc_max_io_queues(struct ena_softc *sc,
    struct ena_com_dev_get_features_ctx *feat)
{
	struct ena_com_dev *ena_dev = sc->sc_ena_dev;
	unsigned int tx_sq, rx_sq, io_cq, n;

	if (ena_dev->supported_features & BIT(ENA_ADMIN_MAX_QUEUES_EXT)) {
		struct ena_admin_queue_ext_feature_fields *ext =
		    &feat->max_queue_ext.max_queue_ext;

		tx_sq = ext->max_tx_sq_num;
		rx_sq = ext->max_rx_sq_num;
		io_cq = MIN(ext->max_tx_cq_num, ext->max_rx_cq_num);
	} else {
		tx_sq = rx_sq = feat->max_queues.max_sq_num;
		io_cq = feat->max_queues.max_cq_num;
	}

	/* With LLQ placement the TX queues come out of the LLQ pool. */
	if (ena_dev->tx_mem_queue_type == ENA_ADMIN_PLACEMENT_POLICY_DEV)
		tx_sq = feat->llq.max_llq_num;

	n = MIN(MIN(tx_sq, rx_sq), io_cq);
	n = MIN(n, ENA_MAX_NUM_IO_QUEUES);
	if (n == 0)
		n = 1;

	return (n);
}

/*
 * Ring depth the device will accept, as a power of two.  TX and RX are sized
 * separately because a device may advertise different maxima for them: each
 * direction is bounded by the shallower of its submission and completion
 * queue.  Ring depth must be a power of two, so the advertised maximum is
 * rounded down rather than used directly.
 *
 * This runs at attach and again at every reset, so it prints nothing.  On
 * failure the ring sizes are what was refused, 0 if the device advertised no
 * depth at all.
 */
int
ena_calc_io_queue_size(struct ena_softc *sc,
    struct ena_com_dev_get_features_ctx *feat)
{
	struct ena_com_dev *ena_dev = sc->sc_ena_dev;
	unsigned int tx_sq, tx_cq, tx_max, rx_max, tx_descs;

	if (ena_dev->supported_features & BIT(ENA_ADMIN_MAX_QUEUES_EXT)) {
		struct ena_admin_queue_ext_feature_fields *ext =
		    &feat->max_queue_ext.max_queue_ext;

		tx_sq = ext->max_tx_sq_depth;
		tx_cq = ext->max_tx_cq_depth;
		rx_max = MIN(ext->max_rx_sq_depth, ext->max_rx_cq_depth);
		tx_descs = ext->max_per_packet_tx_descs;
	} else {
		tx_sq = feat->max_queues.max_sq_depth;
		tx_cq = feat->max_queues.max_cq_depth;
		rx_max = MIN(tx_sq, tx_cq);
		tx_descs = feat->max_queues.max_packet_tx_descs;
	}

	/* An LLQ has its own depth limit in place of the host SQ's. */
	if (ena_dev->tx_mem_queue_type == ENA_ADMIN_PLACEMENT_POLICY_DEV)
		tx_sq = feat->llq.max_llq_depth;
	tx_max = MIN(tx_sq, tx_cq);

	if (tx_max == 0 || rx_max == 0) {
		sc->sc_tx_ring_size = sc->sc_rx_ring_size = 0;
		return (1);
	}

	if (!powerof2(tx_max))
		tx_max = 1U << (fls(tx_max) - 1);
	if (!powerof2(rx_max))
		rx_max = 1U << (fls(rx_max) - 1);

	sc->sc_tx_ring_size = MIN(ENA_DEFAULT_TX_DESC, tx_max);
	sc->sc_rx_ring_size = MIN(ENA_DEFAULT_RX_DESC, rx_max);

	/*
	 * The device's limit on the descriptors of one TX packet counts the
	 * metadata descriptor.  A device that advertises 0 has no limit.
	 */
	if (tx_descs == 0)
		tx_descs = ENA_PKT_MAX_BUFS + 1;
	sc->sc_tx_max_bufs = MIN(MAX(tx_descs - 1, 1), ENA_PKT_MAX_BUFS);

	/*
	 * Below this the RX ring cannot hold the low-water mark that
	 * ena_init() seeds it with, so refill would never make progress.
	 */
	if (sc->sc_tx_ring_size < ENA_MIN_RING_SIZE ||
	    sc->sc_rx_ring_size < ENA_MIN_RING_SIZE)
		return (1);

	return (0);
}

/*
 * Allocate the RSS host resources (indirection table + hash key) once.
 * Issues admin GET_FEATURE commands, so it is called from ena_rss_configure()
 * in the ena_init() path where the admin queue is live -- NOT from attach,
 * where interrupt-driven admin completions are not yet serviced.
 */
int
ena_rss_init(struct ena_softc *sc)
{
	struct ena_com_dev *ena_dev = sc->sc_ena_dev;
	int rc;

	if (sc->sc_rss_ready)
		return (0);

	/*
	 * ena_com_rss_init() issues admin GET_FEATURE commands, so it must run
	 * with the admin queue live (i.e. from the ena_init path, not attach).
	 */
	rc = ena_com_rss_init(ena_dev, ENA_RX_RSS_TABLE_LOG_SIZE);
	if (rc == 0)
		sc->sc_rss_ready = 1;

	return (rc);
}

/*
 * Program the RSS indirection table and Toeplitz hash into the device.
 * Must run after ena_create_io_queues(): ena_com_indirect_table_set()
 * resolves each host entry to a device RX completion queue, which only
 * exists once the IO queues are created.  Re-run on every ena_init().
 * Best-effort: log and continue on failure (device keeps its previous,
 * single-queue-safe defaults).
 */
void
ena_rss_configure(struct ena_softc *sc)
{
	struct ena_com_dev *ena_dev = sc->sc_ena_dev;
	uint8_t key[ENA_HASH_KEY_SIZE];
	unsigned int i, tbl_size;
	int rc;

	if (sc->sc_nqueues <= 1)
		return;

	/* One-time RSS host allocation; needs a live admin queue. */
	if (ena_rss_init(sc) != 0) {
		printf("%s: RSS init failed; RX uses a single queue\n",
		    ENA_DEVNAME(sc));
		return;
	}

	/* Spread the indirection table entries across the active RX queues. */
	tbl_size = 1U << ENA_RX_RSS_TABLE_LOG_SIZE;
	for (i = 0; i < tbl_size; i++) {
		rc = ena_com_indirect_table_fill_entry(ena_dev, i,
		    ENA_IO_RXQ_IDX(i % sc->sc_nqueues));
		if (rc != 0) {
			printf("%s: RSS indirection fill failed: %d\n",
			    ENA_DEVNAME(sc), rc);
			return;
		}
	}

	rc = ena_com_indirect_table_set(ena_dev);
	if (rc != 0) {
		printf("%s: RSS indirection set failed: %d\n",
		    ENA_DEVNAME(sc), rc);
		return;
	}

	/*
	 * Program the symmetric Toeplitz key shared with the stack's flow
	 * hashing, then the default hash input fields.  Some ENA VFs (e.g.
	 * the m5/Nitro generation) advertise the indirection table but not
	 * the RSS_HASH_FUNCTION/RSS_HASH_INPUT features, so these calls
	 * return ENA_COM_UNSUPPORTED; that is expected and non-fatal -- the
	 * device keeps its built-in hash, which still spreads RX across the
	 * indirection table's queues.  Match the FreeBSD reference driver and
	 * only treat other errors as failures (sys/dev/ena/ena_rss.c).
	 */
	ena_rss_key_fill(key, sizeof(key));
	rc = ena_com_fill_hash_function(ena_dev, ENA_ADMIN_TOEPLITZ, key,
	    sizeof(key), 0xffffffff);
	if (rc != 0 && rc != ENA_COM_UNSUPPORTED) {
		printf("%s: RSS hash function set failed: %d\n",
		    ENA_DEVNAME(sc), rc);
		return;
	}

	rc = ena_com_set_default_hash_ctrl(ena_dev);
	if (rc != 0 && rc != ENA_COM_UNSUPPORTED)
		printf("%s: RSS hash control set failed: %d\n",
		    ENA_DEVNAME(sc), rc);
}

void
ena_setup_ifp(struct ena_softc *sc, uint8_t *mac)
{
	struct ifnet *ifp = &sc->sc_arpcom.ac_if;
	uint32_t cap = sc->sc_tx_offload_cap;

	memcpy(sc->sc_arpcom.ac_enaddr, mac, ETHER_ADDR_LEN);

	strlcpy(ifp->if_xname, ENA_DEVNAME(sc), IFNAMSIZ);
	ifp->if_softc = sc;
	ifp->if_flags = IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST;
	ifp->if_xflags = IFXF_MPSAFE;
	ifp->if_ioctl = ena_ioctl;
	ifp->if_qstart = ena_start;
	ifp->if_hardmtu = sc->sc_max_mtu;
	/*
	 * TX checksum offload.  The device places an offloaded checksum only
	 * when ena_encap() emits a metadata descriptor describing the L3/L4
	 * protocol and the L3 header offset/length (see ena_tx_csum()); a
	 * stale or missing descriptor silently corrupts the packet.  OpenBSD
	 * pre-seeds the L4 pseudo-header checksum (in_proto_cksum_out()), so
	 * we drive the device in its "partial" L4 mode -- advertise the
	 * *_CSUM_PART device capabilities, not *_CSUM_FULL.
	 */
	ifp->if_capabilities = IFCAP_VLAN_MTU;
	if (ISSET(cap, ENA_ADMIN_FEATURE_OFFLOAD_DESC_TX_L3_CSUM_IPV4_MASK))
		ifp->if_capabilities |= IFCAP_CSUM_IPv4;
	if (ISSET(cap,
	    ENA_ADMIN_FEATURE_OFFLOAD_DESC_TX_L4_IPV4_CSUM_PART_MASK))
		ifp->if_capabilities |= IFCAP_CSUM_TCPv4 | IFCAP_CSUM_UDPv4;
	if (ISSET(cap,
	    ENA_ADMIN_FEATURE_OFFLOAD_DESC_TX_L4_IPV6_CSUM_PART_MASK))
		ifp->if_capabilities |= IFCAP_CSUM_TCPv6 | IFCAP_CSUM_UDPv6;
#ifndef SMALL_KERNEL
	/*
	 * Software LRO (RX TCP coalescing).  The host-side coalescer in
	 * tcp_softlro_glue() does the work; ena_rxeof() feeds TCP segments
	 * to it when the IFXF_LRO flag is set.  On by default, as in the
	 * other drivers that offer it; ifconfig -tcplro turns it off.
	 */
	ifp->if_capabilities |= IFCAP_LRO;
	ifp->if_xflags |= IFXF_LRO;
#endif

	ifq_init_maxlen(&ifp->if_snd, sc->sc_tx_ring_size);

	ifmedia_init(&sc->sc_media, IFM_IMASK, ena_media_change,
	    ena_media_status);
	ifmedia_add(&sc->sc_media, IFM_ETHER | IFM_AUTO, 0, NULL);
	ifmedia_set(&sc->sc_media, IFM_ETHER | IFM_AUTO);

	if_attach(ifp);
	ether_ifattach(ifp);
	/* ether_ifattach() sets ETHERMTU whatever the device can take. */
	if (ifp->if_mtu > ifp->if_hardmtu)
		ifp->if_mtu = ifp->if_hardmtu;

	if_attach_iqueues(ifp, sc->sc_nqueues);
	if_attach_queues(ifp, sc->sc_nqueues);
}

/* ------------------------------------------------------------------------ *
 * ifnet control
 * ------------------------------------------------------------------------ */

int
ena_ioctl(struct ifnet *ifp, u_long cmd, caddr_t data)
{
	struct ena_softc *sc = ifp->if_softc;
	struct ifreq *ifr = (struct ifreq *)data;
	int error = 0, s;

	s = splnet();

	switch (cmd) {
	case SIOCSIFADDR:
		ifp->if_flags |= IFF_UP;
		if (!ISSET(ifp->if_flags, IFF_RUNNING))
			error = ena_init(sc);
		break;
	case SIOCSIFFLAGS:
		if (ISSET(ifp->if_flags, IFF_UP)) {
			if (ISSET(ifp->if_flags, IFF_RUNNING))
				error = ENETRESET;
			else
				error = ena_init(sc);
		} else {
			if (ISSET(ifp->if_flags, IFF_RUNNING))
				ena_stop(sc);
			else
				timeout_del(&sc->sc_tick);
		}
		break;
	case SIOCSIFMTU:
		if (ifr->ifr_mtu < ENA_MIN_MTU ||
		    ifr->ifr_mtu > ifp->if_hardmtu)
			error = EINVAL;
		else if (ifp->if_mtu != ifr->ifr_mtu) {
			/*
			 * No queue depends on the MTU, so a running interface
			 * only has to tell the device, and keeps its MTU if
			 * the device refuses.  A stopped one is told by
			 * ena_init() when it comes up.
			 */
			if (ISSET(ifp->if_flags, IFF_RUNNING)) {
				error = ena_com_set_dev_mtu(sc->sc_ena_dev,
				    ifr->ifr_mtu);
				/* -1 would restart the ioctl as ERESTART. */
				if (error == ENA_COM_TRY_AGAIN)
					error = EBUSY;
			}
			if (error == 0)
				ifp->if_mtu = ifr->ifr_mtu;
		}
		break;
	case SIOCGIFMEDIA:
	case SIOCSIFMEDIA:
		error = ifmedia_ioctl(ifp, ifr, &sc->sc_media, cmd);
		break;
	case SIOCGIFRXR:
		error = ena_rxrinfo(sc, (struct if_rxrinfo *)ifr->ifr_data);
		break;
	default:
		error = ether_ioctl(ifp, &sc->sc_arpcom, cmd, data);
	}

	if (error == ENETRESET) {
		/* Multicast/rx filter refresh: ENA falls back to allmulti. */
		error = 0;
	}

	splx(s);
	return (error);
}

int
ena_rxrinfo(struct ena_softc *sc, struct if_rxrinfo *ifri)
{
	struct if_rxring_info *ifrs;
	unsigned int i;
	int error;

	ifrs = mallocarray(sc->sc_nqueues, sizeof(*ifrs), M_TEMP,
	    M_WAITOK | M_ZERO | M_CANFAIL);
	if (ifrs == NULL)
		return (ENOMEM);

	for (i = 0; i < sc->sc_nqueues; i++) {
		struct ena_queue *eq = &sc->sc_queues[i];

		ifrs[i].ifr_size = MCLBYTES;
		snprintf(ifrs[i].ifr_name, sizeof(ifrs[i].ifr_name), "%u", i);
		ifrs[i].ifr_info = eq->eq_rx_ring;
	}

	error = if_rxr_info_ioctl(ifri, sc->sc_nqueues, ifrs);
	free(ifrs, M_TEMP, sc->sc_nqueues * sizeof(*ifrs));
	return (error);
}

int
ena_media_change(struct ifnet *ifp)
{
	return (0);
}

void
ena_media_status(struct ifnet *ifp, struct ifmediareq *ifmr)
{
	struct ena_softc *sc = ifp->if_softc;

	ifmr->ifm_status = IFM_AVALID;
	ifmr->ifm_active = IFM_ETHER | IFM_AUTO;

	if (sc->sc_link_state == LINK_STATE_FULL_DUPLEX ||
	    sc->sc_link_state == LINK_STATE_UP)
		ifmr->ifm_status |= IFM_ACTIVE;
}

/*
 * Report the link the device last announced, or down for as long as the
 * device has failed to recover: it passes nothing then, whatever it said.
 */
void
ena_link_update(struct ena_softc *sc)
{
	struct ifnet *ifp = &sc->sc_arpcom.ac_if;
	int link = sc->sc_recover ? LINK_STATE_DOWN : sc->sc_link_pending;

	NET_ASSERT_LOCKED();

	sc->sc_link_state = link;
	if (ifp->if_link_state != link) {
		ifp->if_link_state = link;
		if_link_state_change(ifp);
	}
}

void
ena_link_task(void *arg)
{
	struct ena_softc *sc = arg;

	NET_LOCK();
	ena_link_update(sc);
	NET_UNLOCK();
}

/* ------------------------------------------------------------------------ *
 * init / stop
 * ------------------------------------------------------------------------ */

int
ena_init(struct ena_softc *sc)
{
	struct ifnet *ifp = &sc->sc_arpcom.ac_if;
	unsigned int i;
	int rc;

	if (sc->sc_detaching)
		return (ENXIO);

	if (ISSET(ifp->if_flags, IFF_RUNNING))
		ena_stop(sc);

	if (!ena_dev_present(sc)) {
		rc = ENXIO;
		goto fail;
	}

	/*
	 * A failed recovery can be retried by bringing the interface up, and
	 * a queue the device kept at the last stop has to be reset away.
	 */
	if (!atomic_load_int(&sc->sc_admin_up) ||
	    !ena_com_get_admin_running_state(sc->sc_ena_dev) ||
	    sc->sc_io_unacked) {
		rc = ena_reset_device(sc);
		if (rc != 0)
			goto fail;
	}

	rc = ena_create_io_queues(sc);
	if (rc != 0) {
		if (!sc->sc_recover)
			printf("%s: failed to create IO queues\n",
			    ENA_DEVNAME(sc));
		goto fail;
	}

	/* Flush the RSS table now that the RX queues exist (best-effort). */
	ena_rss_configure(sc);

	/*
	 * Program the device MTU on every bring-up so the device accepts and
	 * delivers frames up to ifp->if_mtu (the L3 payload MTU, which is what
	 * the device expects).  The RX path posts fixed MCLBYTES clusters and
	 * reassembles a frame that the device scatters across several of them
	 * (see ena_rxeof), so no RX buffer resizing is needed.  Treat a failure
	 * as non-fatal -- like the RSS table above -- so a quirky device cannot
	 * wedge the whole interface; the worst case is that frames larger than
	 * the device's default MTU are not received.
	 */
	rc = ena_com_set_dev_mtu(sc->sc_ena_dev, ifp->if_mtu);
	if (rc != 0)
		printf("%s: failed to set device MTU %u\n", ENA_DEVNAME(sc),
		    ifp->if_mtu);

	/*
	 * Fill the RX rings before enabling the datapath, and keep them
	 * full: the low watermark is the ring.  The device of an m9g
	 * instance passes nothing from the network to a 1024 entry ring
	 * that holds 256 buffers or fewer.
	 */
	for (i = 0; i < sc->sc_nqueues; i++) {
		struct ena_queue *eq = &sc->sc_queues[i];

		if_rxr_init(&eq->eq_rx_ring, eq->eq_rx_ring_size - 1,
		    eq->eq_rx_ring_size - 1);
		mtx_enter(&eq->eq_rx_mtx);
		ena_rx_fill(eq);
		mtx_leave(&eq->eq_rx_mtx);
	}

	SET(ifp->if_flags, IFF_RUNNING);
	sc->sc_up = 1;

	/*
	 * Arm each IO queue's completion interrupt now that the queues exist
	 * and the datapath is up.  ena_intr_queue() re-arms the vector after
	 * every pass, but nothing else performs the INITIAL unmask, so without
	 * this a freshly (re)created completion queue is left masked: the
	 * device writes TX/RX completions but raises no interrupt, ena_txeof()
	 * never runs, and TX wedges until a full device reset.  This bites the
	 * interface down/up path, which does not reset the device to implicitly
	 * re-bootstrap the vector.  Use the same rearm as ena_intr_queue().
	 */
	for (i = 0; i < sc->sc_nqueues; i++) {
		struct ena_queue *eq = &sc->sc_queues[i];
		struct ena_eth_io_intr_reg intr_reg;

		/*
		 * A ring the fill above left short is tried again now that
		 * the interface is up, which is when retries are armed.
		 */
		mtx_enter(&eq->eq_rx_mtx);
		ena_rx_fill(eq);
		mtx_leave(&eq->eq_rx_mtx);

		ena_com_update_intr_reg(&intr_reg, 0, 0, true, false);
		ena_com_unmask_intr(eq->eq_tx_cq, &intr_reg);
		ena_com_unmask_intr(eq->eq_rx_cq, &intr_reg);
	}

	for (i = 0; i < sc->sc_nqueues; i++) {
		ifq_clr_oactive(ifp->if_ifqs[i]);
		ifq_restart(ifp->if_ifqs[i]);
	}

	/* The device works again: report what it says about the link. */
	if (sc->sc_recover) {
		sc->sc_recover = 0;
		ena_link_update(sc);
	}

	sc->sc_keep_alive_ts = getnsecuptime();
	timeout_add_sec(&sc->sc_tick, 1);

	return (0);

fail:
	ena_recover_later(sc, rc);
	return (rc);
}

void
ena_stop(struct ena_softc *sc)
{
	ena_quiesce(sc);
	ena_destroy_io_queues(sc);
}

/* Stop software users without releasing memory still accessible by DMA. */
void
ena_quiesce(struct ena_softc *sc)
{
	struct ifnet *ifp = &sc->sc_arpcom.ac_if;
	unsigned int i;

	CLR(ifp->if_flags, IFF_RUNNING);
	sc->sc_up = 0;

	timeout_del(&sc->sc_tick);

	for (i = 0; i < sc->sc_nqueues; i++) {
		struct ena_queue *eq = &sc->sc_queues[i];

		ifq_clr_oactive(ifp->if_ifqs[i]);
		ifq_barrier(ifp->if_ifqs[i]);
		timeout_del(&eq->eq_rx_refill);
	}

	intr_barrier(sc->sc_admin_ih);
	for (i = 0; i < sc->sc_nqueues; i++)
		intr_barrier(sc->sc_queues[i].eq_ih);

	/* A callback may have rearmed itself before the datapath stopped. */
	timeout_del_barrier(&sc->sc_tick);
	timeout_del(&sc->sc_tick);
	for (i = 0; i < sc->sc_nqueues; i++) {
		timeout_del_barrier(&sc->sc_queues[i].eq_rx_refill);
		timeout_del(&sc->sc_queues[i].eq_rx_refill);
	}
}

/* ------------------------------------------------------------------------ *
 * IO queue lifecycle
 * ------------------------------------------------------------------------ */

int
ena_create_io_queues(struct ena_softc *sc)
{
	struct ena_com_dev *ena_dev = sc->sc_ena_dev;
	struct ifnet *ifp = &sc->sc_arpcom.ac_if;
	struct ena_com_create_io_ctx ctx;
	unsigned int i;
	int rc;

	/* From here on the device may own host buffers again. */
	sc->sc_dev_quiesced = 0;

	for (i = 0; i < sc->sc_nqueues; i++) {
		struct ena_queue *eq = &sc->sc_queues[i];
		uint16_t qid;

		if (ena_queue_alloc(sc, eq) != 0)
			goto destroy;

		eq->eq_ifq = ifp->if_ifqs[i];
		ifp->if_ifqs[i]->ifq_softc = eq;
		eq->eq_ifiq = ifp->if_iqs[i];

		/* TX queue. */
		memset(&ctx, 0, sizeof(ctx));
		qid = ENA_IO_TXQ_IDX(i);
		ctx.mem_queue_type = ena_dev->tx_mem_queue_type;
		ctx.direction = ENA_COM_IO_QUEUE_DIRECTION_TX;
		ctx.qid = qid;
		ctx.msix_vector = eq->eq_intr;
		ctx.queue_size = eq->eq_tx_ring_size;
		ctx.numa_node = -1;
		rc = ena_com_create_io_queue(ena_dev, &ctx);
		if (rc != 0)
			goto destroy;
		rc = ena_com_get_io_handlers(ena_dev, qid, &eq->eq_tx_sq,
		    &eq->eq_tx_cq);
		if (rc != 0) {
			ena_com_destroy_io_queue(ena_dev, qid);
			goto destroy;
		}

		/*
		 * Under LLQ the header is written into device memory instead
		 * of being read over DMA, up to what the negotiated entry
		 * size leaves room for.
		 */
		eq->eq_tx_push_max = ena_dev->tx_mem_queue_type ==
		    ENA_ADMIN_PLACEMENT_POLICY_DEV ?
		    eq->eq_tx_sq->tx_max_header_size : 0;
		if (eq->eq_tx_push_max > 0 && eq->eq_tx_push_buf == NULL) {
			eq->eq_tx_push_buf = malloc(eq->eq_tx_push_max,
			    M_DEVBUF, M_WAITOK | M_ZERO);
		}

		/* RX queue. */
		memset(&ctx, 0, sizeof(ctx));
		qid = ENA_IO_RXQ_IDX(i);
		ctx.mem_queue_type = ENA_ADMIN_PLACEMENT_POLICY_HOST;
		ctx.direction = ENA_COM_IO_QUEUE_DIRECTION_RX;
		ctx.qid = qid;
		ctx.msix_vector = eq->eq_intr;
		ctx.queue_size = eq->eq_rx_ring_size;
		ctx.numa_node = -1;
		rc = ena_com_create_io_queue(ena_dev, &ctx);
		if (rc != 0)
			goto destroy;
		rc = ena_com_get_io_handlers(ena_dev, qid, &eq->eq_rx_sq,
		    &eq->eq_rx_cq);
		if (rc != 0) {
			ena_com_destroy_io_queue(ena_dev, qid);
			goto destroy;
		}
	}

	return (0);

destroy:
	ena_destroy_io_queues(sc);
	return (ENXIO);
}

void
ena_destroy_io_queues(struct ena_softc *sc)
{
	struct ena_com_dev *ena_dev = sc->sc_ena_dev;
	unsigned int i;
	int unacked = 0;

	/*
	 * Ask the device to give its queues up, unless a reset already took
	 * them.  One it does not acknowledge is still live: the device goes
	 * on writing completions into its rings and received frames into the
	 * posted clusters until it is reset, so try that before anything is
	 * freed.
	 */
	if (!sc->sc_dev_quiesced) {
		for (i = 0; i < sc->sc_nqueues; i++) {
			struct ena_queue *eq = &sc->sc_queues[i];

			if (eq->eq_tx_sq != NULL && ena_com_destroy_io_queue(
			    ena_dev, ENA_IO_TXQ_IDX(i)) == 0)
				eq->eq_tx_sq = NULL;
			if (eq->eq_rx_sq != NULL && ena_com_destroy_io_queue(
			    ena_dev, ENA_IO_RXQ_IDX(i)) == 0)
				eq->eq_rx_sq = NULL;
			if (eq->eq_tx_sq != NULL || eq->eq_rx_sq != NULL)
				unacked = 1;
		}
		if (unacked)
			(void)ena_hw_reset(sc, ENA_REGS_RESET_ADMIN_TO);
	}

	for (i = 0; i < sc->sc_nqueues; i++) {
		struct ena_queue *eq = &sc->sc_queues[i];
		int rx_acked = sc->sc_dev_quiesced || eq->eq_rx_sq == NULL;

		if (sc->sc_dev_quiesced) {
			if (eq->eq_tx_sq != NULL)
				ena_com_free_io_queue(ena_dev,
				    ENA_IO_TXQ_IDX(i));
			if (eq->eq_rx_sq != NULL)
				ena_com_free_io_queue(ena_dev,
				    ENA_IO_RXQ_IDX(i));
			eq->eq_tx_sq = NULL;
			eq->eq_rx_sq = NULL;
		}

		/*
		 * Without an acknowledgement the rings stay with the HAL and
		 * the clusters are parked, until ena_init() resets the device.
		 */
		ena_queue_free(sc, eq, rx_acked);
	}

	sc->sc_io_unacked = unacked && !sc->sc_dev_quiesced;
}

int
ena_queue_alloc(struct ena_softc *sc, struct ena_queue *eq)
{
	bus_size_t txlen;
	unsigned int i;

	eq->eq_tx_buf = mallocarray(eq->eq_tx_ring_size,
	    sizeof(struct ena_tx_buf), M_DEVBUF, M_WAITOK | M_ZERO);
	eq->eq_tx_free_ids = mallocarray(eq->eq_tx_ring_size,
	    sizeof(uint16_t), M_DEVBUF, M_WAITOK | M_ZERO);
	eq->eq_rx_buf = mallocarray(eq->eq_rx_ring_size,
	    sizeof(struct ena_rx_buf), M_DEVBUF, M_WAITOK | M_ZERO);
	eq->eq_rx_free_ids = mallocarray(eq->eq_rx_ring_size,
	    sizeof(uint16_t), M_DEVBUF, M_WAITOK | M_ZERO);

	/* The longest frame the interface can be configured to send. */
	txlen = MAX(ENA_MAX_FRAME_LEN, (bus_size_t)sc->sc_max_mtu +
	    ETHER_HDR_LEN + ETHER_VLAN_ENCAP_LEN);

	for (i = 0; i < eq->eq_tx_ring_size; i++) {
		eq->eq_tx_free_ids[i] = i;
		if (bus_dmamap_create(sc->sc_dmat, txlen,
		    sc->sc_tx_max_bufs, txlen, 0,
		    BUS_DMA_WAITOK | BUS_DMA_64BIT,
		    &eq->eq_tx_buf[i].etx_map) != 0)
			goto fail;
	}
	for (i = 0; i < eq->eq_rx_ring_size; i++) {
		eq->eq_rx_free_ids[i] = i;
		if (bus_dmamap_create(sc->sc_dmat, MCLBYTES, 1, MCLBYTES, 0,
		    BUS_DMA_WAITOK | BUS_DMA_64BIT,
		    &eq->eq_rx_buf[i].erx_map) != 0)
			goto fail;
	}

	eq->eq_tx_prod = 0;
	eq->eq_tx_cons = 0;
	eq->eq_tx_completions = 0;
	eq->eq_tx_stall_last = 0;
	eq->eq_tx_stall_ticks = 0;
	eq->eq_rx_prod = 0;
	eq->eq_rx_cons = 0;
	eq->eq_rx_fault = 0;

	return (0);

fail:
	ena_queue_free(sc, eq, sc->sc_dev_quiesced);
	return (ENOMEM);
}

/*
 * Release the host side of a queue.  rx_acked says whether the device has
 * acknowledged that it will no longer write into the RX clusters (a reset or
 * the destruction of the RX queue completed).  When it has not, the clusters
 * are parked on eq_rx_held instead of being freed: a cluster returned to the
 * mbuf pool while the device still holds its descriptor gets a frame DMA'd
 * over the pool's free-list pointers, which is how the mcl2k free list was
 * found corrupted after a run of RX resets.  The parked clusters are freed
 * by the next call that is acknowledged.
 */
void
ena_queue_free(struct ena_softc *sc, struct ena_queue *eq, int rx_acked)
{
	unsigned int i;

	if (eq->eq_rx_buf != NULL) {
		for (i = 0; i < eq->eq_rx_ring_size; i++) {
			struct ena_rx_buf *rb = &eq->eq_rx_buf[i];

			if (rb->erx_map != NULL) {
				if (rb->erx_mbuf != NULL) {
					bus_dmamap_unload(sc->sc_dmat,
					    rb->erx_map);
					ml_enqueue(&eq->eq_rx_held,
					    rb->erx_mbuf);
					rb->erx_mbuf = NULL;
				}
				bus_dmamap_destroy(sc->sc_dmat, rb->erx_map);
				rb->erx_map = NULL;
			}
		}
		free(eq->eq_rx_buf, M_DEVBUF,
		    eq->eq_rx_ring_size * sizeof(struct ena_rx_buf));
		eq->eq_rx_buf = NULL;
	}

	if (rx_acked)
		ml_purge(&eq->eq_rx_held);

	if (eq->eq_tx_buf != NULL) {
		for (i = 0; i < eq->eq_tx_ring_size; i++) {
			struct ena_tx_buf *tb = &eq->eq_tx_buf[i];

			if (tb->etx_map != NULL) {
				if (tb->etx_mbuf != NULL) {
					bus_dmamap_unload(sc->sc_dmat,
					    tb->etx_map);
					m_freem(tb->etx_mbuf);
					tb->etx_mbuf = NULL;
				}
				bus_dmamap_destroy(sc->sc_dmat, tb->etx_map);
				tb->etx_map = NULL;
			}
		}
		free(eq->eq_tx_buf, M_DEVBUF,
		    eq->eq_tx_ring_size * sizeof(struct ena_tx_buf));
		eq->eq_tx_buf = NULL;
	}

	if (eq->eq_rx_free_ids != NULL) {
		free(eq->eq_rx_free_ids, M_DEVBUF,
		    eq->eq_rx_ring_size * sizeof(uint16_t));
		eq->eq_rx_free_ids = NULL;
	}

	if (eq->eq_tx_free_ids != NULL) {
		free(eq->eq_tx_free_ids, M_DEVBUF,
		    eq->eq_tx_ring_size * sizeof(uint16_t));
		eq->eq_tx_free_ids = NULL;
	}
	if (eq->eq_tx_push_buf != NULL) {
		free(eq->eq_tx_push_buf, M_DEVBUF, eq->eq_tx_push_max);
		eq->eq_tx_push_buf = NULL;
	}
}

/* ------------------------------------------------------------------------ *
 * RX datapath
 * ------------------------------------------------------------------------ */

void
ena_rx_fill(struct ena_queue *eq)
{
	struct ena_softc *sc = eq->eq_sc;
	struct ena_com_buf ebuf;
	struct mbuf *m;
	u_int slots;
	uint16_t req_id;
	int rc;

	MUTEX_ASSERT_LOCKED(&eq->eq_rx_mtx);

	/* Post nothing more to a ring whose accounting is broken. */
	if (eq->eq_rx_fault)
		return;

	slots = if_rxr_get(&eq->eq_rx_ring, eq->eq_rx_ring_size);
	if (slots == 0)
		return;

	while (slots > 0) {
		struct ena_rx_buf *rb;

		/*
		 * The device completes RX descriptors out of order, so
		 * the slot after the last one posted may still be owned
		 * by the device.  Post only req_ids that have come back
		 * through a completion (or were never posted), as the TX
		 * side and the Linux and FreeBSD drivers do.
		 */
		req_id = eq->eq_rx_free_ids[eq->eq_rx_prod];
		rb = &eq->eq_rx_buf[req_id];
		if (rb->erx_mbuf != NULL) {
			/* Free-id accounting is broken; never re-post. */
			eq->eq_rx_fault = 1;
			eq->eq_kst_rx_errors++;
			if (sc->sc_reset_tq != NULL &&
			    task_add(sc->sc_reset_tq, &sc->sc_reset_task)) {
				printf("%s: RX queue %u refill of busy slot "
				    "%u, resetting\n", ENA_DEVNAME(sc),
				    eq->eq_idx, req_id);
			}
			break;
		}

		m = MCLGETL(NULL, M_DONTWAIT, MCLBYTES);
		if (m == NULL) {
			eq->eq_kst_rx_nobufs++;
			break;
		}
		m->m_len = m->m_pkthdr.len = MCLBYTES;

		if (bus_dmamap_load_mbuf(sc->sc_dmat, rb->erx_map, m,
		    BUS_DMA_NOWAIT) != 0) {
			m_freem(m);
			eq->eq_kst_rx_nobufs++;
			break;
		}
		bus_dmamap_sync(sc->sc_dmat, rb->erx_map, 0,
		    rb->erx_map->dm_mapsize, BUS_DMASYNC_PREREAD);

		rb->erx_mbuf = m;
		ebuf.paddr = rb->erx_map->dm_segs[0].ds_addr;
		ebuf.len = rb->erx_map->dm_segs[0].ds_len;

		rc = ena_com_add_single_rx_desc(eq->eq_rx_sq, &ebuf, req_id);
		if (rc != 0) {
			bus_dmamap_unload(sc->sc_dmat, rb->erx_map);
			m_freem(m);
			rb->erx_mbuf = NULL;
			break;
		}

		eq->eq_rx_prod = ENA_RX_RING_IDX_NEXT(eq->eq_rx_prod,
		    eq->eq_rx_ring_size);
		slots--;
	}

	if_rxr_put(&eq->eq_rx_ring, slots);

	/*
	 * Buffers that could not be had are otherwise posted by the next
	 * interrupt of the queue, and there may be none: the device stops
	 * delivering to a ring that is down to a quarter of its size.  Try
	 * again from the timeout, one try a tick, while the interface is up.
	 */
	if (slots > 0 && sc->sc_up && !eq->eq_rx_fault &&
	    !timeout_pending(&eq->eq_rx_refill))
		timeout_add(&eq->eq_rx_refill, 1);

	if (if_rxr_inuse(&eq->eq_rx_ring) == 0)
		return;

	ena_com_write_sq_doorbell(eq->eq_rx_sq);
	eq->eq_kst_rx_doorbells++;
}

void
ena_rx_refill(void *arg)
{
	struct ena_queue *eq = arg;

	mtx_enter(&eq->eq_rx_mtx);
	if (eq->eq_sc->sc_up)
		ena_rx_fill(eq);
	mtx_leave(&eq->eq_rx_mtx);
}

int
ena_rxeof(struct ena_queue *eq)
{
	struct ena_softc *sc = eq->eq_sc;
	struct mbuf_list ml = MBUF_LIST_INITIALIZER();
#ifndef SMALL_KERNEL
	struct mbuf_list mltcp = MBUF_LIST_INITIALIZER();
	struct ifnet *ifp = &sc->sc_arpcom.ac_if;
#endif
	struct ena_com_rx_ctx rx_ctx;
	struct ena_com_rx_buf_info ena_bufs[ENA_PKT_MAX_BUFS];
	struct mbuf *m, *mh, *mt;
	const char *why;
	unsigned int done = 0, val;
	int rc, budget = ENA_RX_CLEANUP_BUDGET;

	/* Faulted: the reset task owns this ring now. */
	if (eq->eq_rx_fault)
		return (0);

	for (;;) {
		uint16_t req_id;
		unsigned int i;

		if (budget-- <= 0)
			break;

		memset(&rx_ctx, 0, sizeof(rx_ctx));
		rx_ctx.ena_bufs = ena_bufs;
		rx_ctx.max_bufs = ENA_PKT_MAX_BUFS;
		mh = mt = NULL;

		/*
		 * On error the HAL has already consumed the completions it
		 * rejected, so their slots can never be reaped or reposted.
		 */
		rc = ena_com_rx_pkt(eq->eq_rx_cq, eq->eq_rx_sq, &rx_ctx);
		if (rc != 0) {
			why = "completion error";
			val = rc;
			goto fault;
		}
		if (rx_ctx.descs == 0)
			break;

		for (i = 0; i < rx_ctx.descs; i++) {
			struct ena_rx_buf *rb;

			req_id = ena_bufs[i].req_id;
			rb = &eq->eq_rx_buf[req_id];
			m = rb->erx_mbuf;

			/*
			 * A completion naming a slot that holds no mbuf.
			 * ena_com_rx_pkt() bounds req_id by the CQ depth, so
			 * the index is in range: this is a stale or duplicated
			 * completion, and reaping it would dereference NULL.
			 */
			if (m == NULL) {
				why = "completion for empty slot";
				val = req_id;
				goto fault;
			}
			/* More than the cluster that was posted can hold. */
			if (ena_bufs[i].len > MCLBYTES) {
				why = "completion with bad length";
				val = ena_bufs[i].len;
				goto fault;
			}
			/*
			 * The device may store a packet some way into its
			 * first buffer; the length counts from there.
			 */
			if (mh == NULL &&
			    rx_ctx.pkt_offset + ena_bufs[i].len > MCLBYTES) {
				why = "completion with bad offset";
				val = rx_ctx.pkt_offset;
				goto fault;
			}
			rb->erx_mbuf = NULL;

			bus_dmamap_sync(sc->sc_dmat, rb->erx_map, 0,
			    rb->erx_map->dm_mapsize, BUS_DMASYNC_POSTREAD);
			bus_dmamap_unload(sc->sc_dmat, rb->erx_map);

			m->m_len = ena_bufs[i].len;

			if (mh == NULL) {
				m->m_data += rx_ctx.pkt_offset;
				mh = mt = m;
				m->m_pkthdr.len = m->m_len;
			} else {
				m->m_flags &= ~M_PKTHDR;
				mt->m_next = m;
				mt = m;
				mh->m_pkthdr.len += m->m_len;
			}

			eq->eq_rx_free_ids[eq->eq_rx_cons] = req_id;
			eq->eq_rx_cons = ENA_RX_RING_IDX_NEXT(eq->eq_rx_cons,
			    eq->eq_rx_ring_size);
			done++;
		}

		/*
		 * RX checksum results.  The L4 result only means something
		 * for an unfragmented TCP or UDP packet the device checked.
		 */
		if (rx_ctx.l3_proto == ENA_ETH_IO_L3_PROTO_IPV4 &&
		    !rx_ctx.l3_csum_err)
			SET(mh->m_pkthdr.csum_flags, M_IPV4_CSUM_IN_OK);
		if (!rx_ctx.frag && rx_ctx.l4_csum_checked &&
		    !rx_ctx.l4_csum_err) {
			if (rx_ctx.l4_proto == ENA_ETH_IO_L4_PROTO_TCP)
				SET(mh->m_pkthdr.csum_flags, M_TCP_CSUM_IN_OK);
			else if (rx_ctx.l4_proto == ENA_ETH_IO_L4_PROTO_UDP)
				SET(mh->m_pkthdr.csum_flags, M_UDP_CSUM_IN_OK);
		}

		eq->eq_kst_rx_packets++;
		eq->eq_kst_rx_bytes += mh->m_pkthdr.len;

#ifndef SMALL_KERNEL
		/*
		 * Feed unfragmented TCP segments to the software LRO
		 * coalescer when enabled; it enqueues onto mltcp itself
		 * (merging or not).  Everything else goes straight to ml.
		 */
		if (ISSET(ifp->if_xflags, IFXF_LRO) &&
		    rx_ctx.l4_proto == ENA_ETH_IO_L4_PROTO_TCP && !rx_ctx.frag)
			tcp_softlro_glue(&mltcp, mh, ifp);
		else
#endif
			ml_enqueue(&ml, mh);
	}

#ifndef SMALL_KERNEL
	if (ifiq_input(eq->eq_ifiq, &mltcp))
		if_rxr_livelocked(&eq->eq_rx_ring);
#endif
	if (ifiq_input(eq->eq_ifiq, &ml))
		if_rxr_livelocked(&eq->eq_rx_ring);

	mtx_enter(&eq->eq_rx_mtx);
	if_rxr_put(&eq->eq_rx_ring, done);
	ena_rx_fill(eq);
	mtx_leave(&eq->eq_rx_mtx);

	return (done);

fault:
	/*
	 * The device broke the completion contract, so the ring's slot
	 * accounting is no longer trustworthy: reset, which is how every
	 * other unrecoverable device fault here is handled.  Printed once
	 * per reset, not per completion, because this runs in the RX
	 * interrupt path.
	 *
	 * Nothing reaped on this pass can be trusted either: the device may
	 * still write into a cluster whose completion it reported, so park
	 * it all on eq_rx_held, stop reaping and refilling this ring, and
	 * leave the rest of the clusters posted until the reset is
	 * acknowledged (ena_queue_free).
	 */
	eq->eq_kst_rx_errors++;
	if (sc->sc_reset_tq != NULL &&
	    task_add(sc->sc_reset_tq, &sc->sc_reset_task)) {
		printf("%s: RX queue %u %s %u, resetting\n", ENA_DEVNAME(sc),
		    eq->eq_idx, why, val);
	}
	mtx_enter(&eq->eq_rx_mtx);
	eq->eq_rx_fault = 1;
	if (mh != NULL)
		ml_enqueue(&eq->eq_rx_held, mh);
#ifndef SMALL_KERNEL
	ml_enlist(&eq->eq_rx_held, &mltcp);
#endif
	ml_enlist(&eq->eq_rx_held, &ml);
	mtx_leave(&eq->eq_rx_mtx);

	return (done);
}

/* ------------------------------------------------------------------------ *
 * TX datapath
 * ------------------------------------------------------------------------ */

/*
 * Build the TX checksum-offload metadata for one packet.  The stack only
 * leaves M_*_CSUM_OUT set when this interface advertised the matching
 * IFCAP (in_proto_cksum_out()/in6_proto_cksum_out()/in_hdr_cksum_out()),
 * the L4 header directly follows the IP header (no IPv4 options, no IPv6
 * extension headers) and the frame is not bridged; in that case the L4
 * pseudo-header checksum has already been seeded into the packet, so the
 * device only completes it ("partial" L4 mode, l4_csum_partial = 1).  The
 * metadata is filled in for every packet, offload or not; when the L4 header
 * cannot be parsed only the L4 offload is left off.
 */
void
ena_tx_csum(struct ena_com_tx_ctx *tx_ctx, struct mbuf *m)
{
	struct ether_extracted ext;
	int csum_flags = m->m_pkthdr.csum_flags;

	/*
	 * The geometry is filled in even with no checksum requested, because a
	 * device that negotiated LLQ with meta caching disabled takes a
	 * metadata descriptor on EVERY packet and reads these fields from it.
	 * Leaving them zero describes a packet with no L3 header at all.
	 */
	ether_extract_headers(m, &ext);

	if (ext.ip4 != NULL) {
		tx_ctx->l3_proto = ENA_ETH_IO_L3_PROTO_IPV4;
		tx_ctx->l3_csum_enable =
		    ISSET(csum_flags, M_IPV4_CSUM_OUT) ? 1 : 0;
		if (ISSET(ext.ip4->ip_off, htons(IP_DF)))
			tx_ctx->df = 1;
	} else if (ext.ip6 != NULL) {
		tx_ctx->l3_proto = ENA_ETH_IO_L3_PROTO_IPV6;
		tx_ctx->df = 1;
	} else {
		/*
		 * Not an IP packet we can describe.  ARP and friends still
		 * need a valid metadata descriptor under LLQ, and the device
		 * reads no L3 fields for an unknown L3 protocol.
		 */
		tx_ctx->l3_proto = ENA_ETH_IO_L3_PROTO_UNKNOWN;
		tx_ctx->l4_proto = ENA_ETH_IO_L4_PROTO_UNKNOWN;
		tx_ctx->ena_meta.l3_hdr_offset = ext.evh != NULL ?
		    ETHER_HDR_LEN + ETHER_VLAN_ENCAP_LEN : ETHER_HDR_LEN;
		tx_ctx->meta_valid = 1;
		return;
	}

	if (ext.tcp != NULL && ISSET(csum_flags, M_TCP_CSUM_OUT)) {
		tx_ctx->l4_proto = ENA_ETH_IO_L4_PROTO_TCP;
		tx_ctx->l4_csum_enable = 1;
		tx_ctx->l4_csum_partial = 1;
	} else if (ext.udp != NULL && ISSET(csum_flags, M_UDP_CSUM_OUT)) {
		tx_ctx->l4_proto = ENA_ETH_IO_L4_PROTO_UDP;
		tx_ctx->l4_csum_enable = 1;
		tx_ctx->l4_csum_partial = 1;
	} else {
		/*
		 * L3-only offload (IPv4 header checksum), or the L4 header was
		 * not parsed: the device still needs the L3 metadata to place
		 * the IPv4 header checksum.
		 */
		tx_ctx->l4_proto = ENA_ETH_IO_L4_PROTO_UNKNOWN;
		tx_ctx->l4_csum_enable = 0;
	}

	tx_ctx->ena_meta.l3_hdr_offset = ext.evh != NULL ?
	    ETHER_HDR_LEN + ETHER_VLAN_ENCAP_LEN : ETHER_HDR_LEN;
	tx_ctx->ena_meta.l3_hdr_len = ext.iphlen;

	/*
	 * The L4 header length, in 32-bit words, is part of the metadata
	 * descriptor the device reads for every packet.  Leaving it zero
	 * describes a transport header of no length, which a device is
	 * entitled to reject.  UDP is fixed at two words; TCP carries its own
	 * length and ether_extract_headers() has already validated it.
	 */
	if (ext.tcp != NULL)
		tx_ctx->ena_meta.l4_hdr_len = ext.tcphlen >> 2;
	else if (ext.udp != NULL)
		tx_ctx->ena_meta.l4_hdr_len = sizeof(*ext.udp) >> 2;

	tx_ctx->meta_valid = 1;
}

/*
 * How many leading bytes LLQ pushes into device memory.  The device is told a
 * fixed header length -- everything up to what the negotiated entry has room
 * for -- rather than a protocol boundary: the reference driver sends
 * min(pkthdr.len, tx_max_header_size) and the device parses the headers out of
 * that itself.  Handing it a shorter, protocol-aligned push makes it drop the
 * packet silently.
 */
unsigned int
ena_tx_push_len(struct ena_queue *eq, struct mbuf *m)
{
	if (eq->eq_tx_push_max == 0)
		return (0);

	return (MIN(eq->eq_tx_push_max, m->m_pkthdr.len));
}

int
ena_encap(struct ena_queue *eq, struct mbuf *m)
{
	struct ena_softc *sc = eq->eq_sc;
	struct ena_com_tx_ctx tx_ctx;
	struct ena_tx_buf *tb;
	bus_dmamap_t map;
	uint16_t req_id;
	int nb_hw_desc, rc, i, push, push_len;

	req_id = eq->eq_tx_free_ids[eq->eq_tx_prod];
	tb = &eq->eq_tx_buf[req_id];
	map = tb->etx_map;

	/*
	 * Copy the pushed bytes into a per-queue buffer rather than pulling
	 * them up in the mbuf: the push is a fixed length that can exceed the
	 * whole packet, which m_pullup(9) cannot satisfy.
	 *
	 * A packet that fits entirely inside the push needs no DMA at all --
	 * the device already has every byte -- so it is not mapped, and
	 * ena_com_prepare_tx() takes it as a packet on the strength of the push
	 * alone.  Anything longer is mapped and the first eq_tx_push_max bytes
	 * are skipped when the descriptor list is built, so the device is not
	 * told to fetch them a second time.
	 */
	push = push_len = ena_tx_push_len(eq, m);
	if (push_len > 0)
		m_copydata(m, 0, push_len, eq->eq_tx_push_buf);

	memset(&tx_ctx, 0, sizeof(tx_ctx));
	tx_ctx.ena_bufs = tb->etx_bufs;
	tx_ctx.req_id = req_id;
	tx_ctx.num_bufs = 0;
	map->dm_nsegs = 0;

	if (push_len > 0 && m->m_pkthdr.len <= push_len) {
		/* Wholly pushed: nothing left to describe. */
	} else {
		rc = bus_dmamap_load_mbuf(sc->sc_dmat, map, m,
		    BUS_DMA_NOWAIT | BUS_DMA_STREAMING);
		if (rc == EFBIG) {
			if (m_defrag(m, M_DONTWAIT) != 0)
				return (ENOBUFS);
			rc = bus_dmamap_load_mbuf(sc->sc_dmat, map, m,
			    BUS_DMA_NOWAIT | BUS_DMA_STREAMING);
		}
		if (rc != 0)
			return (ENOBUFS);

		bus_dmamap_sync(sc->sc_dmat, map, 0, map->dm_mapsize,
		    BUS_DMASYNC_PREWRITE);

		for (i = 0; i < map->dm_nsegs; i++) {
			bus_addr_t addr = map->dm_segs[i].ds_addr;
			bus_size_t len = map->dm_segs[i].ds_len;

			if (push > 0) {
				if (len <= push) {
					push -= len;
					continue;
				}
				addr += push;
				len -= push;
				push = 0;
			}
			tb->etx_bufs[tx_ctx.num_bufs].paddr = addr;
			tb->etx_bufs[tx_ctx.num_bufs].len = len;
			tx_ctx.num_bufs++;
		}
	}

	if (push_len > 0) {
		tx_ctx.push_header = eq->eq_tx_push_buf;
		tx_ctx.header_len = push_len;
	}

	ena_tx_csum(&tx_ctx, m);

	if (!ena_com_sq_have_enough_space(eq->eq_tx_sq,
	    tx_ctx.num_bufs + 1)) {
		if (map->dm_nsegs > 0) {
			bus_dmamap_sync(sc->sc_dmat, map, 0, map->dm_mapsize,
			    BUS_DMASYNC_POSTWRITE);
			bus_dmamap_unload(sc->sc_dmat, map);
		}
		return (ENOBUFS);
	}

	/*
	 * An LLQ device takes only a bounded number of entries between
	 * doorbells and refuses the write once that budget is spent, so ring
	 * early when this packet would exceed it; the write replenishes it.
	 */
	if (ena_com_is_doorbell_needed(eq->eq_tx_sq, &tx_ctx)) {
		ena_com_write_sq_doorbell(eq->eq_tx_sq);
		eq->eq_kst_tx_doorbells++;
	}

	rc = ena_com_prepare_tx(eq->eq_tx_sq, &tx_ctx, &nb_hw_desc);
	if (rc != 0) {
		if (map->dm_nsegs > 0) {
			bus_dmamap_sync(sc->sc_dmat, map, 0, map->dm_mapsize,
			    BUS_DMASYNC_POSTWRITE);
			bus_dmamap_unload(sc->sc_dmat, map);
		}
		return (ENOBUFS);
	}

	tb->etx_mbuf = m;
	tb->etx_nb_hw_desc = nb_hw_desc;
	eq->eq_tx_prod = ENA_TX_RING_IDX_NEXT(eq->eq_tx_prod,
	    eq->eq_tx_ring_size);

	return (0);
}

void
ena_start(struct ifqueue *ifq)
{
	struct ena_queue *eq = ifq->ifq_softc;
	struct mbuf *m;
	int post = 0;

	if (!eq->eq_sc->sc_up) {
		ifq_purge(ifq);
		return;
	}

	for (;;) {
		/*
		 * Under LLQ several descriptors share one ring entry, so the
		 * free-entry count is not a descriptor count; this helper
		 * accounts for the policy.
		 */
		if (!ena_com_sq_have_enough_space(eq->eq_tx_sq,
		    eq->eq_sc->sc_tx_max_bufs + 2)) {
			/*
			 * The ring can be full of packets the device has
			 * completed while the interrupt that reaps them is
			 * late.  Take them here rather than stop the queue.
			 */
			if (ena_txeof(eq) > 0)
				continue;

			/*
			 * A completion the interrupt reaped since then found
			 * the queue running and did not restart it, so look
			 * again once the queue is marked as stopped.  The
			 * barrier, with the one in ena_intr_queue(), makes
			 * one side see what the other has stored.
			 */
			ifq_set_oactive(ifq);
			membar_sync();
			if (!ena_com_sq_have_enough_space(eq->eq_tx_sq,
			    eq->eq_sc->sc_tx_max_bufs + 2))
				break;
			ifq_clr_oactive(ifq);
			continue;
		}

		m = ifq_dequeue(ifq);
		if (m == NULL)
			break;

		if (ena_encap(eq, m) != 0) {
			m_freem(m);
			ifq->ifq_errors++;
			eq->eq_kst_tx_errors++;
			continue;
		}

		eq->eq_kst_tx_packets++;
		eq->eq_kst_tx_bytes += m->m_pkthdr.len;

#if NBPFILTER > 0
		if (ifq->ifq_if->if_bpf != NULL)
			bpf_mtap_ether(ifq->ifq_if->if_bpf, m,
			    BPF_DIRECTION_OUT);
#endif
		post = 1;
	}

	if (post) {
		ena_com_write_sq_doorbell(eq->eq_tx_sq);
		eq->eq_kst_tx_doorbells++;
	}
}

/*
 * Reap TX completions.  The queue's interrupt handler does this, and so
 * does ena_start() when it finds the ring full; eq_tx_mtx keeps the two
 * from reaping at once.
 */
int
ena_txeof(struct ena_queue *eq)
{
	struct ena_softc *sc = eq->eq_sc;
	unsigned int done = 0;
	int budget = ENA_TX_CLEANUP_BUDGET;

	mtx_enter(&eq->eq_tx_mtx);
	for (;;) {
		struct ena_tx_buf *tb;
		uint16_t req_id;
		int rc;

		if (budget-- <= 0)
			break;

		rc = ena_com_tx_comp_req_id_get(eq->eq_tx_cq, &req_id);
		if (rc == ENA_COM_TRY_AGAIN)
			break;

		/*
		 * Only a packet in flight can complete.  Reaping anything
		 * else frees an id twice and acknowledges descriptors that
		 * were never posted, so leave the ring alone and reset.
		 */
		if (rc != 0 || eq->eq_tx_buf[req_id].etx_mbuf == NULL) {
			eq->eq_kst_tx_errors++;
			if (sc->sc_reset_tq != NULL &&
			    task_add(sc->sc_reset_tq, &sc->sc_reset_task)) {
				printf("%s: TX queue %u %s %d, resetting\n",
				    ENA_DEVNAME(sc), eq->eq_idx, rc != 0 ?
				    "completion error" :
				    "completion for empty slot",
				    rc != 0 ? rc : req_id);
			}
			break;
		}

		tb = &eq->eq_tx_buf[req_id];

		if (tb->etx_map->dm_nsegs > 0) {
			bus_dmamap_sync(sc->sc_dmat, tb->etx_map, 0,
			    tb->etx_map->dm_mapsize, BUS_DMASYNC_POSTWRITE);
			bus_dmamap_unload(sc->sc_dmat, tb->etx_map);
		}
		m_freem(tb->etx_mbuf);
		tb->etx_mbuf = NULL;

		eq->eq_tx_free_ids[eq->eq_tx_cons] = req_id;
		eq->eq_tx_cons = ENA_TX_RING_IDX_NEXT(eq->eq_tx_cons,
		    eq->eq_tx_ring_size);

		ena_com_comp_ack(eq->eq_tx_sq, tb->etx_nb_hw_desc);
		done++;
	}

	/* Feed the IO-progress watchdog (ena_tick). */
	eq->eq_tx_completions += done;
	mtx_leave(&eq->eq_tx_mtx);

	return (done);
}

/* ------------------------------------------------------------------------ *
 * interrupts
 * ------------------------------------------------------------------------ */

int
ena_intr_queue(void *arg)
{
	struct ena_queue *eq = arg;
	struct ena_softc *sc = eq->eq_sc;
	struct ena_eth_io_intr_reg intr_reg;
	int rx, tx, pass, work = 0;

	if (!sc->sc_up)
		return (0);

	/*
	 * The device raises the vector for new completions only, so what a
	 * budgeted pass leaves behind has to be reaped before unmasking.
	 */
	for (pass = 0; pass < ENA_CLEANUP_PASSES; pass++) {
		rx = ena_rxeof(eq);
		tx = ena_txeof(eq);
		if (tx > 0) {
			/* Free the ring before reading ena_start()'s mark. */
			membar_sync();
			if (ifq_is_oactive(eq->eq_ifq))
				ifq_restart(eq->eq_ifq);
		}
		work |= rx | tx;
		if (rx < ENA_RX_CLEANUP_BUDGET && tx < ENA_TX_CLEANUP_BUDGET)
			break;
	}

	/*
	 * Rearm the vector on the TX completion queue: each queue has its own
	 * unmask register, and the TX one is what the reference driver writes
	 * from its cleanup pass.  Left masked, the device writes no TX
	 * completion at all -- ena_com_tx_comp_req_id_get() then reports
	 * ENA_COM_TRY_AGAIN forever and nothing is transmitted.
	 *
	 * The intervals keep the device from raising the vector again at
	 * once; work that arrives meanwhile is reaped in one pass.
	 */
	ena_com_update_intr_reg(&intr_reg, sc->sc_rx_intr_delay,
	    sc->sc_tx_intr_delay, true, false);
	ena_com_unmask_intr(eq->eq_tx_cq, &intr_reg);

	return (work != 0);
}

int
ena_intr_admin(void *arg)
{
	struct ena_softc *sc = arg;
	struct ena_com_dev *ena_dev = sc->sc_ena_dev;

	if (!atomic_load_int(&sc->sc_admin_up))
		return (0);
	membar_consumer();

	/*
	 * Under the queue's lock: a command whose wait for this interrupt
	 * timed out, or that is polled for, takes its completion itself.
	 */
	mtx_enter(&ena_dev->admin_queue.q_lock);
	ena_com_admin_q_comp_intr_handler(ena_dev);
	mtx_leave(&ena_dev->admin_queue.q_lock);
	ena_aenq_poll(sc);

	return (1);
}

/* ------------------------------------------------------------------------ *
 * watchdog / keep-alive / reset
 * ------------------------------------------------------------------------ */

void
ena_tick(void *arg)
{
	struct ena_softc *sc = arg;
	struct ena_eth_io_intr_reg intr_reg;
	uint64_t now, timeout;
	unsigned int i;

	if (!sc->sc_up) {
		/* Not running because a recovery failed: try it again. */
		if (sc->sc_recover && sc->sc_reset_tq != NULL)
			task_add(sc->sc_reset_tq, &sc->sc_reset_task);
		return;
	}

	/*
	 * A device taken off the bus raises no event, and it need not have
	 * negotiated keep-alives for their absence to be noticed.
	 */
	if (!ena_dev_present(sc)) {
		printf("%s: device has left the bus\n", ENA_DEVNAME(sc));
		if (sc->sc_reset_tq != NULL)
			task_add(sc->sc_reset_tq, &sc->sc_reset_task);
		return;
	}

	/*
	 * Keep-alive deadline from ena_admin_init; 0 disables it.
	 *
	 * The deadline also passes when it is the kernel that is late.  The
	 * tick can run before an admin interrupt that has been pending for
	 * as long as the tick has been held off, and the keep-alives of all
	 * that time are then still in the event queue.  Take them here: only
	 * a device that has queued none is silent.
	 */
	now = getnsecuptime();
	timeout = sc->sc_keep_alive_ts + sc->sc_keep_alive_timeout;
	if (sc->sc_keep_alive_timeout != 0 && (int64_t)(now - timeout) > 0) {
		ena_aenq_poll(sc);
		timeout = sc->sc_keep_alive_ts + sc->sc_keep_alive_timeout;
	}
	if (sc->sc_keep_alive_timeout != 0 && (int64_t)(now - timeout) > 0) {
		printf("%s: keep-alive watchdog timeout, resetting\n",
		    ENA_DEVNAME(sc));
		if (sc->sc_reset_tq != NULL)
			task_add(sc->sc_reset_tq, &sc->sc_reset_task);
		return;
	}

	/*
	 * An admin command the device did not complete in time leaves the
	 * admin queue marked dead while the datapath runs on; nothing can be
	 * configured or torn down through it until the device is reset.
	 */
	if (!ena_com_get_admin_running_state(sc->sc_ena_dev)) {
		printf("%s: admin queue stopped, resetting\n",
		    ENA_DEVNAME(sc));
		if (sc->sc_reset_tq != NULL)
			task_add(sc->sc_reset_tq, &sc->sc_reset_task);
		return;
	}

	/*
	 * IO-progress watchdog.  The keep-alive above rides the admin vector,
	 * which keeps answering while an IO queue is wedged, so it cannot
	 * see a stalled ring.  Watch
	 * TX completions instead: TX and RX share one IO MSI-X vector, so a
	 * wedged queue stops reaping TX completions while descriptors are
	 * still posted.  RX is not a usable signal here -- an idle RX ring
	 * legitimately reaps nothing, which would false-trip a reset.  Reads
	 * are unlocked like the keep-alive check above; a one-tick skew
	 * against the IO handler is harmless against the multi-tick threshold.
	 *
	 * Nothing reaped is not yet nothing completed: the queue's interrupt
	 * may be held off as the admin interrupt above, for any number of
	 * ticks.  Completions found waiting are reaped here, the queue is
	 * restarted as its interrupt would have, and the vector is rearmed in
	 * case the interrupt is not late but lost.  Only a queue the device
	 * has completed nothing for counts as stalled.
	 */
	for (i = 0; i < sc->sc_nqueues; i++) {
		struct ena_queue *eq = &sc->sc_queues[i];
		int outstanding = (eq->eq_tx_prod != eq->eq_tx_cons);
		int progressed =
		    (eq->eq_tx_completions != eq->eq_tx_stall_last);

		if (outstanding && !progressed && ena_txeof(eq) > 0) {
			membar_sync();
			if (ifq_is_oactive(eq->eq_ifq))
				ifq_restart(eq->eq_ifq);
			ena_com_update_intr_reg(&intr_reg,
			    sc->sc_rx_intr_delay, sc->sc_tx_intr_delay, true,
			    false);
			ena_com_unmask_intr(eq->eq_tx_cq, &intr_reg);
			progressed = 1;
		}

		if (!outstanding || progressed) {
			eq->eq_tx_stall_last = eq->eq_tx_completions;
			eq->eq_tx_stall_ticks = 0;
			continue;
		}

		/* TX in flight but no completion reaped since last tick. */
		if (++eq->eq_tx_stall_ticks >= ENA_TX_STALL_TICKS) {
			printf("%s: TX queue %u stalled for %us, resetting\n",
			    ENA_DEVNAME(sc), i, eq->eq_tx_stall_ticks);
			if (sc->sc_reset_tq != NULL)
				task_add(sc->sc_reset_tq, &sc->sc_reset_task);
			return;
		}
	}

	timeout_add_sec(&sc->sc_tick, 1);
}

/*
 * The device could not be brought up.  Report the link down and have
 * ena_tick() ask for another attempt, further apart each time: an attempt
 * holds the net lock while it waits on the device.
 */
void
ena_recover_later(struct ena_softc *sc, int error)
{
	if (sc->sc_recover == 0 || sc->sc_recover_error != error)
		printf("%s: device recovery failed: %d\n", ENA_DEVNAME(sc),
		    error);
	sc->sc_recover_error = error;
	if (sc->sc_recover <= ENA_RECOVER_MAX_SHIFT)
		sc->sc_recover++;

	ena_link_update(sc);
	timeout_add_sec(&sc->sc_tick, 1 << (sc->sc_recover - 1));
}

void
ena_reset_task(void *arg)
{
	struct ena_softc *sc = arg;
	struct ifnet *ifp = &sc->sc_arpcom.ac_if;
	unsigned int i;
	int error, s;

	NET_LOCK();
	s = splnet();
	if (!sc->sc_detaching && (ISSET(ifp->if_flags, IFF_RUNNING) ||
	    (sc->sc_recover && ISSET(ifp->if_flags, IFF_UP)))) {
		if (ISSET(ifp->if_flags, IFF_RUNNING)) {
			for (i = 0; i < sc->sc_nqueues; i++)
				sc->sc_queues[i].eq_kst_resets++;
		}
		if (!ena_dev_present(sc)) {
			/* Nothing to reset, and nothing writing to memory. */
			ena_quiesce(sc);
			error = ENXIO;
		} else
			error = ena_reset_device(sc);
		if (error != 0)
			ena_recover_later(sc, error);
		else if (ena_init(sc) == 0) {
			/*
			 * Every trigger announces itself with ", resetting";
			 * without this the log cannot tell a recovery that
			 * finished from one still in progress.
			 */
			printf("%s: device reset complete\n", ENA_DEVNAME(sc));
		}
	}
	splx(s);
	NET_UNLOCK();
}

/*
 * A device that has been taken off the bus reads back all ones, and one
 * put back at the same address later arrives unconfigured, with memory
 * decoding off.  Either way its registers time out one by one if asked,
 * so ask the bus instead.
 */
int
ena_dev_present(struct ena_softc *sc)
{
	if (pci_conf_read(sc->sc_pc, sc->sc_tag, PCI_ID_REG) != sc->sc_pci_id)
		return (0);

	return (ISSET(pci_conf_read(sc->sc_pc, sc->sc_tag,
	    PCI_COMMAND_STATUS_REG), PCI_COMMAND_MEM_ENABLE) != 0);
}

/*
 * Take the admin interrupt out of use and reset the device over MMIO, which
 * needs no admin command.  Once the device acknowledges, it owns no host
 * memory any more; until then none of it may be freed.
 */
int
ena_hw_reset(struct ena_softc *sc, enum ena_regs_reset_reason_types reason)
{
	struct ena_com_dev *ena_dev = sc->sc_ena_dev;
	int error;

	atomic_store_int(&sc->sc_admin_up, 0);
	membar_sync();
	ena_com_set_admin_polling_mode(ena_dev, true);
	intr_barrier(sc->sc_admin_ih);
	if (sc->sc_admin_initialized)
		ena_com_set_admin_running_state(ena_dev, false);

	error = ena_com_dev_reset(ena_dev, reason);
	if (error == 0)
		sc->sc_dev_quiesced = 1;

	return (error);
}

int
ena_reset_device(struct ena_softc *sc)
{
	struct ena_com_dev *ena_dev = sc->sc_ena_dev;
	struct ena_com_dev_get_features_ctx feat;
	struct ifnet *ifp = &sc->sc_arpcom.ac_if;
	unsigned int tx_size = sc->sc_tx_ring_size;
	unsigned int rx_size = sc->sc_rx_ring_size;
	int error;

	ena_quiesce(sc);

	/* DESTROY_SQ cannot recover an unresponsive admin queue. */
	error = ena_hw_reset(sc, ENA_REGS_RESET_GENERIC);
	if (error != 0)
		return (error);

	ena_destroy_io_queues(sc);
	if (sc->sc_rss_ready) {
		ena_com_rss_destroy(ena_dev);
		sc->sc_rss_ready = 0;
	}
	ena_com_delete_host_info(ena_dev);
	if (sc->sc_admin_initialized) {
		ena_com_admin_destroy(ena_dev);
		sc->sc_admin_initialized = 0;
	}

	/* Rebuild AQ/ACQ/AENQ and publish host attributes in polling mode. */
	error = ena_admin_init(sc, &feat);
	if (error != 0)
		goto fail;

	/*
	 * It must still be the device that attached, and the existing
	 * ifqueues and advertised capabilities must still fit.  ac_enaddr is
	 * not that device's address once the lladdr has been changed.
	 */
	if (memcmp(feat.dev_attr.mac_addr, sc->sc_dev_enaddr,
	    ETHER_ADDR_LEN) != 0 || feat.dev_attr.max_mtu < ifp->if_mtu ||
	    (feat.offload.tx & sc->sc_tx_offload_cap) !=
	    sc->sc_tx_offload_cap ||
	    ena_calc_max_io_queues(sc, &feat) < sc->sc_nqueues) {
		error = ENXIO;
		goto fail;
	}
	error = ena_calc_io_queue_size(sc, &feat);
	if (error != 0 || sc->sc_tx_ring_size < tx_size ||
	    sc->sc_rx_ring_size < rx_size)
		error = ENXIO;
	sc->sc_tx_ring_size = tx_size;
	sc->sc_rx_ring_size = rx_size;
	if (error != 0)
		goto fail;

	membar_producer();
	atomic_store_int(&sc->sc_admin_up, 1);
	ena_com_admin_aenq_enable(ena_dev);
	ena_com_set_admin_polling_mode(ena_dev, false);
	return (0);

fail:
	/* Retain the new DMA allocations until the next acknowledged reset. */
	if (sc->sc_admin_initialized)
		ena_com_set_admin_running_state(ena_dev, false);
	return (error);
}

#if NKSTAT > 0
/* ------------------------------------------------------------------------ *
 * per-queue statistics (kstat)
 *
 * Each IO queue exports two kstats, "ena-txq" and "ena-rxq", keyed by the
 * queue index.  The counters live in struct ena_queue (eq_kst_*) and are
 * bumped lock-free from the datapath; the read callbacks below copy them out
 * under sc_kstat_mtx, which the kstat framework holds across ks_read and the
 * datapath does not take, so a read can be a step behind.  The counters are
 * monotonic for the life of the device, so the callbacks assign (not
 * accumulate) the live values.
 * ------------------------------------------------------------------------ */

struct ena_txq_kstats {
	struct kstat_kv		tk_packets;
	struct kstat_kv		tk_bytes;
	struct kstat_kv		tk_errors;
	struct kstat_kv		tk_doorbells;
	struct kstat_kv		tk_resets;
};

static const struct ena_txq_kstats ena_txq_kstats_tpl = {
	KSTAT_KV_UNIT_INITIALIZER("packets",
	    KSTAT_KV_T_COUNTER64, KSTAT_KV_U_PACKETS),
	KSTAT_KV_UNIT_INITIALIZER("bytes",
	    KSTAT_KV_T_COUNTER64, KSTAT_KV_U_BYTES),
	KSTAT_KV_UNIT_INITIALIZER("errors",
	    KSTAT_KV_T_COUNTER64, KSTAT_KV_U_PACKETS),
	KSTAT_KV_INITIALIZER("doorbells", KSTAT_KV_T_COUNTER64),
	KSTAT_KV_INITIALIZER("resets", KSTAT_KV_T_COUNTER64),
};

struct ena_rxq_kstats {
	struct kstat_kv		rk_packets;
	struct kstat_kv		rk_bytes;
	struct kstat_kv		rk_errors;
	struct kstat_kv		rk_nobufs;
	struct kstat_kv		rk_doorbells;
};

static const struct ena_rxq_kstats ena_rxq_kstats_tpl = {
	KSTAT_KV_UNIT_INITIALIZER("packets",
	    KSTAT_KV_T_COUNTER64, KSTAT_KV_U_PACKETS),
	KSTAT_KV_UNIT_INITIALIZER("bytes",
	    KSTAT_KV_T_COUNTER64, KSTAT_KV_U_BYTES),
	KSTAT_KV_UNIT_INITIALIZER("errors",
	    KSTAT_KV_T_COUNTER64, KSTAT_KV_U_PACKETS),
	KSTAT_KV_UNIT_INITIALIZER("nobufs",
	    KSTAT_KV_T_COUNTER64, KSTAT_KV_U_PACKETS),
	KSTAT_KV_INITIALIZER("doorbells", KSTAT_KV_T_COUNTER64),
};

int
ena_kstat_tx_read(struct kstat *ks)
{
	struct ena_txq_kstats *tk = ks->ks_data;
	struct ena_queue *eq = ks->ks_softc;

	kstat_kv_u64(&tk->tk_packets) = eq->eq_kst_tx_packets;
	kstat_kv_u64(&tk->tk_bytes) = eq->eq_kst_tx_bytes;
	kstat_kv_u64(&tk->tk_errors) = eq->eq_kst_tx_errors;
	kstat_kv_u64(&tk->tk_doorbells) = eq->eq_kst_tx_doorbells;
	kstat_kv_u64(&tk->tk_resets) = eq->eq_kst_resets;

	getnanouptime(&ks->ks_updated);

	return (0);
}

int
ena_kstat_rx_read(struct kstat *ks)
{
	struct ena_rxq_kstats *rk = ks->ks_data;
	struct ena_queue *eq = ks->ks_softc;

	kstat_kv_u64(&rk->rk_packets) = eq->eq_kst_rx_packets;
	kstat_kv_u64(&rk->rk_bytes) = eq->eq_kst_rx_bytes;
	kstat_kv_u64(&rk->rk_errors) = eq->eq_kst_rx_errors;
	kstat_kv_u64(&rk->rk_nobufs) = eq->eq_kst_rx_nobufs;
	kstat_kv_u64(&rk->rk_doorbells) = eq->eq_kst_rx_doorbells;

	getnanouptime(&ks->ks_updated);

	return (0);
}

void
ena_kstat_attach(struct ena_softc *sc, struct ena_queue *eq)
{
	struct kstat *ks;
	struct ena_txq_kstats *tk;
	struct ena_rxq_kstats *rk;

	ks = kstat_create(ENA_DEVNAME(sc), 0, "ena-txq", eq->eq_idx,
	    KSTAT_T_KV, 0);
	if (ks != NULL) {
		tk = malloc(sizeof(*tk), M_DEVBUF, M_WAITOK|M_ZERO);
		*tk = ena_txq_kstats_tpl;

		kstat_set_mutex(ks, &sc->sc_kstat_mtx);
		ks->ks_softc = eq;
		ks->ks_data = tk;
		ks->ks_datalen = sizeof(*tk);
		ks->ks_read = ena_kstat_tx_read;

		eq->eq_kst_tx = ks;
		kstat_install(ks);
	}

	ks = kstat_create(ENA_DEVNAME(sc), 0, "ena-rxq", eq->eq_idx,
	    KSTAT_T_KV, 0);
	if (ks != NULL) {
		rk = malloc(sizeof(*rk), M_DEVBUF, M_WAITOK|M_ZERO);
		*rk = ena_rxq_kstats_tpl;

		kstat_set_mutex(ks, &sc->sc_kstat_mtx);
		ks->ks_softc = eq;
		ks->ks_data = rk;
		ks->ks_datalen = sizeof(*rk);
		ks->ks_read = ena_kstat_rx_read;

		eq->eq_kst_rx = ks;
		kstat_install(ks);
	}
}

void
ena_kstat_detach(struct ena_queue *eq)
{
	struct kstat *ks;
	void *data;
	size_t datalen;

	/*
	 * kstat_destroy() frees the kstat object itself but not ks_data, so
	 * stash the buffer before destroying and free it afterwards.
	 */
	ks = eq->eq_kst_tx;
	if (ks != NULL) {
		data = ks->ks_data;
		datalen = ks->ks_datalen;
		eq->eq_kst_tx = NULL;
		kstat_destroy(ks);
		free(data, M_DEVBUF, datalen);
	}

	ks = eq->eq_kst_rx;
	if (ks != NULL) {
		data = ks->ks_data;
		datalen = ks->ks_datalen;
		eq->eq_kst_rx = NULL;
		kstat_destroy(ks);
		free(data, M_DEVBUF, datalen);
	}
}
#endif /* NKSTAT > 0 */
