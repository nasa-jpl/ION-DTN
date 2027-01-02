#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# SPDX-FileCopyrightText: 2026 Sebastian Jennen
# SPDX-FileCopyrightText: 2026, California Institute of Technology. ALL RIGHTS RESERVED. U.S. Government sponsorship acknowledged.

"""A synthetic TCPCLv4 (RFC 9174) peer, for driving tcpclv4's error paths.

The standard BP tools can exercise a convergence layer's happy path but
not much else: they cannot send a MSG_REJECT, refuse a transfer, stall
half way through negotiation or leave a connection unanswered.  Those are
the paths this speaks directly, over a plaintext session (tcpclv4 -T
none), so that the behaviour of each can be asserted rather than read.

Each subcommand prints "RESULT: <key>=<value>" lines for the test script
to check, and exits non-zero when the exchange itself went wrong.
"""

import socket
import struct
import sys
import time

MAGIC = b"dtn!"
VERSION = 4

XFER_SEGMENT = 0x01
XFER_ACK = 0x02
XFER_REFUSE = 0x03
KEEPALIVE = 0x04
SESS_TERM = 0x05
MSG_REJECT = 0x06
SESS_INIT = 0x07

XFEREXT_LENGTH = 0x0001  # Transfer Length item (RFC 9174 5.2.5.1)

FLAG_END = 0x01
FLAG_START = 0x02

REFUSE_COMPLETED = 0x01
REFUSE_NOT_ACCEPTABLE = 0x04

REJECT_UNEXPECTED = 0x03

TERM_IDLE_TIMEOUT = 0x01
TERM_BUSY = 0x03
TERM_CONTACT_FAILURE = 0x04
TERM_RESOURCE_EXHAUSTION = 0x05

TYPE_NAMES = {
    XFER_SEGMENT: "XFER_SEGMENT",
    XFER_ACK: "XFER_ACK",
    XFER_REFUSE: "XFER_REFUSE",
    KEEPALIVE: "KEEPALIVE",
    SESS_TERM: "SESS_TERM",
    MSG_REJECT: "MSG_REJECT",
    SESS_INIT: "SESS_INIT",
}


class Fault(Exception):
    pass


def result(key, value):
    print(f"RESULT: {key}={value}", flush=True)


class Peer:
    """One TCPCL session, from the active (connecting) side."""

    def __init__(
        self,
        host,
        port,
        node_id="ipn:2.0",
        keepalive=0,
        segment_mru=65536,
        transfer_mru=1048576,
    ):
        self.sock = socket.create_connection((host, port), timeout=30)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.node_id = node_id
        self.keepalive = keepalive
        self.segment_mru = segment_mru
        self.transfer_mru = transfer_mru
        self.buffered = b""

    # Framing

    def send(self, data):
        self.sock.sendall(data)

    def recv(self, count, timeout=15):
        """Read exactly count octets, or raise."""
        self.sock.settimeout(timeout)
        out = b""
        while len(out) < count:
            chunk = self.sock.recv(count - len(out))
            if not chunk:
                raise Fault(
                    f"peer closed the connection after {len(out)} of {count} octets"
                )
            out += chunk
        return out

    def recv_type(self, timeout=15):
        """The type octet of the next message, or None on a clean close."""
        self.sock.settimeout(timeout)
        try:
            chunk = self.sock.recv(1)
        except socket.timeout:  # noqa: UP041
            return None
        if not chunk:
            return "closed"
        return chunk[0]

    # Establishment

    def contact(self, can_tls=False):
        self.send(MAGIC + bytes([VERSION, 0x01 if can_tls else 0x00]))
        reply = self.recv(6)
        if reply[:4] != MAGIC:
            raise Fault(f"bad contact header magic: {reply[:4]!r}")
        if reply[4] != VERSION:
            raise Fault(f"peer speaks TCPCL version {reply[4]}")
        return reply[5]

    def send_sess_init(self):
        node = self.node_id
        if not isinstance(node, bytes):
            node = node.encode()
        self.send(
            struct.pack(
                "!BHQQH",
                SESS_INIT,
                self.keepalive,
                self.segment_mru,
                self.transfer_mru,
                len(node),
            )
            + node
            + struct.pack("!I", 0)
        )

    def read_sess_init(self):
        """Read the peer's SESS_INIT.  Returns its node ID."""
        msg = self.recv_type()
        if msg == SESS_TERM:
            _flags, reason = struct.unpack("!BB", self.recv(2))
            raise Fault(f"session refused: SESS_TERM reason {reason}")
        if msg != SESS_INIT:
            raise Fault(f"expected SESS_INIT, got {TYPE_NAMES.get(msg, msg)}")
        _keepalive, _seg_mru, _xfer_mru, node_len = struct.unpack(
            "!HQQH", self.recv(20)
        )
        node = self.recv(node_len).decode() if node_len else ""
        (ext_len,) = struct.unpack("!I", self.recv(4))
        if ext_len:
            self.recv(ext_len)
        return node

    def establish(self):
        self.contact()
        self.send_sess_init()
        return self.read_sess_init()

    # Messages

    def send_msg_reject(self, reason, rejected_type):
        self.send(struct.pack("!BBB", MSG_REJECT, reason, rejected_type))

    def send_xfer_refuse(self, reason, transfer_id):
        self.send(struct.pack("!BBQ", XFER_REFUSE, reason, transfer_id))

    def send_xfer_ack(self, flags, transfer_id, length):
        self.send(struct.pack("!BBQQ", XFER_ACK, flags, transfer_id, length))

    def send_sess_term(self, reason=0, reply=False):
        self.send(struct.pack("!BBB", SESS_TERM, 0x01 if reply else 0x00, reason))

    def read_segment(self):
        """Read one XFER_SEGMENT, its type octet already taken."""
        flags, transfer_id = struct.unpack("!BQ", self.recv(9))
        if flags & FLAG_START:
            (ext_len,) = struct.unpack("!I", self.recv(4))
            if ext_len:
                self.recv(ext_len)
        (data_len,) = struct.unpack("!Q", self.recv(8))
        data = self.recv(data_len) if data_len else b""
        return flags, transfer_id, data

    def await_transfer(self, timeout=20):
        """Wait for the start of a transfer.  Returns its Transfer ID, or
        None if none arrived.  Anything else on the way is answered as a
        working peer would.
        """
        deadline = time.time() + timeout
        while time.time() < deadline:
            msg = self.recv_type(timeout=max(1, deadline - time.time()))
            if msg is None:
                continue
            if msg == "closed":
                raise Fault("session closed while awaiting a transfer")
            if msg == XFER_SEGMENT:
                flags, transfer_id, data = self.read_segment()
                return transfer_id, flags, data
            if msg == KEEPALIVE:
                continue
            if msg == SESS_TERM:
                _flags, reason = struct.unpack("!BB", self.recv(2))
                raise Fault(
                    f"session terminated (reason {reason}) while awaiting a transfer"
                )
            if msg == MSG_REJECT:
                reason, rejected = struct.unpack("!BB", self.recv(2))
                raise Fault(f"got MSG_REJECT (reason {reason}, type {rejected})")
            raise Fault(
                f"unexpected {TYPE_NAMES.get(msg, msg)} while awaiting a transfer"
            )
        return None

    def send_xfer_segment(self, transfer_id, data, start=False, end=False, total=None):
        """Send one XFER_SEGMENT.  total, on a START segment, is the
        Transfer Length extension item of RFC 9174 5.2.5.1.
        """
        flags = (FLAG_START if start else 0) | (FLAG_END if end else 0)
        out = struct.pack("!BBQ", XFER_SEGMENT, flags, transfer_id)
        if start:
            if total is None:
                out += struct.pack("!I", 0)
            else:
                # RFC 9174 5.2.5.1: flags, type, length, then the
                # 64-bit total length.  Not CRITICAL: it is a hint.
                item = struct.pack("!BHHQ", 0x00, XFEREXT_LENGTH, 8, total)
                out += struct.pack("!I", len(item)) + item

        out += struct.pack("!Q", len(data)) + data
        self.send(out)

    def read_reply(self, timeout=15):
        """Read the peer's answer to a segment: ('ack', length),
        ('refuse', reason), or ('none', None).
        """
        while True:
            msg = self.recv_type(timeout=timeout)
            if msg is None or msg == "closed":
                return ("none", None)
            if msg == XFER_ACK:
                _flags, _transfer_id, length = struct.unpack("!BQQ", self.recv(17))
                return ("ack", length)
            if msg == XFER_REFUSE:
                reason, _transfer_id = struct.unpack("!BQ", self.recv(9))
                return ("refuse", reason)
            if msg == KEEPALIVE:
                continue
            if msg == SESS_TERM:
                _flags, reason = struct.unpack("!BB", self.recv(2))
                return ("term", reason)
            raise Fault(f"unexpected {TYPE_NAMES.get(msg, msg)} while awaiting a reply")

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


# Subcommands


def cmd_msgreject(host, port):
    """RFC 9174 5.1.2: a MSG_REJECT is never answered with a MSG_REJECT.

    One that names a message the session does not turn on (a KEEPALIVE)
    leaves the session running; one that names the transfer machinery
    ends it, because the two ends no longer agree about its state.
    """
    peer = Peer(host, port)
    peer.establish()

    peer.send_msg_reject(REJECT_UNEXPECTED, KEEPALIVE)
    replied = "none"
    deadline = time.time() + 6
    while time.time() < deadline:
        msg = peer.recv_type(timeout=2)
        if msg is None:
            continue
        if msg == "closed":
            replied = "closed"
            break
        if msg == KEEPALIVE:
            continue
        if msg == MSG_REJECT:
            peer.recv(2)
            replied = "MSG_REJECT"
            break
        if msg == SESS_TERM:
            peer.recv(2)
            replied = "SESS_TERM"
            break
        replied = TYPE_NAMES.get(msg, str(msg))
        break
    result("harmless_reject_answer", replied)

    peer.send_msg_reject(REJECT_UNEXPECTED, XFER_SEGMENT)
    answer = "none"
    deadline = time.time() + 10
    while time.time() < deadline:
        msg = peer.recv_type(timeout=2)
        if msg is None:
            continue
        if msg == "closed":
            answer = "closed"
            break
        if msg == KEEPALIVE:
            continue
        if msg == SESS_TERM:
            _flags, _reason = struct.unpack("!BB", peer.recv(2))
            answer = "SESS_TERM"
            break
        if msg == MSG_REJECT:
            peer.recv(2)
            answer = "MSG_REJECT"
            break
        answer = TYPE_NAMES.get(msg, str(msg))
        break
    result("transfer_reject_answer", answer)
    peer.close()
    return 0


def cmd_refuse(host, port, node_id):
    """RFC 9174 5.2.4: "Completed" says the receiver already has the
    bundle, so the sender may consider the transfer done.  Any other
    refusal leaves the bundle for BP to offer again.

    The two are told apart here: the first transfer is refused as "Not
    Acceptable" and has to come back, the second as "Completed" and must
    not.
    """
    peer = Peer(host, port, node_id=node_id)
    peer.establish()

    first = peer.await_transfer(timeout=30)
    if first is None:
        raise Fault("no transfer arrived to refuse")
    result("first_transfer", "yes")
    peer.send_xfer_refuse(REFUSE_NOT_ACCEPTABLE, first[0])

    second = peer.await_transfer(timeout=30)
    result("retried_after_plain_refusal", "yes" if second else "no")
    if second is None:
        peer.close()
        return 1

    peer.send_xfer_refuse(REFUSE_COMPLETED, second[0])

    third = peer.await_transfer(timeout=15)
    result("retried_after_completed", "yes" if third else "no")
    peer.close()
    return 0


def cmd_oversize(host, port, node_id, mru):
    """RFC 9174 4.6 and 5.2.5.1: a transfer larger than the Transfer MRU
    the entity advertised is refused, and refusing one transfer is not a
    fact about the session (5.2.4) - the next one still gets through.

    Nothing else can test this: the CLA never sends a bundle over its
    peer's MRU, so an over-large transfer has to come from a peer that
    ignores what it was told.  Two are sent, one announcing its length
    up front and one not, so both the refusal before any octet is
    acquired and the one part way through a transfer are exercised.
    """
    peer = Peer(host, port, node_id=node_id)
    peer.establish()

    payload = b"x" * 4096

    # Announced: refused at the START segment, before anything of it has
    # been acquired.
    peer.send_xfer_segment(1, payload, start=True, total=mru * 4)
    kind, _detail = peer.read_reply()
    result("announced_refused", "yes" if kind == "refuse" else "no")

    # Unannounced: the refusal can only come once the transfer has run
    # past the MRU, so what was already acquired has to be released.
    sent = 0
    kind = "none"
    for i in range(int(mru / len(payload)) + 4):
        peer.send_xfer_segment(2, payload, start=(i == 0))
        sent += len(payload)
        kind, _detail = peer.read_reply(timeout=10)
        if kind == "refuse":
            break
        if kind != "ack":
            break

    result("unannounced_refused", "yes" if kind == "refuse" else "no")

    # The session must still work: a transfer inside the MRU, sent whole,
    # is acknowledged.
    peer.send_xfer_segment(3, payload, start=True, end=True, total=len(payload))
    kind, _detail = peer.read_reply(timeout=20)
    result("session_usable_after_refusal", "yes" if kind == "ack" else "no")
    peer.close()
    return 0


def cmd_cutshort(host, port, node_id, bytes_sent):
    """A transfer that stops part way through: the peer sends a START
    segment and some data, then drops the connection without ever sending
    the END.  Whatever the receiver had already acquired has to be
    released rather than held for as long as the daemon runs, and the
    node has to go on working.

    The check that it did is the session that follows: it establishes,
    carries a transfer of its own, and is acknowledged.
    """
    peer = Peer(host, port, node_id=node_id)
    peer.establish()

    payload = b"y" * 4096
    peer.send_xfer_segment(1, payload, start=True, total=bytes_sent * 4)
    sent = len(payload)
    while sent < bytes_sent:
        peer.send_xfer_segment(1, payload)
        sent += len(payload)
        kind, _detail = peer.read_reply(timeout=10)
        if kind != "ack":
            break

    result("cut_short_after", str(sent))
    peer.sock.close()  # No SESS_TERM, no END: just gone.
    time.sleep(2)

    # A fresh session, and a whole transfer through it.
    again = Peer(host, port, node_id=node_id)
    again.establish()
    again.send_xfer_segment(1, payload, start=True, end=True, total=len(payload))
    kind, _detail = again.read_reply(timeout=20)
    result("session_after_cut_short", "yes" if kind == "ack" else "no")
    again.close()
    return 0


def cmd_stall(host, port, count):
    """RFC 9174 7.10: connections that are opened and then left part way
    through negotiation must not be able to take every session slot on
    the node.
    """
    held = []
    refused = 0
    for _ in range(count):
        try:
            sock = socket.create_connection((host, port), timeout=10)
        except OSError:
            refused += 1
            continue

        sock.settimeout(5)
        try:
            #  The passive entity answers only once it has our contact
            #  header, so saying nothing keeps this connection in
            #  negotiation.  A connection over the cap is closed at once.
            if sock.recv(1) == b"":
                refused += 1
                sock.close()
                continue
        except socket.timeout:  # noqa: UP041
            pass
        held.append(sock)

    result("held", len(held))
    result("refused", refused)
    for sock in held:
        sock.close()
    return 0


def cmd_busy(host, port, limit):
    """RFC 9174 6.1: a node that cannot take on another session says so
    with SESS_TERM "Busy", rather than leaving the peer to read a bare
    close as a network fault.
    """
    established = []
    for i in range(limit):
        peer = Peer(host, port, node_id=f"ipn:{10 + i}.0")
        peer.establish()
        established.append(peer)
    result("established", len(established))

    over = Peer(host, port, node_id="ipn:99.0")
    over.contact()
    over.send_sess_init()
    outcome = "none"
    msg = over.recv_type(timeout=15)
    if msg == SESS_TERM:
        _flags, reason = struct.unpack("!BB", over.recv(2))
        outcome = "busy" if reason == TERM_BUSY else f"term-{reason}"
    elif msg == SESS_INIT:
        outcome = "accepted"
    elif msg == "closed" or msg is None:
        outcome = "closed"
    else:
        outcome = TYPE_NAMES.get(msg, str(msg))
    result("over_limit", outcome)

    over.close()
    for peer in established:
        peer.close()
    return 0


def cmd_exhausted(host, port):
    """RFC 9174 6.1: a node that has no memory for a session's
    acquisition windows turns the session down once it is negotiated,
    with SESS_TERM "Resource Exhaustion", rather than establishing it and
    failing part way through a transfer.
    """
    peer = Peer(host, port, node_id="ipn:2.0")
    peer.contact()
    peer.send_sess_init()
    peer.read_sess_init()
    outcome = "none"
    msg = peer.recv_type(timeout=15)
    if msg == SESS_TERM:
        _flags, reason = struct.unpack("!BB", peer.recv(2))
        outcome = (
            "resource-exhaustion"
            if reason == TERM_RESOURCE_EXHAUSTION
            else f"term-{reason}"
        )
    elif msg == "closed" or msg is None:
        outcome = "closed"
    else:
        outcome = TYPE_NAMES.get(msg, str(msg))
    result("after_sess_init", outcome)
    peer.close()
    return 0


def cmd_nodeid(host, port, node_id, seconds):
    """RFC 9174 4.6 names a peer with a node ID, not with a node number:
    a peer that calls itself dtn://... is as much a peer as an ipn: one,
    and a session to it is as routable.
    """
    peer = Peer(host, port, node_id=node_id)
    theirs = peer.establish()
    result("peer_node_id", theirs)
    result("established", "yes")
    time.sleep(seconds)
    peer.close()
    return 0


def cmd_badnodeid(host, port):
    """RFC 9174 4.6: the node ID is a URI.  One that is not - a newline
    that would forge a line in the log, a NUL that would shorten it to
    some other node's, octets that are no text at all - ends the session
    with "Contact Failure" before it becomes anybody's identity; a
    well-formed one on the next connection is still welcome.
    """
    malformed = [
        b"ipn:2.0\nforged",
        b"ipn:2.0\x00junk",
        b"\xff\xfe\x01\x02",
        b"ipn:2 0",
        b"2.0",
    ]
    refused = 0
    for node_id in malformed:
        peer = Peer(host, port, node_id=node_id)
        peer.contact()
        peer.send_sess_init()
        # The node sends its own SESS_INIT without waiting to judge
        # ours, so the verdict on our node ID comes after it.
        msg = peer.recv_type(timeout=15)
        if msg == SESS_INIT:
            _keepalive, _seg_mru, _xfer_mru, node_len = struct.unpack(
                "!HQQH", peer.recv(20)
            )
            peer.recv(node_len)
            (ext_len,) = struct.unpack("!I", peer.recv(4))
            if ext_len:
                peer.recv(ext_len)
            msg = peer.recv_type(timeout=15)
        if msg == SESS_TERM:
            _flags, reason = struct.unpack("!BB", peer.recv(2))
            if reason == TERM_CONTACT_FAILURE:
                refused += 1
            else:
                result("unexpected_reason", reason)
        else:
            result("unexpected_reply", TYPE_NAMES.get(msg, str(msg)))
        peer.close()
    result("malformed", len(malformed))
    result("refused", refused)

    peer = Peer(host, port, node_id="ipn:2.0")
    peer.establish()
    result("well_formed_after", "yes")
    peer.send_sess_term()
    peer.close()
    return 0


def cmd_empty(host, port):
    """RFC 9174 5.2.2: a transfer carries a bundle, and a bundle is never
    empty.  A transfer whose segments hold no data at all - a lone
    START|END segment of length 0, or a START and an END that are both
    empty - is refused as "Not Acceptable" rather than handed to BP,
    and the session goes on: the next transfer is taken as usual.

    The first transfer of the session is the empty one on purpose: the
    node has not yet allocated a reassembly buffer for it then.
    """
    peer = Peer(host, port)
    peer.establish()

    def send_segment(flags, transfer_id, data=b""):
        head = struct.pack("!BBQ", XFER_SEGMENT, flags, transfer_id)
        if flags & FLAG_START:
            head += struct.pack("!I", 0)
        peer.send(head + struct.pack("!Q", len(data)) + data)

    def answer(transfer_id, timeout=10):
        """What the node said about the transfer: refused-<reason>,
        acked-<length>, or how the session ended.
        """
        deadline = time.time() + timeout
        while time.time() < deadline:
            msg = peer.recv_type(timeout=max(1, deadline - time.time()))
            if msg is None:
                continue
            if msg == "closed":
                return "closed"
            if msg == KEEPALIVE:
                continue
            if msg == XFER_REFUSE:
                reason, tid = struct.unpack("!BQ", peer.recv(9))
                if tid == transfer_id:
                    return f"refused-{reason}"
                continue
            if msg == XFER_ACK:
                flags, tid, length = struct.unpack("!BQQ", peer.recv(17))
                if tid == transfer_id and flags & FLAG_END:
                    return f"acked-{length}"
                continue
            if msg == SESS_TERM:
                peer.recv(2)
                return "SESS_TERM"
            if msg == MSG_REJECT:
                peer.recv(2)
                return "MSG_REJECT"
            return TYPE_NAMES.get(msg, str(msg))
        return "none"

    send_segment(FLAG_START | FLAG_END, 1)
    result("single_empty", answer(1))

    send_segment(FLAG_START, 2)
    send_segment(FLAG_END, 2)
    result("split_empty", answer(2))

    # A transfer with data still goes through after the refusals.  It is
    # no bundle, so BP discards it once acquired, but the CLA has taken
    # and acknowledged it, which is all that is asked of it here.
    payload = b"\x9f" + b"\x00" * 31
    send_segment(FLAG_START | FLAG_END, 3, payload)
    result("after", answer(3))

    peer.send_sess_term()
    result("term_reply", answer(0))
    peer.close()
    return 0


def cmd_quiet(host, port, keepalive):
    """RFC 9174 5.1.1: an entity that hears nothing from its peer for
    longer than the negotiated keepalive interval ends the session with
    a SESS_TERM that says "Idle timeout", rather than closing the
    connection with no word of why.

    The peer here negotiates a short interval and then sends nothing at
    all, its own KEEPALIVEs included.
    """
    peer = Peer(host, port, keepalive=keepalive)
    peer.establish()
    started = time.time()

    outcome = "none"
    deadline = started + 10 * keepalive
    while time.time() < deadline:
        msg = peer.recv_type(timeout=max(1, deadline - time.time()))
        if msg is None or msg == KEEPALIVE:
            continue
        if msg == "closed":
            outcome = "closed"
            break
        if msg == SESS_TERM:
            flags, reason = struct.unpack("!BB", peer.recv(2))
            outcome = f"term-{reason}"
            if reason == TERM_IDLE_TIMEOUT:
                outcome = "idle-timeout"
            if flags & 0x01:
                outcome += "-reply"
            break
        outcome = TYPE_NAMES.get(msg, str(msg))
        break

    result("term", outcome)
    result("after", round(time.time() - started, 1))

    # Still silent: the SESS_TERM goes unanswered, so the node gives the
    # session up.
    closed = "no"
    deadline = time.time() + 10 * keepalive
    while outcome == "idle-timeout" and time.time() < deadline:
        msg = peer.recv_type(timeout=max(1, deadline - time.time()))
        if msg == "closed":
            closed = "yes"
            break
        if msg is None or msg == KEEPALIVE:
            continue
        closed = TYPE_NAMES.get(msg, str(msg))
        break

    result("closed", closed)
    peer.close()
    return 0


def read_msg(peer, timeout=10):
    """The next message that is neither a KEEPALIVE nor a SESS_INIT, as
    a short description for a check to compare: the message, then its
    fields in wire order.
    """
    deadline = time.time() + timeout
    while time.time() < deadline:
        msg = peer.recv_type(timeout=max(1, deadline - time.time()))
        if msg is None or msg == KEEPALIVE:
            continue
        if msg == "closed":
            return "closed"
        if msg == SESS_INIT:
            (node_len,) = struct.unpack("!18xH", peer.recv(20))
            peer.recv(node_len)
            (ext_len,) = struct.unpack("!I", peer.recv(4))
            peer.recv(ext_len)
            continue
        if msg == SESS_TERM:
            flags, reason = struct.unpack("!BB", peer.recv(2))
            return f"term-{reason}" + ("-reply" if flags & 0x01 else "")
        if msg == MSG_REJECT:
            reason, rejected = struct.unpack("!BB", peer.recv(2))
            return f"reject-{reason}-{rejected}"
        if msg == XFER_REFUSE:
            reason, transfer_id = struct.unpack("!BQ", peer.recv(9))
            return f"refuse-{reason}-{transfer_id}"
        if msg == XFER_ACK:
            flags, transfer_id, length = struct.unpack("!BQQ", peer.recv(17))
            return f"ack-{flags}-{transfer_id}-{length}"
        return TYPE_NAMES.get(msg, str(msg))
    return "none"


def cmd_wire(host, port):
    """What RFC 9174 has an entity answer to a peer that is wrong, or
    merely unusual, at each stage of a session - one short exchange per
    requirement, each on a session of its own unless it says otherwise.
    """
    # An extension item this node cannot know, marked CRITICAL.
    critical = struct.pack("!BHH", 0x01, 0xBEEF, 0)
    # No bundle, so BP discards it once acquired; the CLA has taken and
    # acknowledged it by then, which is what is checked here.
    payload = b"\x9f" + b"\x00" * 29

    # 4.3: a connection that does not open with the magic is closed,
    # and told nothing.
    sock = socket.create_connection((host, port), timeout=10)
    sock.sendall(b"dtnX" + bytes([VERSION, 0x00]))
    try:
        data = sock.recv(64)
        result("bad_magic", f"sent-{len(data)}" if data else "closed")
    except socket.timeout:  # noqa: UP041
        result("bad_magic", "open")
    sock.close()

    # 4.3: a version this node does not speak is answered with its own
    # contact header and SESS_TERM "Version mismatch".
    peer = Peer(host, port)
    peer.send(MAGIC + bytes([VERSION + 1, 0x00]))
    reply = peer.recv(6)
    header = "ok" if reply[:4] == MAGIC and reply[4] == VERSION else "bad"
    result("version", f"header-{header},{read_msg(peer)}")
    peer.close()

    # 4.8: an unknown session extension item marked CRITICAL ends the
    # session with "Contact Failure".
    peer = Peer(host, port)
    peer.contact()
    node = peer.node_id.encode()
    peer.send(
        struct.pack("!BHQQH", SESS_INIT, 0, 65536, 1048576, len(node))
        + node
        + struct.pack("!I", len(critical))
        + critical
    )
    result("session_ext", read_msg(peer))
    peer.close()

    # 5.1.2: a message type this node does not know is answered with
    # MSG_REJECT "Message Type Unknown", naming the type.
    peer = Peer(host, port)
    peer.establish()
    peer.send(bytes([0x7F]))
    result("unknown_type", read_msg(peer))
    peer.close()

    # 6.1: a SESS_TERM is answered with one that has the REPLY flag set
    # and gives the same reason.
    peer = Peer(host, port)
    peer.establish()
    peer.send_sess_term(reason=TERM_BUSY)
    result("term_reply", read_msg(peer))
    peer.close()

    peer = Peer(host, port)
    peer.establish()

    # 5.2.5: an unknown transfer extension item marked CRITICAL refuses
    # the transfer as "Extension Failure", and the session goes on.
    peer.send(
        struct.pack("!BBQ", XFER_SEGMENT, FLAG_START | FLAG_END, 1)
        + struct.pack("!I", len(critical))
        + critical
        + struct.pack("!Q", len(payload))
        + payload
    )
    result("transfer_ext", read_msg(peer))

    # 5.2.3: each segment is acknowledged with its own flags and the
    # length received so far.
    acks = []
    peer.send_xfer_segment(2, payload[:10], start=True)
    acks.append(read_msg(peer))
    peer.send_xfer_segment(2, payload[10:20])
    acks.append(read_msg(peer))
    peer.send_xfer_segment(2, payload[20:], end=True)
    acks.append(read_msg(peer))
    result("segment_acks", ",".join(acks))

    # 6.1: once a SESS_TERM has been exchanged no new transfer is
    # taken.
    peer.send_sess_term()
    reply = read_msg(peer)
    peer.send_xfer_segment(3, payload, start=True, end=True)
    result("terminating", f"{reply},{read_msg(peer)}")
    peer.close()
    return 0


def cmd_listen(port, seconds):
    """A peer that accepts the TCP connection and then goes no further.

    RFC 9174 4.1 has the reconnection delay grow after a failed session,
    and a session is not established merely because the connection was
    accepted; this is the case that tells the two apart.
    """
    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind(("127.0.0.1", port))
    listener.listen(16)
    listener.settimeout(1)

    started = time.time()
    stamps = []
    while time.time() - started < seconds:
        try:
            sock, _ = listener.accept()
        except socket.timeout:  # noqa: UP041
            continue
        stamps.append(round(time.time() - started, 2))
        sock.close()  # No contact header: the session never establishes.

    listener.close()
    gaps = [round(stamps[i + 1] - stamps[i], 2) for i in range(len(stamps) - 1)]
    result("attempts", len(stamps))
    result("stamps", ",".join(str(s) for s in stamps))
    result("largest_gap", max(gaps) if gaps else 0)
    return 0


def cmd_silent(port, seconds):
    """A peer that never answers a dial, as one that is down would not.

    The listener's backlog is the least the kernel allows, and one
    connection of its own, never accepted, fills it; the kernel then
    drops every SYN to the port, so a dial hangs in connect() until the
    kernel gives up on it some two minutes later.
    """
    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind(("127.0.0.1", port))
    listener.listen(0)
    filler = socket.create_connection(("127.0.0.1", port), timeout=5)
    result("silent", "ready")
    time.sleep(seconds)
    filler.close()
    listener.close()
    return 0


def cmd_notls(host, port):
    """RFC 9174 4.3: an entity whose policy requires TLS ends the
    session with a peer that cannot do TLS, giving "Contact Failure";
    one that only prefers TLS negotiates a plaintext session with it.

    The peer here clears CAN_TLS and reports the node's own flag and
    what the node sent next.
    """
    peer = Peer(host, port)
    flags = peer.contact(can_tls=False)
    result("can_tls", "yes" if flags & 0x01 else "no")

    # A node that is ending the session says so unasked; one that is
    # carrying on may wait for this end's SESS_INIT.
    msg = peer.recv_type(timeout=3)
    if msg is None:
        peer.send_sess_init()
        msg = peer.recv_type()
    if msg == SESS_TERM:
        _flags, reason = struct.unpack("!BB", peer.recv(2))
        result("answer", f"term-{reason}")
    else:
        result("answer", TYPE_NAMES.get(msg, str(msg)))
    peer.close()
    return 0


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2

    command = argv[1]
    try:
        if command == "msgreject":
            return cmd_msgreject(argv[2], int(argv[3]))
        if command == "refuse":
            return cmd_refuse(argv[2], int(argv[3]), argv[4])
        if command == "stall":
            return cmd_stall(argv[2], int(argv[3]), int(argv[4]))
        if command == "busy":
            return cmd_busy(argv[2], int(argv[3]), int(argv[4]))
        if command == "exhausted":
            return cmd_exhausted(argv[2], int(argv[3]))
        if command == "nodeid":
            return cmd_nodeid(argv[2], int(argv[3]), argv[4], int(argv[5]))
        if command == "badnodeid":
            return cmd_badnodeid(argv[2], int(argv[3]))
        if command == "empty":
            return cmd_empty(argv[2], int(argv[3]))
        if command == "wire":
            return cmd_wire(argv[2], int(argv[3]))
        if command == "quiet":
            return cmd_quiet(argv[2], int(argv[3]), int(argv[4]))
        if command == "notls":
            return cmd_notls(argv[2], int(argv[3]))
        if command == "listen":
            return cmd_listen(int(argv[2]), int(argv[3]))
        if command == "silent":
            return cmd_silent(int(argv[2]), int(argv[3]))
        if command == "oversize":
            return cmd_oversize(argv[2], int(argv[3]), argv[4], int(argv[5]))
        if command == "cutshort":
            return cmd_cutshort(argv[2], int(argv[3]), argv[4], int(argv[5]))
    except Fault as fault:
        print(f"ERROR: {fault}", file=sys.stderr)
        return 1
    except OSError as err:
        print(f"ERROR: {err}", file=sys.stderr)
        return 1

    print(f"ERROR: unknown command {command!r}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
