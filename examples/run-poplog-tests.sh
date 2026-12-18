#!/bin/bash
# Post-reboot runner: run as root. Verifies the patched kernel is up, turns on
# CXL mailbox debug prints, runs the CEL check and the Populate/Clear Log test,
# then shows the kernel's view of the background command.
set -u
D=$(dirname "$(readlink -f "$0")")
MEM=${1:-mem0}
# cxl-cel-check comes from the meson build, cxl-poplog-test is built by hand
# next to this script (see its header for the uapi header requirement).
CEL_CHECK="$D/../build/examples/cxl-cel-check"
[ -x "$CEL_CHECK" ] || CEL_CHECK="$D/cxl-cel-check"
LOG="$D/last-run.log"
exec > >(tee "$LOG") 2>&1
chmod 644 "$LOG"
echo "### logging to $LOG"

echo "### kernel"; cat /proc/version
echo "### expected build: #29 or later with 'cxl/mbox: Add Populate Log support'"
echo
echo "### enabling cxl mailbox dynamic debug"
mount | grep -q debugfs || mount -t debugfs none /sys/kernel/debug
echo 'file drivers/cxl/pci.c +p' > /sys/kernel/debug/dynamic_debug/control
echo 'file drivers/cxl/core/mbox.c +p' > /sys/kernel/debug/dynamic_debug/control
dmesg -C 2>/dev/null
echo
echo "### 1. CEL check (libcxlmi, raw path)"
"$CEL_CHECK" -d "$MEM"
echo
echo "### 2. Populate/Clear Log via native uapi ids"
"$D/cxl-poplog-test" -d "$MEM" -x -t 120
RC=$?
echo
echo "### 3. kernel log during the test"
dmesg | grep -i 'cxl_pci\|cxl_core' | grep -v 'Doorbell wait\|Send IOCTL\|Query IOCTL' | sed 's/cxl_pci 0000:0b:00.0: //' | cut -c1-160
echo
echo "### test exit: $RC"
exit $RC
