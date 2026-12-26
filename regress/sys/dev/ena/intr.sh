#!/bin/sh
# Compile the driver's interrupt setup against a platform short of vectors.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
src=${1:-$here/../../../../sys/dev/pci/if_ena.c}
work=$(mktemp -d "${TMPDIR:-/tmp}/ena-intr.XXXXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
awk '
/^ena_setup_interrupts\(struct ena_softc \*sc,/ { print "int"; copy = 1 }
/^ena_free_queues\(struct ena_softc \*sc, int n\)/ { print "void"; copy = 1 }
copy { print }
copy && /^}/ { copy = 0 }
' "$src" > "$work/driver.c"
${CC:-cc} -std=c99 -Wall -Wextra -Werror -Wno-sign-compare -I"$work" \
    "$here/intr.c" -o "$work/intr"
"$work/intr"
