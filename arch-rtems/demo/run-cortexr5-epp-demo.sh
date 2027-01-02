#!/usr/bin/env bash
#
# run-cortexr5-epp-demo.sh - Build and run the Cortex-R5 no-net EPP demo.
#
# Builds the network-free ion.exe for the ZynqMP RPU (Cortex-R5F) inside the
# RTEMS toolchain container, boots it on the first R5 core under Xilinx QEMU,
# and captures the console log.  The single boot runs an EPP loopback round trip
# (end-to-end) and then a one-way egress benchmark that bit-buckets each bundle
# at the provider (data leaves the node).  With verification enabled (default)
# it then grades the log.
#
# The same script is the human-facing demo and the body of the karuna CI job.
#
# Prerequisites (this host, "karuna"):
#   - podman (rootless) or docker
#   - the toolchain image (default localhost/rtems-6.1-dev-cortexr5), which
#     bundles the arm-rtems6 toolchain, the RPU BSP, Xilinx QEMU and the Xilinx
#     device trees.  It is built from the scaffold kept outside this tree at
#     ~/ION-dev-issue/rtems6.1/RTEMS61-dev-cortexr5/ (see its QUICKSTART.md);
#     the toolchain is deliberately not committed to the ION repo.
#
# Usage:
#   run-cortexr5-epp-demo.sh [--out=<dir>] [--no-build] [--no-verify]
#                            [--timeout=<seconds>]
#
# Environment overrides:
#   IMAGE             container image (default localhost/rtems-6.1-dev-cortexr5)
#   CONTAINER_ENGINE  podman (default) or docker
#   QEMU_TIMEOUT      QEMU safety cap in seconds (default 1200)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

IMAGE="${IMAGE:-localhost/rtems-6.1-dev-cortexr5}"
CONTAINER_ENGINE="${CONTAINER_ENGINE:-podman}"
QEMU_TIMEOUT="${QEMU_TIMEOUT:-1200}"
OUTDIR="$SCRIPT_DIR/output"
DO_BUILD=1
DO_VERIFY=1

for arg in "$@"; do
    case $arg in
        --out=*)      OUTDIR="${arg#*=}" ;;
        --no-build)   DO_BUILD=0 ;;
        --no-verify)  DO_VERIFY=0 ;;
        --timeout=*)  QEMU_TIMEOUT="${arg#*=}" ;;
        *) echo "Unknown argument: $arg" >&2; exit 1 ;;
    esac
done

# The timeout is spliced into the container command below and drives `timeout`,
# which exits 125 on a non-numeric value; require a positive integer.
case $QEMU_TIMEOUT in
    '' | *[!0-9]*)
        echo "Error: timeout must be a positive integer (got '$QEMU_TIMEOUT')." >&2
        exit 1 ;;
esac
if [ "$QEMU_TIMEOUT" -le 0 ]; then
    echo "Error: timeout must be greater than zero." >&2
    exit 1
fi

mkdir -p "$OUTDIR"
BUILD_LOG="$OUTDIR/build-output.txt"
QEMU_LOG="$OUTDIR/qemu-output.txt"
BSP="arm/zynqmp_rpu_lock_step"
ION_EXE="build/arm-rtems6-zynqmp_rpu_lock_step/ion.exe"

# Rootless podman maps the host uid into the container with --userns=keep-id so
# the bind-mounted workspace stays writable as the non-root build user; docker
# (rootful, 1:1) does not take that flag.
engine_args=(--rm -v "$REPO_ROOT:/workspace:Z" -e HOME=/home/rtems)
if [ "$CONTAINER_ENGINE" = "podman" ]; then
    engine_args+=(--userns=keep-id --user "$(id -u):$(id -g)")
else
    engine_args+=(--user "$(id -u):$(id -g)")
fi

if ! "$CONTAINER_ENGINE" image exists "$IMAGE" 2>/dev/null \
        && ! "$CONTAINER_ENGINE" image inspect "$IMAGE" >/dev/null 2>&1; then
    cat >&2 <<EOF
Error: container image '$IMAGE' not found for $CONTAINER_ENGINE.

Build it from the scaffold kept outside this repo:
  ~/ION-dev-issue/rtems6.1/RTEMS61-dev-cortexr5/  (see QUICKSTART.md)
The arm-rtems6 toolchain + Xilinx QEMU are intentionally not committed to ION.
EOF
    exit 1
fi

echo "== Cortex-R5 no-net EPP demo =="
echo "  repo:    $REPO_ROOT"
echo "  image:   $IMAGE ($CONTAINER_ENGINE)"
echo "  output:  $OUTDIR"
echo

if [ "$DO_BUILD" -eq 1 ]; then
    echo "-- Building the no-net ion.exe for $BSP --"
    # --no-net must be passed at configure time; it is a per-BSP variant option.
    "$CONTAINER_ENGINE" run "${engine_args[@]}" \
        -w /workspace/arch-rtems \
        -e XLNX_QEMU_PREFIX=/opt/xilinx-qemu \
        -e XLNX_DTB_PREFIX=/opt/qemu-devicetrees \
        "$IMAGE" bash -lc \
        "./waf configure --rtems=/opt/rtems/6 --rtems-bsp=$BSP --no-net --rtems-qemu && ./waf build" \
        2>&1 | tee "$BUILD_LOG"
    echo
fi

if [ ! -f "$REPO_ROOT/arch-rtems/$ION_EXE" ]; then
    echo "Error: $ION_EXE not found; build did not produce the image." >&2
    exit 1
fi

echo "-- Booting ion.exe on the first R5 core under Xilinx QEMU --"
# The test exits(0) when done, so QEMU exits on its own; the timeout is only a
# safety cap (exit 124 means it hung).  UART0 is the RPU console, so
# -serial mon:stdio must come first.
set +e
"$CONTAINER_ENGINE" run "${engine_args[@]}" \
    -w /workspace/arch-rtems \
    -e XLNX_QEMU_PREFIX=/opt/xilinx-qemu \
    -e XLNX_DTB_PREFIX=/opt/qemu-devicetrees \
    "$IMAGE" bash -lc "
        timeout $QEMU_TIMEOUT \"\$XLNX_QEMU_PREFIX/bin/qemu-system-aarch64\" \
            -no-reboot -nographic -M arm-generic-fdt \
            -serial mon:stdio -serial null \
            -device loader,file=$ION_EXE,cpu-num=4 \
            -device loader,addr=0xff5e023c,data=0x80088fde,data-len=4 \
            -device loader,addr=0xff9a0000,data=0x80000218,data-len=4 \
            -hw-dtb \"\$XLNX_DTB_PREFIX/LATEST/SINGLE_ARCH/board-zynqmp-zcu102.dtb\" \
            -m 4096 -display none < /dev/null" \
    2>&1 | tee "$QEMU_LOG"
QEMU_RC=${PIPESTATUS[0]}
set -e
echo "$QEMU_RC" > "$OUTDIR/qemu-exit-code.txt"
echo
if [ "$QEMU_RC" -eq 124 ]; then
    echo "WARNING: QEMU hit the ${QEMU_TIMEOUT}s safety cap (did not exit on its own)." >&2
fi

if [ "$DO_VERIFY" -eq 0 ]; then
    echo "Skipping verification (--no-verify); log at $QEMU_LOG"
    # Propagate QEMU's exit code so a hung run (124 from the safety cap) or a
    # crash fails this step instead of being masked as success.
    exit "$QEMU_RC"
fi

# A crashed or hung QEMU run is not gradeable: the log may still hold PASS
# markers from before the failure.  Fail now rather than let verification report
# success on a run that did not exit on its own.
if [ "$QEMU_RC" -ne 0 ]; then
    echo "Run failed: QEMU exit code $QEMU_RC (did not exit on its own); see $QEMU_LOG." >&2
    exit "$QEMU_RC"
fi

echo "-- Verifying --"
"$SCRIPT_DIR/rtems-cortexr5-verify.sh" \
    --qemu-output="$QEMU_LOG" \
    --report-output="$OUTDIR/verification-report.txt" \
    --check=all
