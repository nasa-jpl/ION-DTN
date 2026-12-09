// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4session.h: TCPCLv4 (RFC 9174) session engine for the tcpclv4
 * convergence layer.
 *
 * The engine drives every TCPCL session.  TCPCLv4 sessions are
 * bidirectional: once established, either entity may transfer bundles
 * over the session regardless of which one opened the TCP connection.
 * The engine both accepts inbound connections on a listening socket
 * and initiates outbound ones, and carries bundles in both directions
 * on every session.
 *
 * Each session gets its own receiver thread, so the reception context
 * (in ION terms, an acquisition work area and its attendant) is
 * per-session too: the engine asks the caller to open one when a
 * session is established and to close it when the session ends.
 */

#ifndef TCPCLV4SESSION_H
#define TCPCLV4SESSION_H

#include "platform.h"
#include "sdrxn.h"
#include "tcpclv4.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Tcpclv4Engine Tcpclv4Engine;

/*
 * Reception interface, called on each session's delivery thread.
 *
 * A transfer is handed over a window at a time rather than whole, so
 * that a bundle of any size can be received in bounded memory: the
 * engine never holds more than one window of it (see the Transfer
 * MRU and acquisition window in tcpclv4.h).  Every begun transfer
 * ends with exactly one call to either end or cancel.
 *
 * open     creates the per-session reception context; returns NULL to
 *          fail the session.
 * begin    starts one transfer; returns 0, or -1 to fail the session.
 * append   adds the next len octets of it; returns 0, or -1.
 * end      completes the transfer, handing the bundle to BP; returns
 *          0, or -1 to fail the session.
 * cancel   abandons a begun transfer, releasing whatever was
 *          acquired: a transfer refused part way through, or one cut
 *          short by the end of the session.
 * close    releases the context when the session ends.
 */
typedef struct
{
	void *(*open)(void *user);
	int (*begin)(void *rx);
	int (*append)(void *rx, unsigned char *data, int len);
	int (*end)(void *rx);
	void (*cancel)(void *rx);
	void (*close)(void *rx);
	void *user;
} Tcpclv4Receiver;

/*
 * Transmission interface.  The engine never touches a bundle's
 * storage or BP itself: it reads the octets it has to write through
 * open/read/close, and reports the outcome of the whole transfer
 * through done.  A bundle is streamed rather than held in memory, so
 * read is called repeatedly as the transfer is written.
 *
 * open     starts reading one bundle and yields a cursor; returns 0,
 *          or -1 to fail the transfer.
 * read     fills into with up to len octets; returns the count, or -1.
 * close    releases the cursor once the last octet has been read.
 * done     reports the transfer's outcome, on whichever thread
 *          established it; succeeded is 1 or 0.  Every bundle handed
 *          to tcpclv4EngineSendTo is reported exactly once.
 */
typedef struct
{
	int (*open)(void *user, SdrObject bundle, void **cursor);
	int (*read)(void *user, void *cursor, char *into, int len);
	void (*close)(void *user, void *cursor);
	void (*done)(void *user, SdrObject bundle, int succeeded);
	void *user;
} Tcpclv4Transmitter;

/*
 * Start the engine: bind and listen on cfg->host:cfg->port, load TLS
 * credentials, and spawn the accept and clock threads.  The engine
 * accepts inbound sessions and can initiate outbound ones; every
 * session carries bundles both ways.  Returns NULL on failure.
 */
Tcpclv4Engine *tcpclv4EngineStart(const Tcpclv4Config *cfg,
		const Tcpclv4Receiver *rx, const Tcpclv4Transmitter *tx);

/*
 * Hand one bundle, of the stated length, to the session to the node
 * named by nodeId, whose TCPCLv4 induct is named by ductName
 * ("host[:port]").  nodeId is the node ID of the peer as the local
 * configuration knows it - the neighbour EID of the egress plan -
 * and it is what the peer's own SESS_INIT node ID is matched
 * against, so any EID scheme works and no session is tied to the
 * ipn scheme.  If an established session to that node already exists
 * - whether this node accepted it or opened it - it is reused;
 * otherwise a new session is opened, subject to the reconnection
 * backoff of RFC 9174 4.1.
 *
 * The bundle is queued, not sent: the call returns as soon as the
 * session has accepted it, and the session's transmit thread writes it
 * as one TCPCL transfer segmented to the peer's Segment MTU.  Several
 * transfers may be outstanding at once, so a caller is not made to wait
 * a round trip per bundle.  The transfer's outcome is reported later
 * through the transmitter's done callback.
 *
 * Returns 0 when the bundle has been accepted - the engine is then
 * responsible for reporting its outcome - and -1 when it has not, in
 * which case the caller still owns it and done is never called.
 */
int tcpclv4EngineSendTo(Tcpclv4Engine *e, const char *nodeId,
		const char *ductName, SdrObject bundle, vast length);

/*
 * Release the senders, so that they can be stopped: from now on no
 * sender dials and tcpclv4EngineSendTo fails at once, including in a
 * wait for a session that is coming up.  A dial under way is
 * interrupted by sending signum to its thread, until the thread has
 * left the connect; signum's handler must return.
 */
void tcpclv4EngineReleaseSenders(Tcpclv4Engine *e, int signum);

/*
 * Stop the engine: terminate every session with SESS_TERM, close the
 * listening socket, and join the internal threads.  Callers must stop
 * their sender threads first.
 */
void tcpclv4EngineStop(Tcpclv4Engine *e);

/*
 * The ION working memory one session takes under cfg, all of it as
 * the session is established: its transmit buffer, its two
 * acquisition windows, its read-ahead buffer and the session itself.
 */
uvast tcpclv4SessionFootprint(const Tcpclv4Config *cfg);

#ifdef __cplusplus
}
#endif

#endif /* TCPCLV4SESSION_H */
