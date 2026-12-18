// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4.h: common definitions for the TCPCLv4 convergence
 * layer adapter (RFC 9174, TLS 1.3 via GnuTLS or
 * Mbed TLS - see tcpclv4tls.h).
 *
 * Bundles are carried as XFER_SEGMENT messages over a TCP connection
 * that is (by default) protected with TLS 1.3.
 */

#ifndef TCPCLV4_H
#define TCPCLV4_H

#include "platform.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TCPCLV4_DEFAULT_PORT		4556 /* RFC 9174 8.1 (dtn-bundle). */
#define TCPCLV4_DEFAULT_SEGMENT_MRU	(64 * 1024)

/*
 * A received transfer is not held whole: it is read into a window of
 * this many octets, which is handed to BP whenever it fills, so the
 * memory a session needs to receive a bundle does not grow with the
 * bundle (see tcpclv4session.h).  The window is what an operator trades
 * against throughput: each window is one acquisition call, which is
 * one SDR transaction and one extent of the resulting ZCO, so a
 * bundle that fits one window costs exactly what it did when a
 * transfer was reassembled whole.  -M sets it.
 *
 * A session holds two windows of this size - one being filled while
 * BP acquires the other - from the moment it is established, so its
 * receive memory is fixed; lower the window on a node short of
 * working memory.
 */
#define TCPCLV4_DEFAULT_ACQ_WINDOW	(256 * 1024)
#define TCPCLV4_MIN_ACQ_WINDOW		1024

/*
 * A bundle is sent the same way: read out of its ZCO a bufferful at a
 * time rather than copied whole.  Each read is one SDR transaction,
 * and no segment is larger than one read.  The buffer is allocated
 * once per session, at this size, so a session's transmit memory is
 * fixed; -X sets it.  A larger buffer takes the SDR lock fewer times
 * per bundle but holds it longer each time, against every other ION
 * task.
 */
#define TCPCLV4_DEFAULT_TXBUF_SIZE	(256 * 1024)
#define TCPCLV4_MIN_TXBUF_SIZE		1024

/*
 * Transfer MRU (RFC 9174 4.7) advertised when the operator names
 * none.  The RFC makes it a 64-bit value and asks that it be "a firm
 * limitation of what the entity will accept", so it is taken from
 * what ION will accept - the reception ZCO budget of this node -
 * rather than from a constant compiled into this adapter.  This is
 * only the fallback for a node whose budget cannot be read.
 */
#define TCPCLV4_DEFAULT_TRANSFER_MRU	((uvast) 64 * 1024 * 1024)

/*
 * -M 0 asks for no limit at all: the largest a 64-bit MRU can say.
 * A bundle larger than the node's reception budget then blocks on
 * ZCO space rather than being refused, which is why the default is
 * derived from that budget instead.
 */
#define TCPCLV4_UNLIMITED_TRANSFER_MRU	((uvast) - 1)
#define TCPCLV4_DEFAULT_KEEPALIVE	30  /* RFC 9174 5.1.1: >= 30 s. */
#define TCPCLV4_MAX_KEEPALIVE		600 /* RFC 9174 5.1.1: <= 600 s. */
#define TCPCLV4_CONTACT_TIMEOUT		60  /* RFC 9174 4.1: <= 60 s. */
#define TCPCLV4_MAX_RECONNECT		60  /* RFC 9174 4.1: <= 60 s. */

#define TCPCLV4_MAX_HOST_LEN		256
#define TCPCLV4_MAX_PATH_LEN		1024
#define TCPCLV4_MAX_NODEID_LEN		256
#define TCPCLV4_MAX_PRIORITY_LEN	256

/*
 * Longest TCP congestion control name, NUL included: Linux's
 * TCP_CA_NAME_MAX, which FreeBSD's TCP_CA_NAME_MAX matches.
 */
#define TCPCLV4_CC_NAME_LEN		16

/*
 * Default bound on concurrently open sessions (RFC 9174 7.10,
 * denial of service); -L overrides it.  A connection arriving past
 * the bound is not simply dropped: RFC 9174 6.1 has a "Busy" reason
 * for exactly this, so a few sessions beyond the bound are still
 * negotiated far enough to say so.  Those slack slots are what
 * stops the courtesy from being unbounded in its turn.
 */
#define TCPCLV4_DEFAULT_MAX_SESSIONS	64
#define TCPCLV4_MAX_SESSIONS_LIMIT	1024
#define TCPCLV4_BUSY_SLACK		8

/*
 * Bound on connections from one peer address that may be part way
 * through negotiation at the same time.  Negotiation is the phase
 * an unauthenticated peer can drive - up to the contact timeout,
 * and through a TLS handshake - so this is the phase that has to be
 * rationed per peer rather than globally, lest one address hold
 * every session slot on the node.  Established sessions are not
 * capped per peer, so a legitimate peer reconnecting is unaffected.
 */
#define TCPCLV4_MAX_PEER_NEGOTIATING	4

/*
 * Transmission window: how many transfers, and how many octets of
 * them, may be awaiting their XFER_ACK on one session at once; -W
 * overrides both.  RFC 9174 5.2.2 forbids interleaving the segments
 * of two transfers within a session, but not beginning a transfer
 * before the previous one has been acknowledged - and it is that
 * which keeps a link with any appreciable round-trip time busy,
 * rather than idle for one round trip per bundle.  The window is
 * therefore what bounds a delayed link's throughput: about one
 * window per round trip, whichever of the two bounds binds first.
 *
 * The window is bounded by octets as well as by count, because an
 * outstanding transfer pins its bundle's outbound ZCO space until
 * the acknowledgment retires it.  Either bound may be given as 0,
 * which leaves that dimension unbounded and the other one to bound
 * the window on its own; both at once is refused.
 */
#define TCPCLV4_DEFAULT_TX_WINDOW	100
#define TCPCLV4_MAX_TX_WINDOW		65536
#define TCPCLV4_DEFAULT_TX_WINDOW_BYTES (4 * 1024 * 1024)

/*
 * Ceiling on the pause a sender takes after the engine declines a
 * bundle.  BP offers a declined bundle again immediately, and the
 * reasons the engine declines - a reconnection backoff with seconds
 * to run, an unreachable peer, a bundle too large for the peer's
 * Transfer MRU - do not clear in the time that takes, so without a
 * pause the two spin against each other.
 */
#define TCPCLV4_RETRY_MAX_SEC		5

/*
 * Local policy applied to the negotiated Enable TLS parameter
 * (RFC 9174 4.3).  REQUIRE terminates the session with "Contact
 * Failure" when the peer cannot do TLS; PREFER is the opportunistic
 * security model of RFC 7435; DISABLE clears our CAN_TLS flag.
 */
#define TCPCLV4_TLS_REQUIRE		0
#define TCPCLV4_TLS_PREFER		1
#define TCPCLV4_TLS_DISABLE		2

/*
 * Local policy for NODE-ID authentication (RFC 9174 4.4.4.3): whether
 * the peer's certificate must authenticate the node ID it claims in
 * its SESS_INIT.  REQUIRE is the policy RFC 9174 4.4.5 recommends.
 * A node ID that is not authenticated is never used to route bundles
 * to the peer, whatever the policy (RFC 9174 4.6, 7.9).
 */
#define TCPCLV4_EIDPOL_REQUIRE		0
#define TCPCLV4_EIDPOL_PREFER		1
#define TCPCLV4_EIDPOL_NONE		2

/*
 * Local policy for the TCPCL certificate profile (RFC 9174 4.4.2).
 * 4.4.5 recommends that a certificate carrying an Extended Key Usage
 * extension at all be required to name id-kp-bundleSecurity in it,
 * which is REQUIRE; PREFER accepts one that does not and says so;
 * NONE asks only what RFC 5280 4.2.1.12 asks, that the extension not
 * exclude this use.  None of the three rejects a certificate with no
 * such extension: 4.4.2 does not require one.
 */
#define TCPCLV4_EKUPOL_REQUIRE		0
#define TCPCLV4_EKUPOL_PREFER		1
#define TCPCLV4_EKUPOL_NONE		2

/*
 * Configuration parsed from command-line arguments.  A certificate and key
 * are required whenever TLS is not disabled: RFC 9174 4.4.3 has the passive
 * entity supply a certificate and request one from the active entity, so
 * both roles need their own end-entity credentials.
 */
typedef struct
{
	char  host[TCPCLV4_MAX_HOST_LEN];
	int   port;
	char  certFile[TCPCLV4_MAX_PATH_LEN]; /* end-entity cert (PEM). */
	char  keyFile[TCPCLV4_MAX_PATH_LEN];  /* private key (PEM). */
	char  caFile[TCPCLV4_MAX_PATH_LEN];   /* trust anchors (PEM). */
	char  crlFile[TCPCLV4_MAX_PATH_LEN];  /* revocation lists (PEM). */
	int   noVerify;			      /* skip peer verification. */
	int   tlsPolicy;		      /* TCPCLV4_TLS_*. */
	int   eidPolicy;		      /* TCPCLV4_EIDPOL_*. */
	int   ekuPolicy;		      /* TCPCLV4_EKUPOL_*. */
	int   keepalive;  /* Keepalive Interval we propose, seconds. */
	int   idleSec;	  /* Idle session termination; 0 disables. */
	int   segmentMru; /* advertised Segment MRU. */
	/*
	 * advertised Transfer MRU; 0 = derive it from this node's ZCO reception
	 * budget.
	 */
	uvast transferMru;
	int   acqWindow;   /* Octets of a transfer held at once. */
	int   txBufSize;   /* Octets of a bundle read at a time. */
	int   rcvBufSize;  /* SO_RCVBUF, bytes; 0 = OS default. */
	int   sndBufSize;  /* SO_SNDBUF, bytes; 0 = OS default. */
	int   maxSessions; /* Concurrently open sessions. */
	/* TCP_CONGESTION, from -G; "" = the OS default. */
	char  congestion[TCPCLV4_CC_NAME_LEN];
	/*
	 * Transfers awaiting acknowledgment; 0 = bounded by txWindowBytes
	 * alone.
	 */
	int   txWindow;
	/* Octets of those; 0 = bounded by txWindow alone. */
	vast  txWindowBytes;
	/*
	 * cipher policy, in the TLS backend's own syntax; empty = the default.
	 */
	char  tlsPriority[TCPCLV4_MAX_PRIORITY_LEN];
} Tcpclv4Config;

/*
 * Parse a duct name of the form "host[:port]" into components, where host
 * is a DNS name, an IPv4 address, or a bracketed IPv6 address ("[::1]").
 * The brackets are stripped, so host is what getaddrinfo() wants.
 * Returns 0 on success, -1 on error.  Leaves *port at the caller's
 * default when no ":port" is present.
 */
int parseTcpclv4DuctName(const char *ductName, char *host, int *port);

/*
 * Parse optional command-line arguments.
 *
 *   -c <certfile>  end-entity certificate (PEM)  [required unless -T none]
 *   -k <keyfile>   private key (PEM)             [required unless -T none]
 *   -C <cafile>    CA trust anchors (PEM)
 *   -R <crlfile>   certificate revocation lists (PEM)
 *   -n             do not verify the peer certificate
 *   -T <policy>    TLS policy: require (default), prefer, none
 *   -E <policy>    NODE-ID authentication: require (default), prefer, none
 *   -B <policy>    id-kp-bundleSecurity: require, prefer (default), none
 *   -K <seconds>   Keepalive Interval to propose (default 30, 0 disables)
 *   -t <seconds>   idle session termination timeout (default 0 = never)
 *   -S <bytes>     advertised Segment MRU (default 65536)
 *   -M <bytes>[:<window>]  advertised Transfer MRU (default: this node's
 *                  ZCO reception budget; 0 = no limit) and the octets of
 *                  a transfer held in memory at once (default 262144)
 *   -r <bytes>     socket receive buffer (SO_RCVBUF; 0 = OS default)
 *   -w <bytes>     socket send buffer (SO_SNDBUF; 0 = OS default)
 *   -L <count>     concurrently open sessions (default 64)
 *   -W <count>[:<bytes>]  transfers, and octets of them, that may await
 *                  acknowledgment on one session at once (default
 *                  100:4194304); either bound may be 0 for "unbounded"
 *   -X <bytes>     transmit buffer: octets of a bundle read at a time,
 *                  and the largest segment sent (default 262144)
 *   -P <string>    cipher policy, in the TLS backend's own syntax (a
 *                  GnuTLS priority string, or a colon-separated list of
 *                  Mbed TLS ciphersuite names); TLS 1.3 is imposed on
 *                  top of it, per RFC 9174 4.4.3
 *
 * Scans the options in argv[1..argc-2]; ION appends the duct name as
 * the final argument (the host), which the caller consumes.
 * Returns 0 on success, -1 on error.
 */
int parseTcpclv4Args(int argc, char *argv[], Tcpclv4Config *cfg);

#ifdef __cplusplus
}
#endif

#endif /* TCPCLV4_H */
