#!/usr/bin/env bash
# Smoke test for the iPhone 5s (A7) bring-up skeleton.
# Usage: tests/a7/smoke.sh <path-to-qemu-system-aarch64> [rom] [logfile]
#
# Runs a 28-byte hand-assembled program as the "SecureROM". It touches two
# unmodelled hardware addresses and reads two CPU ID registers, then spins.
# We check that the machine and CPU exist, that the catch-all logger saw the
# accesses with the right PC, and that the CPU ID registers read as expected.
set -u
QEMU=${1:?usage: smoke.sh <qemu-system-aarch64> [rom] [log]}
ROM=${2:-$(dirname "$0")/a7-test-rom.bin}
LOG=${3:-a7-smoke.log}
fail=0
check() { # description, pattern
    if grep -Eq "$2" "$LOG"; then echo "PASS  $1"; else echo "FAIL  $1  (wanted: $2)"; fail=1; fi
}

"$QEMU" -M help | grep -q "iPhone-5s" && echo "PASS  machine iPhone-5s is registered" \
    || { echo "FAIL  machine iPhone-5s is not registered"; exit 1; }
"$QEMU" -cpu help | grep -q "apple-cyclone" && echo "PASS  cpu apple-cyclone is registered" \
    || { echo "FAIL  cpu apple-cyclone is not registered"; exit 1; }

rm -f "$LOG"
# The test program loops forever, so a timeout (exit 124) is the normal end.
timeout 5 "$QEMU" -M "iPhone-5s,bootrom=$ROM" -display none -monitor none \
    -serial none -d unimp,cpu -D "$LOG"
rc=$?
if [ "$rc" -ne 124 ] && [ "$rc" -ne 0 ]; then
    echo "FAIL  emulator exited early with status $rc"; tail -5 "$LOG" 2>/dev/null; exit 1
fi

check "write to 0x200000000 logged at PC 0x100000008" \
      'A7 unimplemented write 0x200000000 = 0x1234 size 4 PC=0x100000008'
check "read from 0x200000004 logged at PC 0x10000000c" \
      'A7 unimplemented read +0x200000004 = 0x0 size 4 PC=0x10000000c'
check "MIDR_EL1 reads the placeholder 0x611f0010" 'X04=00000000611f0010'
check "ID_AA64MMFR0_EL1 advertises 16K granules (TGRAN16=1)" 'X06=0000000000101124'

[ "$fail" -eq 0 ] && echo "ALL PASSED" || echo "SOME CHECKS FAILED"
exit "$fail"
