# TCPCLv4 Convergence Layer Adapter (tcpclv4)

A Bundle Protocol v7 convergence layer adapter implementing **TCPCL version
4**, [RFC 9174](https://www.rfc-editor.org/rfc/rfc9174.html), over TLS 1.3
(**OpenSSL**, **GnuTLS** or **Mbed TLS**).

ION ships a TCPCL **version 3** adapter (`tcpcli`, RFC 7242). TCPCLv4 is a
different protocol on the wire - different contact header, different message
type codes, mandatory-to-implement TLS, 64-bit lengths, extension items - so
this is a separate CLA under its own `tcpclv4` protocol name rather than a patch
to `tcpcli`. The two can coexist on a node (on different ports).

It is also distinct from the external-agent TCPCLv4 prototype in `bpv7/tcp4`
(`--enable-tcpclv4-external`, protocol name `tcp4`): `tcpclv4` is a single
in-process daemon like `tcpcli`, acquiring and dequeuing bundles through ION's
SDR directly, and is built with `--enable-tcpclv4`.

TCPCLv4 sessions are **bidirectional**: once established, either entity may
transfer bundles over the session regardless of which one opened the TCP
connection.

`tcpclv4` is the convergence-layer daemon. It listens on a TCP socket, accepts
sessions and injects the bundles they carry into ION; it also opens sessions
for the egress plans that cite `tcpclv4` outducts and drains those outducts,
transmitting over the session to that node. An established session to a node is
reused for both directions, whether `tcpclv4` accepted it or opened it.

## Protocol

- **TCP port 4556** (RFC 9174 §8.1), contact header magic `dtn!`, version 4.
- **Session establishment** (§4): the active entity sends its contact header
  first and the passive entity answers; Enable TLS is the logical AND of the
  two `CAN_TLS` flags, then local policy is applied; the TLS handshake (active
  entity = TLS client, passive entity = TLS server, both presenting
  certificates) runs before any TCPCL message; then both entities send
  `SESS_INIT` and the session parameters are negotiated (keepalive = min of
  the two proposals, Segment/Transfer MTU = the peer's MRUs).
- **Transfers** (§5.2): each bundle is one transfer with its own 64-bit
  Transfer ID, segmented to the peer's Segment MTU and sent as `XFER_SEGMENT`
  messages with START/END flags. Segments are pipelined, not stop-and-wait; the
  receiver acknowledges each with a cumulative `XFER_ACK`, and the sender
  reports transmission success to BP only once the whole transfer is acked.
  *Transfers* are pipelined too: §5.2.2 forbids interleaving the segments of
  two transfers, but not beginning one before the previous is acknowledged, so
  up to 100 transfers (or 4 MB) may be outstanding on a session at once. Each
  START segment carries a Transfer Length extension item (§5.2.5.1).
- **Reception** (§5.2): an inbound transfer is *not* held in memory whole. It
  is read into an acquisition window and handed to BP a window at a time, so
  a bundle of any size is received in bounded memory and nothing in this CLA
  caps how large a bundle may be. What caps it is the Transfer MRU it
  advertises (§4.7) - a 64-bit value which, unless `-M` says otherwise, is
  what ION's own reception budget will take.
- **Refusal** (§5.2.4): an inbound transfer that would exceed the advertised
  Transfer MRU, that carries an unknown CRITICAL transfer extension item, or
  that starts while the session is Ending is answered with `XFER_REFUSE` and
  drained; whatever had already been acquired of it is released. A refused
  transfer never gets an END segment (§5.2.4), so the next START on the
  session begins a new transfer rather than being an interleaving error.
- **Upkeep** (§5.1): `KEEPALIVE` at the negotiated interval, `MSG_REJECT` for
  unknown / unexpected messages, and session failure when nothing has been
  received for twice the keepalive interval.  An inbound `MSG_REJECT` is
  reported and never answered with another, which §5.1.2 forbids; one that
  names the transfer machinery ends the session, since the two ends no longer
  agree about its state.
- **Termination** (§6): `SESS_TERM` with the REPLY flag exchanged on shutdown,
  no new transfer begun once one has been sent, and optional idle session
  termination (`-t`).  Each end sends one `SESS_TERM`: its own, or the REPLY
  to the peer's should that arrive before its own is written, even when its
  idle timer or shutdown has already decided to end the session.  A
  connection arriving past the session limit (`-L`) is told `SESS_TERM`
  "Busy" rather than simply dropped.  Stopping `tcpclv4`
  doesn't wait for a peer that doesn't answer: it interrupts a dial under way
  and cuts short a sender's pause before its next try, since `bpStop` kills a
  convergence layer that hasn't ended 5 s after it was asked to.

## Conformance to RFC 9174

| Area | Status |
|------|--------|
| Contact header, version negotiation, `CAN_TLS` (§4.2, §4.3) | implemented |
| TLS 1.3 handshake, mutual certificates, SNI (§4.4) | implemented (OpenSSL, GnuTLS or Mbed TLS) |
| `SESS_INIT` exchange + parameter negotiation (§4.6, §4.7) | implemented |
| Session extension items (§4.8) | parsed; unknown CRITICAL ends the session |
| `KEEPALIVE`, `MSG_REJECT` (§5.1) | implemented |
| `XFER_SEGMENT` / `XFER_ACK`, segment pipelining (§5.2.2, §5.2.3) | implemented |
| `XFER_REFUSE` (§5.2.4) | originated and honoured; "Completed" counts the transfer as sent |
| `MSG_REJECT` (§5.1.2) | originated and honoured; never sent in answer to one |
| Transfer extension items (§5.2.5) | parsed; unknown CRITICAL refuses the transfer |
| Transfer Length extension item (§5.2.5.1) | emitted and honoured |
| `SESS_TERM`, REPLY flag, Ending state (§6.1) | implemented |
| Idle session termination (§6.2) | implemented (`-t`) |
| Reconnection backoff, contact timeout (§4.1) | implemented (randomized binary backoff, capped at 60 s, reset only by an established session) |
| Session limit and "Busy" refusal (§6.1, §7.10) | implemented (`-L`, plus a per-address cap on concurrent negotiations) |
| Peer node ID (§4.6) | any EID scheme; sessions are keyed on the node ID, not on an ipn node number; one that is not a URI ends the session |
| Peer node ID other than the one dialled (§4.6) | session ended with `SESS_TERM` "Contact Failure" and the dial counted as failed, authenticated or not (the RFC permits either) |
| NODE-ID authentication (§4.4.1, §4.4.4.3, §7.9) | implemented (`-E`); an unauthenticated node ID never attracts egress |
| Network-level (DNS-ID / IPADDR-ID) authentication (§4.4.4.2) | implemented via the TLS hostname check; not separately configurable |
| Certificate profile, key usage and EKU (§4.4.2, §4.4.4.1) | implemented; a certificate restricted to other purposes is refused, `-B` applies the §4.4.5 policy |
| Path validation and revocation (§4.4.4.1) | implemented; revocation lists via `-R` (RFC 5280 §6.3). OCSP **not implemented** |
| TCPCLv3 fallback after "Version mismatch" (§4.3) | **not implemented** (an implementation matter; use `tcpcli` for v3 peers) |
| Emitting session extension items | **not implemented** (none defined) |

## TLS

`tcpclv4` requires a certificate (`-c`) and key (`-k`), used in both roles:
RFC 9174 §4.4.3 has the passive entity supply a certificate *and* request one
from the active entity. Peers are verified against the system trust store or a
CA file (`-C`); `-n` disables verification (e.g. self-signed certificates)
while still using TLS, and the session is then reported as unauthenticated.

`-T` sets the policy applied to the negotiated Enable TLS value: `require`
(default), `prefer` (opportunistic security, RFC 7435), or `none` (plaintext).
Only TLS 1.3 is offered, per §4.4.3: `-P` chooses the cipher policy - in the
syntax of whichever backend this build uses (see below) - but not the protocol
version, which is imposed on top of whatever it names.

### TLS backends

The TLS 1.3 §4.4.3 requires can come from any of three libraries, chosen when
the tree is configured:

```
./configure --enable-tcpclv4                          # auto: OpenSSL, GnuTLS, Mbed TLS
./configure --enable-tcpclv4 --with-tcpclv4-tls=openssl # OpenSSL >= 3.0
./configure --enable-tcpclv4 --with-tcpclv4-tls=gnutls  # GnuTLS >= 3.6.5
./configure --enable-tcpclv4 --with-tcpclv4-tls=mbedtls # Mbed TLS >= 3.6.1, or 4.x
```

OpenSSL needs 3.0 or later (`libssl-dev`); it has had TLS 1.3 since 1.1.1, but
that line is long out of support. Another OpenSSL is named with
`OPENSSL_CFLAGS` / `OPENSSL_LIBS` or through `PKG_CONFIG_PATH`. GnuTLS needs
3.6.5 or later (TLS 1.3). Mbed TLS needs 3.6.1 or later, or 4.x, built with
`MBEDTLS_SSL_PROTO_TLS1_3` - TLS 1.3 arrived in 3.x and can still be compiled
out - and with `MBEDTLS_THREADING_C`, since the CLA shares one TLS
configuration between the handshakes of concurrent sessions and that is what
the library's threading layer makes safe (from 4.0 on that option, with
`MBEDTLS_THREADING_PTHREAD`, is set in TF-PSA-Crypto's `psa/crypto_config.h`).
`configure` asks the headers for all three rather than trusting a version
number. 3.6.0 will not do: it refuses a TLS 1.3-only client whose verify mode
is optional, as this CLA's is, since it judges the peer's certificate itself,
so every session it dials fails at setup. Debian, Ubuntu and Fedora package
Mbed TLS 3.6 on their recent releases (Ubuntu 24.04 still ships 2.28); Arch,
Alpine, FreeBSD and openSUSE Tumbleweed package 4.x. Where the packaged one is
older, build 3.6.1 or later, or 4.x, and name it with `MBEDTLS_CFLAGS` /
`MBEDTLS_LIBS` or through `PKG_CONFIG_PATH`.
`auto` tries
the three in the order above, so a system with OpenSSL gets OpenSSL.
`tcpclv4` names the backend it is running with in its start-up line in
`ion.log`.

All of the CLA's use of a TLS library is confined behind `src/tcpclv4tls.h` and
implemented in one `src/tcpclv4tls_<backend>.c`, so the session engine, the
protocol and the wire are the same either way. Three things an operator can
see are not:

- **`-P` syntax.** GnuTLS takes a priority string (`SECURE128` by default);
  Mbed TLS takes a colon-separated list of ciphersuite names, such as
  `TLS1-3-AES-256-GCM-SHA384:TLS1-3-CHACHA20-POLY1305-SHA256`; OpenSSL takes
  the same in its own spelling, which is the IANA one, such as
  `TLS_AES_256_GCM_SHA384:TLS_CHACHA20_POLY1305_SHA256`. Both refuse a name
  they do not know rather than leave it out. Without `-P` each library's own
  list is used, less `TLS_AES_128_CCM_8_SHA256` - the one TLS 1.3 suite with a
  truncated (64-bit) authentication tag, which BCP 195 (RFC 9325 §4.2) asks
  not be negotiated and which Mbed TLS would otherwise offer.
- **The system trust store**, used when `-C` is absent. GnuTLS finds the
  platform's; OpenSSL uses its own default locations, which
  `SSL_CERT_FILE` and `SSL_CERT_DIR` override; the Mbed TLS backend, which has
  no such notion to draw on, looks in the usual files
  (`/etc/ssl/certs/ca-certificates.crt` and its equivalents) and then in
  `/etc/ssl/certs`. A system that keeps its anchors elsewhere wants `-C`.
- **This node's own certificate.** Mbed TLS will not offer a server
  certificate that omits `id-kp-serverAuth`, which §4.4.2 does not require of
  one, so under that backend `-c` has to name a certificate carrying
  `id-kp-serverAuth` and `id-kp-clientAuth` - as the example below does - or
  carrying no extended key usage at all. A certificate carrying
  `id-kp-bundleSecurity` alone, which is what §4.4.5 recommends issuing, is
  accepted from a *peer* under every backend but cannot be used as this node's
  own under Mbed TLS. OpenSSL and GnuTLS offer it.

### Node ID authentication

A peer's `SESS_INIT` node ID is only a claim. RFC 9174 §4.4.1 defines a
**NODE-ID** as a `subjectAltName` `otherName` of form `id-on-bundleEID`
(OID `1.3.6.1.5.5.7.8.11`) whose value is that node ID, and §4.4.4.3 requires
validating it against the claim. §7.9 explains why: without it, any peer that
can complete a session - in a shared-CA deployment, *any* certificate holder -
can name itself as some other node and collect that node's traffic.

`-E` sets the policy: `require` (default, and what §4.4.5 recommends),
`prefer`, or `none`. Independently of the policy, **a node ID that was not
authenticated is never used to route bundles to the peer**: a session this
node accepted is marked *inbound only* and will not be selected to carry
bundles outward. A session this node opened keeps the node ID from its
egress plan, which came from configuration rather than from the wire, so
egress works even in plaintext.

A session this node opened is for the node it dialled: the one its egress
plan routes to that address, or, for an outduct no plan cites, the bundle's
proximate node. If the peer's `SESS_INIT` gives a *different* node ID,
`tcpclv4` logs the address and both node IDs, ends the session with
`SESS_TERM` "Contact Failure", and counts the dial as failed, so the
reconnection backoff spaces out the next one. It does so whether or not the
certificate authenticates the other node ID: §4.6 lets such a session be
established, but only as one to the node the peer names, which the bundles it
was dialled for cannot use. They would dial again, each time for another
session to the other node, and keepalives would hold every one of those up
for as long as idle termination (`-t`) is off. An authenticated node ID only
tells the operator that the plan, rather than the peer, is wrong. A peer that
gives no node ID keeps the plan's.

Because `-n` is a decision not to authenticate the peer at all, it implies
`-E none` unless `-E` is given explicitly - a NODE-ID in an unvalidated
certificate proves nothing.

### Revocation

RFC 9174 §4.4.4.1 has the entity "perform the certification path validation
described in [RFC5280] up to one of the entity's trusted CA certificates", and
checking whether the issuer has withdrawn the certificate is part of that
validation (RFC 5280 §6.3). The RFC names **OCSP** as the way to ask - "if
enabled by local policy, the entity SHALL perform an OCSP check of each
certificate providing OCSP authority information" - and §4.4.5 recommends
enabling it. It says nothing about OCSP stapling, and it puts the
"deploying or accessing [of] certificate revocation lists (CRLs)" explicitly
out of its own scope (§1.1).

`-R <crlfile>` loads revocation lists (PEM) and turns the check on. It is
revocation lists rather than OCSP because a list is a file: it can be given to
a node in advance, or carried to one over the DTN itself, where an OCSP
responder is something a disconnected node may have no way to reach - and
making session establishment wait on a live query to an internet responder,
inside the contact timeout of §4.1, is the wrong shape for this protocol. A
deployment that *can* reach a responder is exactly the one that should follow
§4.4.5 and enable OCSP, which this CLA does not yet do.

A file named by `-R` that cannot be read, or that holds no list, **stops the
daemon**, and so does one holding a list no trust anchor signed. An operator
who asked for revocation checking has to be told when it is not happening;
carrying on would leave the node believing it checks revocation when it does
not, which is worse than never having asked - and a list from a CA the node
does not trust, or one forged in a trusted CA's name, withdraws nothing the
anchors issued. `-R` with `-n` is rejected for the same reason: revocation is
a question about a certificate one is checking at all.

Every backend checks each list as it loads it: its issuer must be one of the
trust anchors, one whose key usage, if it has one, allows `cRLSign`, and its
signature must verify against that anchor's key. GnuTLS does this itself and
reports only `Error in the CRL verification`; the OpenSSL and Mbed TLS
backends do it once the library has read the file, and name the issuer. Two
differences remain. Under Mbed TLS 4 the backend leaves the signature to the
handshake, which refuses every certificate that anchor issued while the list
does not verify. GnuTLS takes a list past its next update as not verifying,
and stops; OpenSSL and Mbed TLS load it, and then refuse at the handshake
every certificate it covers, as stale.

### Certificate profile

RFC 9174 §4.4.2 asks for less than one might assume. A TCPCL certificate
**SHOULD** carry `id-kp-bundleSecurity` (`1.3.6.1.5.5.7.3.35`), **MAY** carry
`id-kp-clientAuth` and `id-kp-serverAuth`, and need carry no Extended Key
Usage extension at all. §4.4.4.1 then requires that security policy be applied
to the key usage and extended key usage extensions *if present*, per RFC 5280
§§4.2.1.3 and 4.2.1.12.

So a peer certificate is usable here when its EKU names the TLS purpose this
role needs (`id-kp-serverAuth` from the passive entity, `id-kp-clientAuth`
from the active one), or names `id-kp-bundleSecurity`, or names
`anyExtendedKeyUsage`, or carries no EKU at all. It is refused when it carries
an EKU naming none of those: it was issued for something else, and RFC 5280
forbids using it here. That refusal matters because everything downstream
rests on this certificate, the NODE-ID above all - without the check, a mail
certificate from a shared CA authenticates a TCPCL peer.

`-B` sets the policy §4.4.5 recommends, that a certificate carrying an EKU at
all name `id-kp-bundleSecurity` in it: `require` refuses one that does not,
`prefer` (default) accepts it and says so, `none` asks only what RFC 5280
asks. None of the three refuses a certificate with no EKU, since §4.4.2 does
not require one. The default is `prefer` rather than `require` because
requiring it would refuse certificates that work today; a deployment issuing
its own certificates should use `require`.

A key usage extension that withholds `digitalSignature` is refused outright:
every TLS 1.3 cipher suite authenticates the peer by a signature, so such a
certificate cannot have authenticated the handshake it just completed. Both
TLS libraries generally decline these during the handshake anyway; the check
here is the backstop.

Every `tcpclv4` is both entities - it accepts sessions and opens them - so
its own certificate wants both TLS purposes. Generating one that carries a
NODE-ID and the full profile, with OpenSSL 1.1.1+:

```
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 \
    -keyout node.key -out node.pem -days 365 -nodes -subj "/CN=node1.example" \
    -addext "subjectAltName=DNS:node1.example,\
otherName:1.3.6.1.5.5.7.8.11;IA5:ipn:1.0" \
    -addext "extendedKeyUsage=serverAuth,clientAuth,1.3.6.1.5.5.7.3.35" \
    -addext "keyUsage=digitalSignature"
```

The TLS code is isolated behind `tcpclv4tls.h` - the OpenSSL, GnuTLS and Mbed
TLS backends are three implementations of it - so a wolfSSL backend, say, can
be added as a sibling `tcpclv4tls_*.c` without touching the engine. The
certificate decoding the libraries do not do for us (the NODE-ID `otherName`,
the extension walk) lives once in `tcpclv4x509.c` rather than in each backend.

## Configuration

Duct name is `host[:port]` (default port 4556, TCP). Declare a `tcpclv4` induct
(its command starts the daemon) and a `tcpclv4` outduct per reachable peer; the
daemon drains the outducts, so their command is empty:

```
a protocol tcpclv4
a induct  tcpclv4 '0.0.0.0:4556' 'tcpclv4 -c node.pem -k node.key -C ca.pem'
a outduct tcpclv4 'peer.example:4556' ''
```

Flags (on the `tcpclv4` induct command): `-c`/`-k` cert/key, `-C` CA file,
`-R` CRL file, `-B` certificate profile policy, `-n` no-verify, `-T` TLS policy (`require`/`prefer`/`none`), `-E` NODE-ID
policy (`require`/`prefer`/`none`), `-K` keepalive
interval to propose, `-t` idle session timeout, `-S` advertised Segment MRU,
`-M <mru>[:<window>]` advertised Transfer MRU and acquisition window,
`-r`/`-w` socket receive/send buffer sizes in bytes
(`SO_RCVBUF`/`SO_SNDBUF`; 0 = OS default), `-G` TCP congestion control
(`TCP_CONGESTION`, such as `bbr`; default: the OS's), `-L` concurrent session
limit, `-W` transmission window as `count[:bytes]`, `-X` transmit buffer in
bytes, `-P` cipher policy in the TLS backend's own syntax.

The transmission window is what bounds throughput on a link with a long
round-trip time: several transfers may await their `XFER_ACK` at once, so a
session carries about one window per round trip rather than one bundle. It
defaults to `100:4194304` - 100 transfers or 4 MB of them, whichever binds
first - which is about 500 bundles per second at a 200 ms round-trip time.
Raise it for a long link; the octet bound is the outbound ZCO space a session
may pin, since an unacknowledged transfer holds its bundle until the
acknowledgment retires it.

A peer is named by the neighbour EID of its egress plan, in whatever scheme
that EID uses. RFC 9174 §4.6 identifies a peer by a node ID rather than by a
node number, and that node ID is what the peer's `SESS_INIT` claim is matched
against and what its certificate has to authenticate, so a `dtn:` neighbour is
as reachable as an `ipn:` one. Two spellings of the same `ipn` node ID
(`ipn:5`, `ipn:5.0`, `ipn:0.5.0`) name the same node; anything else is
compared literally.

Note that ION's own `tcp` protocol (TCPCLv3, `tcpcli`) also defaults to port
4556; give one of them a different port if both run on the same node.

### Tuning

**Set `m heapmax` in your `bprc`.** This is by far the largest throughput
lever, and it is not in this CLA at all. ION acquires a received bundle into
the SDR heap only while it fits `maxAcqInHeap`, and otherwise spools it
through a file - one `open`/`write`/`close`/`unlink` per bundle. The default
is **560 bytes**, so a node that has not raised it writes very nearly every
bundle to disk on reception. Raising it to the largest bundle you expect is
worth 40–80% of throughput on its own, and helps `tcpcli` exactly as much.
`tcpclv4` logs a warning at start-up when `maxAcqInHeap` is below its
acquisition window:

```
m heapmax 262144
```

The SDR heap has to be sized for it (`heapWords` in the `.ionconfig`).

**The acquisition window is memory against extents.** `-M <mru>[:<window>]`
sets how much of a transfer is held before it is handed to BP; the default is
256 KiB, and a session holds two such windows (one being filled while BP
acquires the other) from the moment it is established, whatever size of
bundle it carries. Each window is one `bpContinueAcq` - one SDR
transaction, and one extent of the resulting ZCO - so a bundle that fits one
window costs exactly what it did when transfers were reassembled whole, and a
bundle spanning *n* windows costs *n* extents that the rest of ION then
carries. On loopback, bundles that fit one window ran as fast as with
whole-transfer reassembly, and four windows in place of one for a 256 KiB
bundle stayed within the run-to-run spread.
Lower it on a node that is short of memory rather than of throughput; raise
it towards the largest bundle you expect on a node that is the other way
round.

**The transmit buffer is memory against SDR transactions.** `-X <bytes>` sets
how much of a bundle is read out of its ZCO at a time, 256 KiB by default; each
read is one SDR transaction, and no segment is larger than one read. Each
read queues for the SDR lock behind every other ION task, so fewer reads per
bundle wait less: on loopback, with `m heapmax` above the bundle size, 1 MB
bundles ran at about 11.5 Gbit/s with the default against about 8 Gbit/s with
`-X 65536`. A larger buffer holds the lock longer per read, which matters
where ZCOs are kept in slow storage.

**Working memory bounds the session count.** A session takes its transmit
buffer, two acquisition windows and a 64 KiB read-ahead buffer from ION's
working memory, about 830 KiB at the defaults, all of it as it is
established; nothing grows afterwards. `tcpclv4` warns at start-up when `-L`
such sessions could take more than the node's `wmSize`, since a shortage
otherwise shows only as sessions come up: one that cannot have its
acquisition windows is turned down with "Resource exhaustion" and redialled
into the same shortage. On a
node with ION's default 5 MB, set `-L` to the sessions it really needs, or
lower `-X` and the `-M` window.

**The Transfer MRU is a promise, not a buffer.** With nothing to reassemble
into, the MRU is purely what this node undertakes to accept (§4.7), so by
default it is taken from what ION will accept - the node's reception ZCO
budget - rather than from a constant in this adapter. `-M <bytes>` overrides
it, and `-M 0` advertises no limit at all; a transfer past the MRU is refused
at its first segment when the sender declared its length (§5.2.5.1), and part
way through when it did not.

`-r`/`-w` set `SO_RCVBUF`/`SO_SNDBUF`. Leave them at 0 unless you have
measured a reason not to: setting either one **disables Linux's socket buffer
autotuning**, so a hand-set value is usually worse than the default, and on a
high bandwidth-delay path it is the autotuned maximum (`net.ipv4.tcp_rmem`)
you want to raise instead.

`-G` selects every session's TCP congestion control, such as `bbr`; without
it a session gets the system default (`net.ipv4.tcp_congestion_control`,
usually `cubic`). The kernel must have the algorithm loaded (`modprobe
tcp_bbr`), and a daemon without `CAP_NET_ADMIN` may select only those in
`net.ipv4.tcp_allowed_congestion_control`. A name that fails either way stops
`tcpclv4` at start-up instead of leaving its sessions on the default. A
session this node dials takes the algorithm once its TCP handshake is done,
since ION's `itcp_connect_dualstack()` makes the connection, but before any
TCPCL message: `ss` can show the default on a connection still being set up.
Linux and FreeBSD have `TCP_CONGESTION`; elsewhere `-G` is refused. Loss-based
algorithms such as CUBIC read every lost packet as congestion, so the random
loss of a radio link holds them far below its rate, while BBR paces at the
bandwidth it measures: on a 20 Mbit/s link with 1% random loss and a 40 ms
round trip, CUBIC carried 4.4 Mbit/s and BBR 17.7.

**Two ION limits constrain the induct command**, and both fail in ways that do
not name themselves. ION stores the command as an SDR string capped at
`MAX_SDRSTRING` (255) characters and truncates past that, so a long
certificate path can leave the daemon opening half a filename ("Error while
reading file"). Its spawn helper accepts at most **11 arguments**, the duct
name ION appends included, and rejects the command outright ("More than 11
args in command") - `-c X -k Y -C Z -T t -E e -K k` is already 13. Keep
credentials on short paths and lean on the defaults; both loopback tests check
these limits before starting ION so the failure is legible.

## Layout

```
bpv7/tcpclv4/tcpclv4.h          constants and configuration struct
bpv7/tcpclv4/tcpclv4cfg.c          duct-name and command-line argument parsing
bpv7/tcpclv4/tcpclv4nodeid.{c,h}   node ID comparison and validation
                               (dependency-free)
bpv7/tcpclv4/tcpclv4msg.{c,h}      RFC 9174 wire-message codec (dependency-free)
bpv7/tcpclv4/tcpclv4tls.h          TLS backend interface
bpv7/tcpclv4/tcpclv4tls_gnutls.c   GnuTLS backend (TLS 1.3)
bpv7/tcpclv4/tcpclv4tls_mbedtls.c  Mbed TLS backend (TLS 1.3)
bpv7/tcpclv4/tcpclv4tls_openssl.c  OpenSSL backend (TLS 1.3)
bpv7/tcpclv4/tcpclv4x509.{c,h}     certificate decoding shared by the backends
                               (dependency-free)
bpv7/tcpclv4/tcpclv4tlslock.{c,h}  a lock that serves its takers in turn, for
                               the backends whose library takes one thread
                               at a time
bpv7/tcpclv4/tcpclv4session.h      session engine interface (start/send/stop)
bpv7/tcpclv4/tcpclv4sessint.h      session engine internals, shared by the units
                               below
bpv7/tcpclv4/tcpclv4session.c      engine: listening socket, session list,
                               reconnection backoff, accept and clock threads
bpv7/tcpclv4/tcpclv4io.c           message-level session I/O (framing, socket
                               options)
bpv7/tcpclv4/tcpclv4negotiate.c    contact header, TLS handshake, SESS_INIT
bpv7/tcpclv4/tcpclv4rx.c           receive path: reassembly, message loop,
                               delivery
bpv7/tcpclv4/tcpclv4tx.c           send path: transmission window and transmit
                               thread
bpv7/tcpclv4/tcpclv4.c          daemon (accepts + opens sessions, drains
                               outducts)
bpv7/doc/pod1/tcpclv4.pod     man page source
tests/tcpclv4-unit-msg/          codec round-trip unit tests
tests/tcpclv4-unit-nodeid/       node ID unit tests
tests/tcpclv4-unit-x509/         certificate decoding unit tests
tests/tcpclv4-loopback/          single-node loopback over TLS (.optional)
tests/tcpclv4-loopback-notls/    single-node plaintext loopback (.optional)
tests/tcpclv4-nodeid/            NODE-ID authentication policy (.optional)
tests/tcpclv4-wrongnode/         three nodes: a plan whose address reaches
                               another node (.optional)
tests/tcpclv4-dissect/           Wireshark's tcpcl dissector reads a captured
                               session (.optional)
tests/tcpclv4-certprofile/       certificate profile / key usage (.optional)
tests/tcpclv4-revocation/        path validation against a CRL (.optional)
tests/tcpclv4-bigbundle/         bundles past the acquisition window
                               (.optional)
tests/tcpclv4-protocol/          error paths, against a synthetic peer
                               (.optional)
tests/tcpclv4-netfuzz/           a live daemon fuzzed over the network
                               (.optional)
```

## Threading

One accept thread; one clock thread driving keepalives, timeouts and idle
termination for every session; one sender thread per `tcpclv4` outduct, drained
by `bpDequeue`; and three threads per established session:

- the **receiver** thread, which runs the establishment sequence, then the
  message loop, and owns the other two;
- the **transmit** thread, the only writer of `XFER_SEGMENT`s - which is what
  keeps transfers from interleaving now that several may be outstanding. It
  streams each bundle out of its ZCO a bufferful at a time rather than copying
  it whole, so a large bundle neither costs a long SDR transaction nor has to
  fit a fixed buffer;
- the **delivery** thread, which hands a reassembled transfer to BP and then
  acknowledges it, so that acquisition overlaps with reading the next transfer
  off the wire.

Every socket write is serialised per session, since RFC 9174 §5.2.4 forbids
interleaving a message with another. Each session has its own acquisition work
area and attendant, so one session blocking on ZCO space does not disturb
another.

Writes are not serialised against the receiver, and over TLS that is up to the
library. GnuTLS lets one thread receive while another sends on the same
session. Mbed TLS and OpenSSL allow one thread at a time on a connection, and
under Mbed TLS this is not a formality: a record that fails its integrity check
is answered with an alert from inside the read, through the same output buffer
and cipher state the sender is using. Those two backends therefore make every
call on a connection under a lock of its own. The lock is never held across a
wait: the socket is read and written without blocking, and a thread that finds
it not ready releases the lock and polls. It also serves its takers in turn
(`tcpclv4tlslock.c`). A plain mutex would let a receiver reading a large segment
record after record keep this node's own transfers, acknowledgements and
keepalives waiting for as long as the peer kept sending.

The hand-off to the delivery thread holds exactly one transfer. That bound is
deliberate: `bpContinueAcq` is given the attendant so that it *blocks* when ZCO
reception space is exhausted rather than dropping the bundle, and that
backpressure is meant to reach the peer by way of a closing TCP window. A
deeper queue here would absorb it instead, and the CLA would grow without
limit while BP was congested.

## Testing

Configured with `--enable-tcpclv4`, `make buildcheck` builds the compiled
tests below and `make check` runs them; the scripted ones run under
`tests/runtests` like the rest of ION's suite (`./runtests 'tcpclv4-*'` from
`tests/` runs them all), and skip when `tcpclv4` or a tool they need is not
on `PATH`.

- `tests/tcpclv4-unit-msg`, `tests/tcpclv4-unit-nodeid`, `tests/tcpclv4-unit-x509`:
  codec round-trip unit tests for the contact header, every message type,
  and the extension-item TLV walker; node ID comparison, which decides
  which session may carry a node's traffic; and the certificate decoding
  the TLS backends share, which decides who a peer is allowed to be.
- `tests/tcpclv4-netfuzz`: the rest of the receive path, which no unit can
  fuzz: four clients open sessions to a live daemon at once and feed each a
  corrupted RFC 9174 stream (`netfuzz.py`) - lengths that disagree with what
  follows, stray Transfer IDs, overrunning extension items, node IDs that
  are not text, unknown message types, connections cut mid-message or
  reset. The daemon must survive, give back every session slot (a clean
  session establishes afterwards) and let no control character from a peer
  into `ion.log`. Put a sanitizer build of `tcpclv4` first on `PATH` and
  any report it writes fails the test; `NETFUZZ_SESSIONS` and
  `NETFUZZ_SEED` scale and reproduce a run.
- `tests/tcpclv4-protocol`: the error paths, driven by a synthetic RFC 9174
  peer (`peer.py`) that speaks the protocol on a plaintext socket. The bp
  test tools can drive the happy path and no more: they cannot send a
  `MSG_REJECT`, refuse a transfer, stall part way through negotiation or
  leave a connection unanswered. Thirteen phases, each asserting both what went
  over the wire and what `tcpclv4` wrote to `ion.log`: an inbound
  `MSG_REJECT` is reported and never reflected (§5.1.2) while one naming
  `XFER_SEGMENT` ends the session; a transfer refused as "Completed" counts
  as sent while one refused otherwise comes back (§5.2.4); a peer that names
  itself `dtn://peer-b/` is routable (§4.6); connections left half-negotiated
  are rationed per address (§7.10); a session past `-L` is refused with
  `SESS_TERM` "Busy" (§6.1); the reconnection delay grows after a peer that
  accepts the connection but never establishes a session (§4.1); a node ID
  that is not a URI - a newline, a NUL, octets that are no text - ends the
  session with "Contact Failure" and never reaches the log (§4.6); a transfer
  that carries no data, alone or as empty segments, is refused as "Not
  Acceptable" without reaching BP - whose acquisition asserts on it and
  aborts the daemon - while the session goes on (§5.2.2); a transfer past the
  advertised Transfer MRU is refused - announced or not - and the session
  carries the next one anyway (§4.6, §5.2.4); a transfer cut short
  mid-flight is abandoned rather than left holding what it had acquired,
  which the session after it proves; and a session whose acquisition
  windows cannot be had is turned down with "Resource Exhaustion" as it is
  negotiated, while the daemon carries on (§6.1). Phases 2 and 8 to 10 also
  check what the sessions count as they end: a transfer refused as "Not
  Acceptable" counts as failed and one refused as "Completed" as sent, the
  node's own refusals as refused, and a transfer cut short as cancelled.
  Phase 12 checks with `ss` that a session uses the congestion control `-G`
  names, and that a name the kernel lacks stops the daemon at start-up
  (Linux only). Phase 13 stops ION while `tcpclv4` dials a peer whose full
  accept queue drops every SYN, and checks that `tcpclv4` ends of itself
  rather than being killed 5 s after `bpStop`'s SIGTERM (Linux only).
- `tests/tcpclv4-bigbundle`: reception in bounded memory: a 4 MB bundle
  through a 64 KiB acquisition window (sixty-four windows, one acquisition)
  arrives byte for byte; a bundle past the peer's Transfer MRU never goes on
  the wire and the session survives; bundles just inside and just past one
  window both arrive, which is one flush boundary; and a 1 MB bundle arrives
  through 16 KiB windows, so that each 64 KiB segment off the wire is
  acquired in four pieces, which is the other.
- `tests/tcpclv4-loopback`: over TLS: session establishment, a single-segment
  transfer, a multi-segment transfer (Segment MRU forced to 2000 with `-S`),
  50 streamed bundles, an idle period survived on KEEPALIVEs, and a graceful
  `SESS_TERM` on shutdown.
- `tests/tcpclv4-loopback-notls`: `-T none`: Enable TLS negotiated to false,
  bundle transfer, idle session termination (`-t 8`), the counts the ended
  sessions log (every bundle sent and delivered, none lost), and
  re-establishment of the session afterwards.
- `tests/tcpclv4-certprofile`: RFC 9174 §4.4.2, three certificates alike in
  everything but their Extended Key Usage: `serverAuth,clientAuth` (the
  profile the RFC asks for, and what a `tcpclv4` needs, since it is both
  entities) establishes a session and carries a bundle; `emailProtection`
  alone is refused, and nothing gets through; no extension at all is
  accepted, since RFC 5280 §4.2.1.12 makes that unrestricted, with the
  deviation logged. Two further phases cover `-B require` and a key usage
  that forbids signing. The phase that offers `id-kp-bundleSecurity` alone
  is skipped under the Mbed TLS backend, which will not offer such a
  certificate as its own (see "TLS backends"); everything the test asks of a
  *peer's* certificate holds under both.
- `tests/tcpclv4-revocation`: RFC 9174 §4.4.4.1, against a real CA, since a
  self-signed certificate has no issuer to withdraw it: a certificate the CRL
  does not name carries a bundle; the same certificate, once the CA has
  revoked it and reissued the CRL, establishes no session and the log says
  why; and a `-R` file that is not a CRL stops the daemon instead of leaving
  it to believe it is checking. So do a CRL that a CA the node does not trust
  signed, and one forged in the trusted CA's name with another key; the
  latter is skipped under Mbed TLS 4, which leaves that signature to the
  handshake.
- `tests/tcpclv4-nodeid`: RFC 9174 §4.4.4.3: with a certificate carrying no
  NODE-ID, `-E require` refuses the session with "Contact Failure" and no
  bundle gets through, while `-E prefer` keeps the session but marks the
  accepted side inbound only, so a merely claimed node ID cannot attract
  egress.
- `tests/tcpclv4-wrongnode`: RFC 9174 §4.6, three nodes: node 1's plan routes
  node 2 to the address where node 3 answers. In plaintext, while node 1
  sends a bundle a second for 28 s, each session it dials must be ended at
  once (node 3 sees every one end), its log must name the address and both
  nodes, and the dials must back off (at most six, where the sender's own
  pause would allow eight). Once the operator points the plan at node 2's
  address, a bundle must reach node 2, in plaintext and again over TLS, where
  node 3's certificate authenticates it as node 3 and that session is ended
  all the same. Before, the session with node 3 was kept, and it stood for
  node 2 when node 1 looked for a session to dial, so nothing reached node 2
  even after the plan was corrected.
- `tests/tcpclv4-dissect`: two nodes run a plaintext session (`-T none`) and
  Wireshark's own TCPCL dissector, an RFC 9174 implementation written apart
  from this one, must decode its capture: both contact headers (version 4,
  `CAN_TLS` clear), both `SESS_INIT`s with the nodes' IDs and the `-S` Segment
  MRU, a bundle as `XFER_SEGMENT`s no longer than that, `START` and the
  Transfer Length item on the first and `END` on the last, an `XFER_ACK` the
  dissector relates to each segment, the last for the whole bundle, and node
  2's idle-timer `SESS_TERM` answered by node 1's `REPLY`, with no frame
  malformed or marked as an error. Then node 3, which dials itself, idles out
  ten sessions with `-t 1` at both ends, so that both ends' timers run out in
  the same tick of its clock thread; in every session each end must send
  exactly one `SESS_TERM`, never a `REPLY` first. Two that cross, which §6.1
  allows, pass (the dissector flags the second, so its analysis is left out
  there). Before, the clock thread counted a `SESS_TERM` it had yet to write
  as sent, and an end that read the peer's in the meantime took it for the
  answer to its own and closed: in about half the sessions, the dialling end
  sent no `SESS_TERM` at all. It captures with `dumpcap` where the user may
  (the `wireshark` group, or the capabilities that private user and network
  namespaces give) and with `tcpdump` otherwise, and SKIPs without `tshark`
  or either. No sample capture is shipped to fall back on: dissecting one
  would test Wireshark, not the `tcpclv4` being built.

The scripted `tcpclv4-*` tests are marked `.optional`: those over TLS need
`openssl` to generate throwaway certificates, the protocol and network fuzz
tests need `python3`, and the dissection test needs `tshark`.

## Observing traffic in Wireshark

Wireshark dissects TCPCLv4 natively (`tcpcl` dissector, "TCP Convergence
Layer"); point it at the port in use with *Decode As...* if it is not 4556. A
plaintext run (`-T none`) is therefore readable with no extra setup. For a TLS
run **built against GnuTLS**, the library writes a TLS key log to the file
named by the `SSLKEYLOGFILE` environment variable, so exporting it before
starting ION (the spawned `tcpclv4` inherits it) lets Wireshark decrypt the
session; the Mbed TLS and OpenSSL backends write none, so under those a
plaintext run is the way to read the exchange:

```
export SSLKEYLOGFILE=/tmp/tcpclv4.keys
# start the node / run a test, then capture, e.g.:
dumpcap -i lo -f 'tcp port 4556' -w /tmp/tcpclv4.pcap
tshark -o tls.keylog_file:/tmp/tcpclv4.keys -r /tmp/tcpclv4.pcap
```

Have tshark read a capture in two passes (`-2`). In one, the dissector's
sequence analysis marks every segment of a frame that carries several as
unacknowledged, and all but the last as missing `END`, since the
acknowledgments come in later frames. In two, tshark 4.2 dissects only the
first of those segments unless transfer reassembly is off
(`-o tcpcl.desegment_transfer:FALSE`). `tests/tcpclv4-dissect` (see
"Testing") reads its capture that way and checks every message a plaintext
session carries.

## Diagnostics

ION has no log levels, so the daemon says what happened in `ion.log` memos -
`[i]` for the ordinary course of a session, `[?]` for anything an operator
would want to look into. These are also what the tests assert on, so the
wording is deliberately stable:

| Memo | Means |
|------|-------|
| `session established with '...'` | with the peer's node ID, whether TLS and the NODE-ID authenticated, and whether the session is `bidirectional` or `inbound only` |
| `session ended with: ...` | the peer, its node ID and how long the session lasted; only the peer for a session that was never established |
| `session out: ...; in: ...` | follows that line with what the session carried, bytes being bundle lengths. `out`: bundles sent, failed (refused, or not written) and left unsent at the end, and how long senders stalled waiting for window room - the peer or the network holding them up. `in`: bundles delivered to BP, refused and cancelled, and how long reception stalled waiting for BP to take what had arrived. |
| `got MSG_REJECT from '...'` | the peer rejected a message of ours, with the reason and the message type |
| `ending a session whose transfers were rejected by` | that rejection named the transfer machinery, so the session is being ended (§5.1.2) |
| `transfer refused by '...'` | with the reason, and whether the bundle counts as sent (`already completed`) or goes back to BP |
| `refusing a connection, too many sessions being negotiated with` | the per-address cap on concurrent negotiations (§7.10) |
| `refusing a session, too many sessions open` | past `-L`; the peer is being told `SESS_TERM` "Busy" (§6.1) |
| `refusing a connection, session limit reached` | past `-L` plus the slack, so not even that far |
| `has more than one session to node` | two nodes dialled each other; senders settle on one and the other falls idle |
| `no session took the bundle, will retry` | said once per run of refusals, not once per attempt |
| `got a malformed node ID from` | the peer's `SESS_INIT` node ID is not a URI - no scheme, or a control character, space, NUL or non-ASCII octet in it - so it is refused with "Contact Failure" before it is anybody's identity or reaches this log (§4.6) |
| `dialled ... at ..., but the peer there is ...` | a session this node opened reached another node than the one dialled, as the peer claims (`not authenticated`) or as its certificate proves (`authenticated`); the session is ended with "Contact Failure" and the dial backs off (§4.6). The plan routes the node to the wrong address |
| `peer's certificate is not valid for this role` | its extended key usage leaves out the purpose this handshake needs (§4.4.2); the session is refused |
| `peer's certificate carries no extended key usage` | unrestricted, so usable, but not the profile §4.4.2 asks for |
| `peer's certificate carries no id-kp-bundleSecurity` | usable, but does not say it is for TCPCL (§4.4.5); refused under `-B require` |
| `peer's certificate key usage does not allow the signature` | its key usage withholds `digitalSignature` (§4.4.4.1, RFC 5280 §4.2.1.3) |
| `peer's certificate has been revoked by its issuer` | it appears on a list loaded by `-R` (§4.4.4.1, RFC 5280 §6.3) |
| `can't load CRL file` | `-R` named something unusable, or a list no trust anchor signed (the reason follows in brackets); the daemon stops rather than run without the check |

## Verified by inspection

Some behaviours are still verified by inspection rather than by the automated
suite: `XFER_REFUSE` on an oversized transfer or an unknown CRITICAL extension
item, and the "Version mismatch" termination path.  A NODE-ID that is present
but names a *different* node (the `Failure` case of RFC 9174 §4.4.4, as
against the `Absent` case the test covers) is likewise verified by
inspection.

## License

BSD-3-Clause, as the rest of ION; see `license.txt` at the top of the tree.
