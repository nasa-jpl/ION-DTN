# Cortex-R5 no-net EPP demo

Builds the network-free ION image for one Cortex-R5F of the ZynqMP RPU under
RTEMS 6.1, boots it on the first R5 core in Xilinx QEMU, and exercises the
statically-linked EPP convergence layer two ways in a single boot:

1. **End-to-end** -- an EPP loopback round trip: a bundle is sent, forwarded out
   the EPP duct through the in-image loopback provider, looped back, and
   delivered (`ION event: Payload delivered.`).
2. **One-way bench** -- an egress benchmark that puts the EPP and SPP providers
   in bit-bucket mode: each bundle is counted and discarded at the transport, so
   the test measures ION's transmit rate alone, as when data leaves the node in
   real operation. No local receiver, so sender and receiver do not serialize on
   the single core.

This is the QEMU-only stand-in for the eventual two-node KV260 setup; here both
ends of the "link" live in one image.

## Prerequisites

Run on a host with the RTEMS Cortex-R5 toolchain container image
(`localhost/rtems-6.1-dev-cortexr5` by default). The image bundles the
`arm-rtems6` toolchain, the RPU BSP, Xilinx QEMU, and the Xilinx device trees.
It is built from a separate toolchain scaffold kept outside this repository; the
toolchain is deliberately not committed to the ION tree.

`podman` (rootless) is the default container engine; `docker` also works.

## Run it

```sh
arch-rtems/demo/run-cortexr5-epp-demo.sh
```

This builds the image, boots it, and grades the console log. Artifacts land in
`arch-rtems/demo/output/`:

- `build-output.txt` -- waf configure + build
- `qemu-output.txt` -- full console log from the boot
- `verification-report.txt` -- pass/fail per check plus the measured rates

Useful flags and overrides:

| Flag / override | Effect |
|---|---|
| `--out=<dir>` | write artifacts elsewhere |
| `--no-build` | reuse an existing `build/.../ion.exe` |
| `--no-verify` | capture the log only (grade it separately) |
| `--timeout=<s>` | QEMU safety cap (default 1200) |
| `IMAGE=` | override the container image |
| `CONTAINER_ENGINE=` | `podman` (default) or `docker` |

To grade a captured log on its own, or to grade just one of the two modes:

```sh
arch-rtems/demo/rtems-cortexr5-verify.sh \
    --qemu-output=arch-rtems/demo/output/qemu-output.txt --check=bench
```

`--check` is `all` (default), `e2e`, or `bench`.

## Grading

The end-to-end check requires the loopback round trip to start, deliver the
payload, and finish. The bench check is **completeness-only**: it passes when
every run sent all of its bundles (`sent N/N`) and both convergence layers
reported runs; the measured Mbps are recorded but not gated, because the host is
shared and the R5 is emulated, so absolute rates are noisy. Compare the recorded
numbers across runs to watch for regressions.

## CI

`.github/workflows/ci-rtems-cortexr5.yml` runs this on the `karuna` self-hosted
runner (which has the local image) on pushes and PRs touching `arch-rtems/`,
`bpv7/epp/`, `bpv7/spp/`, or `ici/`, and on manual dispatch. It builds and boots
once, then grades the end-to-end and bench modes as two separate `--check` runs,
writing `verify-e2e.txt` and `verify-bench.txt` -- not the single
`verification-report.txt` that a default local run (`--check=all`) produces. The
clean-shutdown grade runs as part of the bench check. CI uploads those reports
with the captured log. It is informational and does not post a blocking commit
status.
