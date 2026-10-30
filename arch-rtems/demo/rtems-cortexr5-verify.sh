#!/usr/bin/env bash
#
# rtems-cortexr5-verify.sh - Verify the Cortex-R5 no-net EPP demo QEMU output.
#
# The no-network ion.exe boots once and runs two things in sequence:
#   1. an EPP loopback round trip (end-to-end: a bundle is sent, forwarded out
#      the statically-linked EPP duct, looped back, and delivered)
#   2. a one-way egress benchmark that bit-buckets each bundle at the provider
#      (data leaves the node; no local receiver)
#
# This checks either or both from the captured console log.  The clean-shutdown
# grade runs with --check=all and --check=bench (a clean stop follows the bench,
# the last workload); --check=e2e omits it.
#
# Usage:
#   rtems-cortexr5-verify.sh --qemu-output=<file> [--report-output=<file>]
#                            [--check=all|e2e|bench]
#
# Exit codes:
#   0 - all requested checks passed
#   1 - a check failed, or the input file is missing
#
# Bench grading is completeness-only: a run passes when every [tput] line sent
# all of its bundles (sent N/N).  The measured Mbps are recorded, not gated --
# the host is shared and the R5 is emulated, so absolute rates are noisy.

set -euo pipefail

QEMU_OUTPUT=""
REPORT_OUTPUT=""
CHECK="all"

for arg in "$@"; do
    case $arg in
        --qemu-output=*)   QEMU_OUTPUT="${arg#*=}" ;;
        --report-output=*)  REPORT_OUTPUT="${arg#*=}" ;;
        --check=*)          CHECK="${arg#*=}" ;;
        *) echo "Unknown argument: $arg" >&2; exit 1 ;;
    esac
done

if [ -z "$QEMU_OUTPUT" ]; then
    echo "Usage: $0 --qemu-output=<file> [--report-output=<file>] [--check=all|e2e|bench]" >&2
    exit 1
fi
if [ ! -f "$QEMU_OUTPUT" ]; then
    echo "Error: QEMU output file not found: $QEMU_OUTPUT" >&2
    exit 1
fi
case "$CHECK" in
    all|e2e|bench) ;;
    *) echo "Error: --check must be all, e2e, or bench" >&2; exit 1 ;;
esac

REPORT_TMP="$(mktemp)"
trap 'rm -f "$REPORT_TMP"' EXIT
FAILED=false

emit() { echo "$1"; echo "$1" >> "$REPORT_TMP"; }

# require <needle> <pass-text> <fail-text>
require() {
    if grep -qF "$1" "$QEMU_OUTPUT"; then
        emit "[PASS] $2"
    else
        emit "[FAIL] $3"
        FAILED=true
    fi
}

{
    echo "RTEMS Cortex-R5 no-net EPP demo -- verification report"
    echo "====================================================="
    echo "Date:   $(date)"
    echo "Source: $QEMU_OUTPUT"
    echo "Check:  $CHECK"
    echo ""
} > "$REPORT_TMP"

# The image under test must be the no-net build for either check to mean
# anything.
require "NO_NET build: IP convergence layers excluded; bundles move over EPP." \
    "No-network EPP build confirmed" \
    "Not a no-network EPP build (NO_NET banner missing)"

if [ "$CHECK" = "all" ] || [ "$CHECK" = "e2e" ]; then
    emit ""
    emit "-- End-to-end: EPP loopback round trip --"
    require "Starting EPP loopback test." \
        "EPP loopback test started" "EPP loopback test did not start"
    require "ION event: Payload delivered." \
        "Bundle payload delivered end-to-end" "Bundle payload was not delivered"
    require "EPP loopback test ended." \
        "EPP loopback test completed" "EPP loopback test did not complete"
fi

if [ "$CHECK" = "all" ] || [ "$CHECK" = "bench" ]; then
    emit ""
    emit "-- One-way egress bench: bit-bucket provider --"
    require "=== EPP egress throughput test (bit-bucket provider) ===" \
        "EPP egress bench ran" "EPP egress bench did not run"
    require "=== SPP egress throughput test (bit-bucket provider) ===" \
        "SPP egress bench ran" "SPP egress bench did not run"
    require "=== throughput test ended ===" \
        "Egress bench completed" "Egress bench did not complete"

    epp_lines=$(grep -cE '^\[tput\] EPP ' "$QEMU_OUTPUT" || true)
    spp_lines=$(grep -cE '^\[tput\] SPP ' "$QEMU_OUTPUT" || true)
    if [ "$epp_lines" -ge 1 ]; then
        emit "[PASS] EPP egress runs reported ($epp_lines)"
    else
        emit "[FAIL] No EPP egress runs reported"
        FAILED=true
    fi
    if [ "$spp_lines" -ge 1 ]; then
        emit "[PASS] SPP egress runs reported ($spp_lines)"
    else
        emit "[FAIL] No SPP egress runs reported"
        FAILED=true
    fi

    # Completeness gate: every run must have sent all of its bundles.
    short=0
    while IFS= read -r line; do
        if [[ "$line" =~ sent\ ([0-9]+)/([0-9]+) ]]; then
            got="${BASH_REMATCH[1]}"; want="${BASH_REMATCH[2]}"
            if [ "$got" -ne "$want" ]; then
                emit "        short send: $line"
                short=1
            fi
        fi
    done < <(grep -E '^\[tput\] ' "$QEMU_OUTPUT" || true)
    if [ "$short" -eq 0 ]; then
        emit "[PASS] All egress runs sent every bundle (no short sends)"
    else
        emit "[FAIL] One or more egress runs short-sent bundles"
        FAILED=true
    fi

    # Record-only: surface the measured rates without gating on them.
    emit ""
    emit "Measured egress (record-only, not gated):"
    while IFS= read -r line; do
        emit "    $line"
    done < <(grep -E '^\[tput\] ' "$QEMU_OUTPUT" || true)
fi

if [ "$CHECK" = "all" ] || [ "$CHECK" = "bench" ]; then
    emit ""
    emit "-- Clean shutdown --"
    require "ION stopped successfully." \
        "ION shut down cleanly" "ION did not report a clean shutdown"
fi

emit ""
emit "====================================================="
if [ "$FAILED" = "true" ]; then
    emit "OVERALL RESULT: FAILED"
else
    emit "OVERALL RESULT: PASSED"
fi

if [ -n "$REPORT_OUTPUT" ]; then
    cp "$REPORT_TMP" "$REPORT_OUTPUT"
fi

[ "$FAILED" = "true" ] && exit 1
exit 0
