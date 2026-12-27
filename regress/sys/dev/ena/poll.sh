#!/bin/sh
# Run the HAL's poll deadlines and its wait for the admin interrupt the way
# they run during autoconfiguration and on a kernel that is late.
set -eu
src=${1:-../../../../sys/dev/pci/if_ena.c}
plat=$(dirname -- "$src")/ena-com/ena_plat.h
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/ena-poll.XXXXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
awk '
/^uint64_t ena_delayed_nsec;/ { print }
/^ena_sleep_us\(unsigned int us\)/ { print "void"; copy = 1 }
/^ena_poll_nsec\(void\)/ { print "uint64_t"; copy = 1 }
/^ena_wait_event\(const volatile void \*ident,/ { print "void"; copy = 1 }
copy { print }
copy && /^}/ { copy = 0 }
' "$src" > "$work/driver.c"
awk '
/^#define ENA_(GET_SYSTEM_TIMEOUT|TIME_EXPIRE)\(/ { copy = 1 }
/^#define ENA_WAIT_EVENT_(WAIT|SIGNAL)\(/ { copy = 1 }
/^#define ena_wait_event_t[[:space:]]/ { copy = 1 }
copy { print }
copy && !/\\$/ { copy = 0 }
' "$plat" > "$work/plat.h"
${CC:-cc} -std=c99 -Wall -Wextra -Werror -I"$work" \
    "$here/poll.c" -o "$work/poll"
"$work/poll"
