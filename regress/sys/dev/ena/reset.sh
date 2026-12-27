#!/bin/sh
# Compile the driver's stop and recovery paths against a model device.
set -eu
src=${1:-../../../../sys/dev/pci/if_ena.c}
hal=$(dirname -- "$src")/ena-com/ena_com.c
testdir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/ena-reset.XXXXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
awk '
/^ena_init\(struct ena_softc \*sc\)/ { print "int"; copy = 1 }
/^ena_stop\(struct ena_softc \*sc\)/ { print "void"; copy = 1 }
/^ena_destroy_io_queues\(struct ena_softc \*sc\)/ { print "void"; copy = 1 }
/^ena_hw_reset\(struct ena_softc \*sc,/ { print "int"; copy = 1 }
/^ena_dev_present\(struct ena_softc \*sc\)/ { print "int"; copy = 1 }
/^ena_reset_task\(void \*arg\)/ { print "void"; copy = 1 }
/^ena_reset_device\(struct ena_softc \*sc\)/ { print "int"; copy = 1 }
/^ena_aenq_poll\(struct ena_softc \*sc\)/ { print "void"; copy = 1 }
/^ena_intr_admin\(void \*arg\)/ { print "int"; copy = 1 }
/^ena_link_update\(struct ena_softc \*sc\)/ { print "void"; copy = 1 }
/^ena_link_task\(void \*arg\)/ { print "void"; copy = 1 }
/^ena_media_status\(struct ifnet \*ifp,/ { print "void"; copy = 1 }
/^ena_recover_later\(struct ena_softc \*sc, int error\)/ { print "void"; copy = 1 }
/^ena_tick\(void \*arg\)/ { print "void"; copy = 1 }
/^ena_ioctl\(struct ifnet \*ifp,/ { print "int"; copy = 1 }
/^ena_detach\(struct device \*self, int flags\)/ { print "int"; copy = 1 }
copy { print }
copy && /^}/ { copy = 0 }
' "$src" > "$work/driver.c"
awk '
/^int ena_com_destroy_io_queue\(struct ena_com_dev \*ena_dev, u16 qid\)/ ||
/^void ena_com_free_io_queue\(struct ena_com_dev \*ena_dev, u16 qid\)/ {
	copy = 1
}
copy { print }
copy && /^}/ { copy = 0 }
' "$hal" > "$work/hal.c"
${CC:-cc} -std=c99 -Wall -Wextra -Werror -I"$work" \
    "$testdir/reset.c" -o "$work/reset"
"$work/reset"
