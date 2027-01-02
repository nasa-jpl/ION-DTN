#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# SPDX-FileCopyrightText: 2026, California Institute of Technology. ALL RIGHTS RESERVED. U.S. Government sponsorship acknowledged.
"""Write one CFDP Metadata PDU for the abandon regression test.

The PDU names an absolute destination path and carries a fault-handler
override that selects Abandon for a filestore rejection (0x44), so the
receiver abandons the transaction when the destination already exists.

The bytes written here are the CFDP PDU only; the test delivers them as a
bundle payload with bpsendfile to the receiver's CFDP endpoint (ipn:<n>.65).
Standard library only.

PDU layout (unacknowledged, forward, no CRC, 1-byte entity/txn numbers),
per cfdpHandleInboundPdu()/handleMetadataPdu():

  header:
    byte0  flags: version/type/dir/mode/crc/largefile -> 0x04
           (file-directive, forward, unacknowledged, no CRC, small file)
    byte1  data-field length high  (ignored by receiver)
    byte2  data-field length low   (ignored by receiver)
    byte3  0x00 -> entityNbrLength=1, haveMetadata=0, txnNbrLength=1
           (the 3-bit length fields are stored as length-1, so 0 means 1)
    byte4  source entity number    (1 byte)
    byte5  transaction number      (1 byte)
    byte6  destination entity number (1 byte; must equal receiver)
  body:
    byte   directive code 7 (Metadata)
    byte   closure/checksum: 0x00 (no closure, checksum type 0 = modular)
    4 byte projected file size (0)
    LV     source file name (length 0)
    LV     destination file name (absolute path)
    TLV    fault handler: type 0x04, len 1, value 0x44
"""

import argparse
import struct


def lv(data):
    return bytes([len(data)]) + data


def build(src_entity, dst_entity, txn, dest_path):
    dest = dest_path.encode()
    header = bytes(
        [
            0x04,  # file-directive, forward, unack, no CRC, small
            0x00,
            0x00,  # data-field length (receiver ignores)
            0x00,  # entityNbrLength=1, haveMetadata=0, txnNbrLength=1
            src_entity & 0xFF,
            txn & 0xFF,
            dst_entity & 0xFF,
        ]
    )
    body = bytes([7])  # directive code: Metadata
    body += bytes([0x00])  # no closure, checksum type 0
    body += struct.pack(">I", 0)  # projected file size 0
    body += lv(b"")  # source file name (empty)
    body += lv(dest)  # destination file name
    body += bytes([0x04, 0x01, 0x44])  # fault handler TLV: FSR -> Abandon
    return header + body


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    p.add_argument("--out", required=True)
    p.add_argument("--src-entity", type=int, default=2)
    p.add_argument("--dst-entity", type=int, default=3)
    p.add_argument("--txn", type=int, default=77)
    p.add_argument(
        "--dest",
        required=True,
        help="absolute destination path; the file should already exist",
    )
    a = p.parse_args()

    pdu = build(a.src_entity, a.dst_entity, a.txn, a.dest)
    with open(a.out, "wb") as f:
        f.write(pdu)
    print(f"wrote {len(pdu)}-byte Metadata PDU to {a.out} (dest={a.dest})")
