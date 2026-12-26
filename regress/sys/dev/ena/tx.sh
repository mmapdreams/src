#!/bin/sh
# Compile the driver's transmit and completion paths against a ring model.
set -eu
src=${1:-../../../../sys/dev/pci/if_ena.c}
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/ena-tx.XXXXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
awk '
/^ena_(queue_alloc|encap|start|txeof|intr_queue)\(/ { print type; copy = 1 }
copy { print }
copy && /^}/ { copy = 0 }
{ type = $0 }
' "$src" > "$work/driver.c"
${CC:-cc} -std=c99 -Wall -Wextra -Werror -I"$work" \
    "$here/tx.c" -o "$work/tx"
"$work/tx"
