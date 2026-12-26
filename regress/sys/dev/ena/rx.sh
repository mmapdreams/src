#!/bin/sh
# Compile the driver's RX completion path against a scripted HAL model.
set -eu
src=${1:-../../../../sys/dev/pci/if_ena.c}
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/ena-rx.XXXXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
awk '
/^ena_rxeof\(struct ena_queue \*eq\)/ { print "int"; copy = 1 }
copy { print }
copy && /^}/ { copy = 0 }
' "$src" > "$work/driver.c"
${CC:-cc} -std=c99 -Wall -Wextra -Werror -I"$work" \
    "$here/rx.c" -o "$work/rx"
"$work/rx"
