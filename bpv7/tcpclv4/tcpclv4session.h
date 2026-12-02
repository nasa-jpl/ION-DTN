// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4session.h: TCPCLv4 (RFC 9174) session engine for the tcpclv4
 * convergence layer.
 *
 * The engine drives every TCPCL session.  TCPCLv4 sessions are bidirectional:
 * once established, either entity may transfer bundles over the session
 * regardless of which one opened the TCP connection. The engine both accepts
 * inbound connections on a listening socket and initiates outbound ones, and
 * carries bundles in both directions on every session.
 *
 * Each session gets its own receiver thread, so the reception context (in ION
 * terms, an acquisition work area and its attendant) is per-session too: the
 * engine asks the caller to open one when a session is established and to
 * close it when the session ends.
 */

#ifndef TCPCLV4SESSION_H
#define TCPCLV4SESSION_H

#include "platform.h"
#include "sdrxn.h"
#include "tcpclv4.h"

#ifdef __cplusplus
extern "C" {
#endif

struct Tcpclv4Engine;

/*
 * Reception interface, called on each session's delivery thread.
 *
 * A transfer is handed over a window at a time rather than whole, so that a
 * bundle of any size can be received in bounded memory: the engine never holds
 * more than one window of it.  Every begun transfer ends with exactly one call
 * to either end or cancel.
 *
 * open     creates the per-session reception context; returns NULL to fail the
 *          session.
 * begin    starts one transfer; returns true, or false to fail the session.
 * append   adds the next len octets of it; returns true, or false.  len is a
 *          count of octets, so it is a size_t.
 * end      completes the transfer, handing the bundle to BP; returns true, or
 *          false to fail the session.
 * cancel   abandons a begun transfer, releasing whatever was acquired: a
 *          transfer refused part way through, or one cut short by the end of
 *          the session.
 * close    releases the context when the session ends.
 */
struct Tcpclv4Receiver
{
	void *(*open)(void *user);
	bool (*begin)(void *rx);
	bool (*append)(void *rx, unsigned char *data, size_t len);
	bool (*end)(void *rx);
	void (*cancel)(void *rx);
	void (*close)(void *rx);
	void *user;
};

/*
 * Transmission interface.  The engine never touches a bundle's storage or BP
 * itself: it reads the octets it has to write through open/read/close, and
 * reports the outcome of the whole transfer through done.  A bundle is
 * streamed rather than held in memory, so read is called repeatedly as the
 * transfer is written.
 *
 * open     starts reading one bundle and yields a cursor; returns true, or
 *          false to fail the transfer.
 * read     fills into with up to len octets, setting *got to the number read;
 *          returns true, or false.
 * close    releases the cursor once the last octet has been read.
 * done     reports the transfer's outcome, on whichever thread established it;
 *          succeeded is true or false.  Every bundle handed to
 *          tcpclv4EngineSendTo is reported exactly once.
 */
struct Tcpclv4Transmitter
{
	bool (*open)(void *user, SdrObject bundle, void **cursor);
	bool (*read)(void *user, void *cursor, char *into, size_t len,
			size_t *got);
	void (*close)(void *user, void *cursor);
	void (*done)(void *user, SdrObject bundle, bool succeeded);
	void *user;
};

/*
 * Start the engine: bind and listen on cfg->host:cfg->port, load TLS
 * credentials, and spawn the accept and clock threads.  The engine accepts
 * inbound sessions and can initiate outbound ones; every session carries
 * bundles both ways.  Returns NULL on failure.
 */
struct Tcpclv4Engine *tcpclv4EngineStart(const struct Tcpclv4Config *cfg,
		const struct Tcpclv4Receiver			    *rx,
		const struct Tcpclv4Transmitter			    *tx);

/*
 * Hand one bundle, of the stated length, to the session to the node named by
 * nodeId, whose TCPCLv4 induct is named by ductName ("host[:port]").  nodeId
 * is the node ID of the peer as the local configuration knows it - the
 * neighbour EID of the egress plan - and it is what the peer's own SESS_INIT
 * node ID is matched against, so any EID scheme works and no session is tied
 * to the ipn scheme.  If an established session to that node already exists
 * whether this node accepted it or opened it - it is reused; otherwise a new
 * session is opened, subject to the reconnection backoff of RFC 9174 4.1.
 *
 * The bundle is queued, not sent: the call returns as soon as the session has
 * accepted it, and the session's transmit thread writes it as one TCPCL
 * transfer segmented to the peer's Segment MTU.  Several transfers may be
 * outstanding at once, so a caller is not made to wait a round trip per
 * bundle.  The transfer's outcome is reported later through the transmitter's
 * done callback.
 *
 * Returns true when the bundle has been accepted - the engine is then
 * responsible for reporting its outcome - and false when it has not, in which
 * case the caller still owns it and done is never called.
 */
bool tcpclv4EngineSendTo(struct Tcpclv4Engine *e, const char *nodeId,
		const char *ductName, SdrObject bundle, vast length);

/*
 * Make sure there is an established session to the node named by nodeId,
 * opening one to ductName as tcpclv4EngineSendTo would.  Returns true when
 * there is one, and false when none is to be had for now.  A caller that asks
 * before it takes a bundle from BP need not hand one back when there is no
 * session to carry it.
 */
bool tcpclv4EngineReady(struct Tcpclv4Engine *e, const char *nodeId,
		const char *ductName);

/*
 * The Transfer MRU of the peer named by nodeId: the largest bundle the session
 * tcpclv4EngineSendTo would use will carry.  Returns 0 while there is no
 * established session to that node.
 */
uvast tcpclv4EnginePeerTransferMru(struct Tcpclv4Engine *e, const char *nodeId);

/*
 * Release the senders, so that they can be stopped: from now on no sender
 * dials and tcpclv4EngineSendTo fails at once, including in a wait for a
 * session that is coming up.  A dial under way is interrupted by sending
 * signum to its thread, until the thread has left the connect; signum's
 * handler must return.
 */
void tcpclv4EngineReleaseSenders(struct Tcpclv4Engine *e, int signum);

/*
 * Stop the engine: terminate every session with SESS_TERM, close the listening
 * socket, and join the internal threads.  Callers must stop their sender
 * threads first.
 */
void tcpclv4EngineStop(struct Tcpclv4Engine *e);

/*
 * The ION working memory one session takes under cfg, all of it as the session
 * is established: its transmit buffer, its two acquisition windows, its
 * read-ahead buffer and the session itself.
 */
uvast tcpclv4SessionFootprint(const struct Tcpclv4Config *cfg);

#ifdef __cplusplus
}
#endif

#endif /* TCPCLV4SESSION_H */
