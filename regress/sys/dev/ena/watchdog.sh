#!/bin/sh
# Compile the driver's negotiation, event handling and watchdog against a
# fake-time model.
set -eu
src=${1:-../../../../sys/dev/pci/if_ena.c}
com=$(dirname -- "$src")/ena-com
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/ena-watchdog.XXXXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
awk '
/^ena_aenq_keep_alive\(void \*data,/ { print "void"; copy = 1 }
/^ena_aenq_poll\(struct ena_softc \*sc\)/ { print "void"; copy = 1 }
/^ena_admin_init\(struct ena_softc \*sc,/ { print "int"; copy = 1 }
/^ena_intr_admin\(void \*arg\)/ { print "int"; copy = 1 }
/^ena_tick\(void \*arg\)/ { print "void"; copy = 1 }
copy { print }
copy && /^}/ { copy = 0 }
' "$src" > "$work/driver.c"
# The HAL's admin queue and the code that issues a command, waits for its
# completion and takes it.
awk '
/^struct ena_com_(admin_cq|admin_sq|stats_admin|admin_queue) \{/,/^};/
' "$com/ena_com.h" > "$work/hal.h"
fns='comp_ctxt_release|get_comp_ctxt|__ena_com_submit_admin_cmd'
fns="$fns|ena_com_submit_admin_cmd|ena_com_handle_single_admin_completion"
fns="$fns|ena_com_handle_admin_completion|ena_com_comp_status_to_errno"
fns="$fns|ena_delay_exponential_backoff_us"
fns="$fns|ena_com_wait_and_process_admin_cq_polling"
fns="$fns|ena_com_wait_and_process_admin_cq_interrupts"
fns="$fns|ena_com_wait_and_process_admin_cq|ena_com_execute_admin_command"
fns="$fns|ena_com_admin_q_comp_intr_handler"
fns="$fns|ena_com_get_admin_running_state|ena_com_set_admin_running_state"
fns="$fns|ena_com_set_admin_polling_mode"
fns="$fns|ena_com_set_admin_auto_polling_mode"
awk -v fns="$fns" '
/^#define ENA_(MIN|MAX)_ADMIN_POLL_US / ||
/^#define ENA_MAX_BACKOFF_DELAY_EXP / ||
/^#define ENA_REGS_ADMIN_INTR_MASK / { print }
/^enum ena_cmd_status \{/,/^};/
/^struct ena_comp_ctx \{/,/^};/
$0 ~ "^(static )?[a-z_0-9 ]+[ *](" fns ")\\(" { copy = 1 }
copy { print }
copy && /^}/ { copy = 0 }
' "$com/ena_com.c" > "$work/hal.c"
${CC:-cc} -std=c99 -Wall -Wextra -Werror -I"$work" \
    -I"$com/ena_defs" "$here/watchdog.c" -o "$work/watchdog"
"$work/watchdog"
