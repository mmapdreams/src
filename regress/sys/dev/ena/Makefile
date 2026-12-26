# $OpenBSD$

REGRESS_TARGETS= reset watchdog poll config tx rx intr

reset:
	sh ${.CURDIR}/reset.sh ${.CURDIR}/../../../../sys/dev/pci/if_ena.c

watchdog:
	sh ${.CURDIR}/watchdog.sh ${.CURDIR}/../../../../sys/dev/pci/if_ena.c

poll:
	sh ${.CURDIR}/poll.sh ${.CURDIR}/../../../../sys/dev/pci/if_ena.c

config:
	sh ${.CURDIR}/config.sh ${.CURDIR}/../../../../sys/dev/pci/if_ena.c

tx:
	sh ${.CURDIR}/tx.sh ${.CURDIR}/../../../../sys/dev/pci/if_ena.c

rx:
	sh ${.CURDIR}/rx.sh ${.CURDIR}/../../../../sys/dev/pci/if_ena.c

intr:
	sh ${.CURDIR}/intr.sh ${.CURDIR}/../../../../sys/dev/pci/if_ena.c

.include <bsd.regress.mk>
