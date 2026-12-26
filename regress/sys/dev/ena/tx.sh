#!/bin/sh
# Compile the driver's transmit and completion paths against a ring model.
set -eu
src=${1:-../../../../sys/dev/pci/if_ena.c}
plat=$(dirname -- "$src")/ena-com/ena_plat.h
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/ena-tx.XXXXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
awk '
/^ena_(queue_alloc|encap|start|txeof|intr_queue)\(/ { print type; copy = 1 }
copy { print }
copy && /^}/ { copy = 0 }
{ type = $0 }
' "$src" > "$work/driver.c"
# The copy of an LLQ entry into the device's window, and anything it uses.
awk '
/^ena_llq_[a-z_]*\(/ { print type; copy = 1 }
copy { print }
copy && /^}/ { copy = 0 }
/^#define ENA_MEMCPY_TO_DEVICE_64\(/ { def = 1 }
def { print }
def && !/\\$/ { def = 0 }
{ type = $0 }
' "$plat" > "$work/plat.h"
${CC:-cc} -std=c99 -Wall -Wextra -Werror -I"$work" \
    "$here/tx.c" -o "$work/tx"
"$work/tx"
