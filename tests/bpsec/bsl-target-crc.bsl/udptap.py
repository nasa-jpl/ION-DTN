#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# SPDX-FileCopyrightText: 2026, California Institute of Technology. ALL RIGHTS RESERVED. U.S. Government sponsorship acknowledged.
"""Relay node 1's UDP convergence-layer traffic to node 2 and record it.

usage: udptap.py relay <listen-port> <forward-port> <record-file>
       udptap.py check <record-file> <dest-service> <security-block-type>
                       <target>

relay   forwards each datagram unchanged and appends its hex to the record
        file, one bundle per line.
check   finds the recorded bundle for ipn:2.<dest-service>, prints the
        CRC type of its primary block, payload and security block, and
        exits 0 only if the target ("primary" or "payload") carries no CRC
        (RFC 9173 sections 3.8.1 and 4.8.1).  It exits 2 if no such bundle
        was recorded.
"""

import socket
import sys


def read_head(buf, pos):
    """Return (major type, argument, next position) of one CBOR item."""
    major = buf[pos] >> 5
    info = buf[pos] & 0x1F
    pos += 1
    if info < 24:
        return major, info, pos
    if info == 31:
        return major, None, pos
    size = {24: 1, 25: 2, 26: 4, 27: 8}[info]
    return major, int.from_bytes(buf[pos : pos + size], "big"), pos + size


def skip_item(buf, pos):
    """Return the position just past one CBOR item."""
    major, arg, pos = read_head(buf, pos)
    if major in (2, 3):
        return pos + arg
    if major == 4:
        for _ in range(arg):
            pos = skip_item(buf, pos)
    return pos


def blocks(bundle):
    """Yield (type, number, crc type) for each canonical block."""
    major, arg, pos = read_head(bundle, 0)
    if major != 4 or arg is not None:
        raise ValueError("bundle is not an indefinite-length array")
    pos = skip_item(bundle, pos)
    while bundle[pos] != 0xFF:
        start = pos
        major, count, pos = read_head(bundle, pos)
        fields = []
        for _ in range(4):
            _, value, pos = read_head(bundle, pos)
            fields.append(value)
        yield fields[0], fields[1], fields[3]
        pos = start
        pos = skip_item(bundle, pos)


def primary_crc_type(bundle):
    """Return the CRC type of the bundle's primary block."""
    _, _, pos = read_head(bundle, 0)
    _, _, pos = read_head(bundle, pos)
    _, _, pos = read_head(bundle, pos)
    _, _, pos = read_head(bundle, pos)
    _, crc_type, _ = read_head(bundle, pos)
    return crc_type


def destination_service(bundle):
    """Return the service number of the bundle's ipn destination."""
    _, _, pos = read_head(bundle, 0)
    _, _, pos = read_head(bundle, pos)
    for _ in range(3):
        _, _, pos = read_head(bundle, pos)
    _, _, pos = read_head(bundle, pos)
    _, scheme, pos = read_head(bundle, pos)
    if scheme != 2:
        return None
    _, _, pos = read_head(bundle, pos)
    _, _, pos = read_head(bundle, pos)
    _, service, _ = read_head(bundle, pos)
    return service


def relay(listen_port, forward_port, record):
    rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    rx.bind(("127.0.0.1", listen_port))
    tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    while True:
        data, _ = rx.recvfrom(65535)
        with open(record, "a") as f:
            f.write(data.hex() + "\n")
        tx.sendto(data, ("127.0.0.1", forward_port))


def check(record, service, sec_type, target):
    found = None
    with open(record) as f:
        for line in f:
            bundle = bytes.fromhex(line.strip())
            if destination_service(bundle) == service:
                found = bundle
    if found is None:
        print("no bundle for ipn:2.%d was recorded" % service)
        return 2
    payload_crc = None
    sec_crc = None
    for btype, number, crc in blocks(found):
        if btype == 1:
            payload_crc = crc
        elif btype == sec_type:
            sec_crc = crc
    primary_crc = primary_crc_type(found)
    print(
        "ipn:2.%d: security block type %d crc type %s, primary crc type %s,"
        " payload crc type %s" % (service, sec_type, sec_crc, primary_crc, payload_crc)
    )
    if sec_crc is None:
        print("no security block of type %d in the bundle" % sec_type)
        return 1
    target_crc = primary_crc if target == "primary" else payload_crc
    return 0 if target_crc == 0 else 1


def main():
    if len(sys.argv) == 5 and sys.argv[1] == "relay":
        relay(int(sys.argv[2]), int(sys.argv[3]), sys.argv[4])
    elif (
        len(sys.argv) == 6
        and sys.argv[1] == "check"
        and sys.argv[5] in ("primary", "payload")
    ):
        sys.exit(check(sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), sys.argv[5]))
    else:
        raise SystemExit(__doc__)


if __name__ == "__main__":
    main()
