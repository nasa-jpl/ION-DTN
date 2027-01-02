#!/bin/sh
set -eu
build=${1:?absolute ION build directory required}
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
src=$(CDPATH= cd -- "$here/../.." && pwd)
work=$(mktemp -d)
export ION_NODE_LIST_DIR="$work/nodes" PATH="$build:$PATH"
mkdir "$ION_NODE_LIST_DIR"
cd "$work"
cleanup()
{
    if [ -f ion.log ]; then
        bpadmin stop.bprc >/dev/null 2>&1 || true
        ionadmin stop.ionrc >/dev/null 2>&1 || true
        ionexit >/dev/null 2>&1 || true
    fi
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 1' INT TERM
cp "$here"/cgr-boundary/node.* "$here"/cgr-boundary/stop.* .
cc -std=c18 -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -DAMP_VERSION=8 -DBUILD_BPv7 -include "$build/config.h" \
    -I"$build" -I"$src/ici/include" -I"$src/bpv7/include" \
    -I"$src/bpv7/library" -I"$src/bpv7/udp" -I"$src/ltp/include" \
    -I"$src/nm" -I"$src/nm/agent" -I"$src/nm/shared/adm" \
    -I"$src/nm/contrib/QCBOR/inc" -I"$src/ici/crypto" \
    "$here/runtime-api.c" "$src/nm/agent/adm_ion_admin_impl.c" \
    -L"$build/.libs" -Wl,-rpath,"$build/.libs" -ludpcla -lbp -lici -lm -lpthread -o runtime-api
export LD_LIBRARY_PATH="$build/.libs"
printf subsec-probe > payload
cat >>node.ionrc <<'PLAN'
a range +0 +300 1 2 0.006
a contact +0 +250.750 1 2 1000000
a contact 0 0 1 5 0
a contact 0 0 5 1 0
a contact +180.125 +250.750 1 5 1000000
a contact +180.125 +250.750 5 1 1000000
PLAN
ionadmin node.ionrc
bpadmin node.bprc
./runtime-api || { tail -30 ion.log; exit 1; }
echo "PASS: range API, repeated UDP forwarding, discovery and clock control"
