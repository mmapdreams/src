#!/bin/sh
# Compile the driver's reading of the device limits against a model device.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
pci=$here/../../../../sys/dev/pci
src=${1:-$pci/if_ena.c}
work=$(mktemp -d "${TMPDIR:-/tmp}/ena-config.XXXXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
awk '
/^ena_calc_max_io_queues\(struct ena_softc \*sc,/ {
	print "unsigned int"; copy = 1
}
/^ena_calc_io_queue_size\(struct ena_softc \*sc,/ { print "int"; copy = 1 }
/^ena_setup_ifp\(struct ena_softc \*sc, uint8_t \*mac\)/ {
	print "void"; copy = 1
}
/^ena_ioctl\(struct ifnet \*ifp, u_long cmd, caddr_t data\)/ {
	print "int"; copy = 1
}
/^ena_init\(struct ena_softc \*sc\)/ { print "int"; copy = 1 }
copy { print }
copy && /^}/ { copy = 0 }
' "$src" > "$work/driver.c"
# The driver's own limits and the feature answers it reads them from.
limits='DEFAULT_[TR]X_DESC|MIN_RING_SIZE|PKT_MAX_BUFS|MAX_NUM_IO_QUEUES'
limits="$limits|RX_RING_LWM|MIN_MTU"
{
	cat "$pci/if_enavar.h" "$pci/ena-com/ena_com.h" |
	    grep -E "^#define[[:space:]]+ENA_($limits)[[:space:]]"
	awk '/^struct ena_com_dev_get_features_ctx \{/,/^};/' \
	    "$pci/ena-com/ena_com.h"
} > "$work/driver.h"
${CC:-cc} -std=c99 -Wall -Wextra -Werror -I"$work" \
    -I"$pci/ena-com/ena_defs" "$here/config.c" -o "$work/config"
"$work/config"
