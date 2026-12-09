// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4tx.c: the send path of the TCPCLv4 session engine.
 *
 * Two threads meet here.  A caller's sender thread
 * finds or opens a session to the destination node and
 * leaves the bundle on that session's queue, which is
 * all tcpclv4EngineSendTo does; it does not wait for the
 * bundle to be written, let alone acknowledged.  The
 * session's own transmit thread then writes the queued
 * transfers one at a time, streaming each out of its
 * bundle rather than holding it in memory.
 *
 * RFC 9174 5.2.2 forbids interleaving the segments of
 * two transfers within a session, which is why only
 * the transmit thread writes XFER_SEGMENTs.  It does
 * not forbid beginning a transfer before the previous
 * one has been acknowledged, and not waiting is what
 * keeps a link with any real round-trip time busy: the
 * window here is what stands between one bundle per
 * round trip and a full pipe.
 *
 * A transfer sits on the queue from before its first
 * octet is written until its outcome has been
 * reported, so a session that fails reports every
 * bundle it was carrying rather than losing it.
 */

// clang-format off
#include "platform.h" /* First: its feature-test macros. */
// clang-format on

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/uio.h>
#include <time.h>
#include "ion.h"
#include "sdrxn.h"
#include "tcpclv4msg.h"
#include "tcpclv4nodeid.h"
#include "tcpclv4sessint.h"
#include "tcpclv4session.h"

/* Transfer lists */

static void txAppend(Tcpclv4Xfer **head, Tcpclv4Xfer **tail, Tcpclv4Xfer *x)
{
	x->next = NULL;
	if (*tail == NULL)
	{
		*head = x;
	}
	else
	{
		(*tail)->next = x;
	}

	*tail = x;
}

static int txUnlink(Tcpclv4Xfer **head, Tcpclv4Xfer **tail, Tcpclv4Xfer *x)
{
	Tcpclv4Xfer **pp = head;
	Tcpclv4Xfer  *prev = NULL;

	while (*pp != NULL)
	{
		if (*pp == x)
		{
			*pp = x->next;
			if (*tail == x)
			{
				*tail = prev;
			}

			x->next = NULL;
			return 1;
		}

		prev = *pp;
		pp = &(*pp)->next;
	}

	return 0;
}

Tcpclv4Xfer *tcpclv4TxFinished(Tcpclv4Conn *conn, Tcpclv4Xfer *x)
{
	if (x == NULL || x->inFlight || (!x->acked && !x->refused))
	{
		return NULL;
	}

	/*
	 * Only the oldest outstanding transfer is ever acknowledged,
	 * so the running acknowledgment length belongs to the head and
	 * restarts when the head is retired.
	 */

	if (conn->txWindow == x)
	{
		conn->txAckedLen = 0;
	}

	if (!txUnlink(&conn->txWindow, &conn->txWindowTail, x))
	{
		return NULL;
	}

	conn->txCount--;
	conn->txBytes -= x->length;
	TCPCLV4_SET(conn->txActive, conn->txCount != 0);
	pthread_cond_broadcast(&conn->txCond);
	tcpclv4Count(conn,
			TCPCLV4_XFER_SUCCEEDED(x) ? TCPCLV4_CTR_TX_SENT :
						    TCPCLV4_CTR_TX_FAILED,
			1, (uvast) x->length);
	return x;
}

void tcpclv4TxStop(Tcpclv4Conn *conn)
{
	if (!conn->hasTxMutex)
	{
		return;
	}

	pthread_mutex_lock(&conn->txMutex);
	conn->txStopped = 1;
	pthread_cond_broadcast(&conn->txCond);
	pthread_mutex_unlock(&conn->txMutex);
}

void tcpclv4TxDrain(Tcpclv4Conn *conn)
{
	Tcpclv4Engine *e = conn->owner;
	Tcpclv4Xfer   *dead = NULL;
	Tcpclv4Xfer   *x;

	if (!conn->hasTxMutex)
	{
		return;
	}

	/*
	 * Both lists are spliced out under the lock and reported
	 * afterwards, because reporting reaches into BP.
	 */

	pthread_mutex_lock(&conn->txMutex);
	conn->txStopped = 1;
	while ((x = conn->txQueue) != NULL)
	{
		conn->txQueue = x->next;
		x->next = dead;
		dead = x;
	}

	while ((x = conn->txWindow) != NULL)
	{
		conn->txWindow = x->next;
		x->next = dead;
		dead = x;
	}

	conn->txQueueTail = NULL;
	conn->txWindowTail = NULL;
	conn->txCount = 0;
	conn->txBytes = 0;
	TCPCLV4_SET(conn->txActive, 0);
	pthread_mutex_unlock(&conn->txMutex);

	while (dead != NULL)
	{
		x = dead;
		dead = x->next;

		/*
		 * A transfer the peer had already completed counts as
		 * sent even though the session did not outlive it.
		 */

		tcpclv4Count(conn,
				TCPCLV4_XFER_SUCCEEDED(x) ? TCPCLV4_CTR_TX_SENT :
							    TCPCLV4_CTR_TX_UNSENT,
				1, (uvast) x->length);
		e->tx.done(e->tx.user, x->bundle, TCPCLV4_XFER_SUCCEEDED(x));
		MRELEASE(x);
	}
}

/* Writing a transfer */

/*
 * Cut one bufferful into Segment MTU sized XFER_SEGMENTs and hand as
 * many of them to the kernel per write as one iovec holds.  off is
 * where this bufferful starts within the transfer, whose whole length
 * is total.  Returns 0, or -1 when the session failed.
 */

static int sendSegments(Tcpclv4Conn *conn, Tcpclv4Xfer *x, const char *data,
		int len, vast off, vast total)
{
	uint8_t hdrs[TCPCLV4_TX_SEGS_PER_WRITE][32 + TMSG_XFEREXT_LENGTH_LEN];
	struct iovec iov[TCPCLV4_TX_SEGS_PER_WRITE * 2];
	int	     used = 0;
	int	     segs = 0;
	int	     consumed = 0;
	int	     payload = 0; /* Of the segments in iov. */

	while (consumed < len)
	{
		Tcpclv4XferSegment seg;
		uint8_t		   ext[TMSG_XFEREXT_LENGTH_LEN];
		int		   chunk = len - consumed;
		int		   hdrLen;

		if ((uint64_t) chunk > conn->segmentMtu)
		{
			chunk = (int) conn->segmentMtu;
		}

		memset(&seg, 0, sizeof(seg));
		seg.transferId = x->transferId;
		seg.dataLength = (uint64_t) chunk;
		if (off + consumed == 0)
		{
			seg.flags |= TMSG_FLAG_START;

			/*
			 * RFC 9174 5.2.5.1: telling the peer how long
			 * the whole transfer is lets it size its
			 * reassembly once and refuse an over-large
			 * transfer at this first segment rather than
			 * part way through.
			 */

			hdrLen = tcpclv4MsgEncodeXferLengthExt(ext, sizeof(ext),
					(uint64_t) total);
			if (hdrLen < 0)
			{
				return -1;
			}

			seg.xferExt = ext;
			seg.xferExtLen = (uint32_t) hdrLen;
		}

		if (off + consumed + chunk == total)
		{
			seg.flags |= TMSG_FLAG_END;
		}

		hdrLen = tcpclv4MsgEncodeXferSegmentHdr(hdrs[segs],
				sizeof(hdrs[segs]), &seg);
		if (hdrLen < 0)
		{
			return -1;
		}

		iov[used].iov_base = hdrs[segs];
		iov[used].iov_len = hdrLen;
		used++;
		iov[used].iov_base = (void *) (uintptr_t) (data + consumed);
		iov[used].iov_len = chunk;
		used++;
		segs++;
		consumed += chunk;
		payload += chunk;

		if (segs == TCPCLV4_TX_SEGS_PER_WRITE || consumed == len)
		{
			int result;

			/*
			 * RFC 9174 5.2.4: a message cannot be
			 * preempted part way through, so the whole
			 * run goes out under one hold of the mutex.
			 */

			pthread_mutex_lock(&conn->sendMutex);
			result = tcpclv4ConnSendIov(conn, iov, used);
			pthread_mutex_unlock(&conn->sendMutex);
			if (result < 0)
			{
				return -1;
			}

			TCPCLV4_SET(conn->secSinceTx, 0);
			tcpclv4Count(conn, TCPCLV4_CTR_SEG_TX, (uvast) segs,
					(uvast) payload);
			segs = 0;
			used = 0;
			payload = 0;
		}
	}

	return 0;
}

/*
 * Write one transfer, reading its bundle a bufferful at a time.
 * Returns 0 when the transfer was written or abandoned because the
 * peer refused it, -1 when the session failed.
 */

static int sendTransfer(Tcpclv4Conn *conn, Tcpclv4Xfer *x, char *buffer)
{
	Tcpclv4Engine *e = conn->owner;
	void	      *cursor = NULL;
	vast	       off = 0;
	int	       result = 0;

	if (e->tx.open(e->tx.user, x->bundle, &cursor) < 0)
	{
		putErrmsg("tcpclv4 can't read a bundle for transmission.",
				conn->peerName);
		return -1;
	}

	while (off < x->length)
	{
		int want = (int) (x->length - off);
		int got;
		int refused;

		if (want > e->cfg.txBufSize)
		{
			want = e->cfg.txBufSize;
		}

		got = e->tx.read(e->tx.user, cursor, buffer, want);
		if (got != want)
		{
			putErrmsg("tcpclv4 can't issue from a bundle.",
					conn->peerName);
			result = -1;
			break;
		}

		if (sendSegments(conn, x, buffer, got, off, x->length) < 0)
		{
			result = -1;
			break;
		}

		off += got;

		/*
		 * RFC 9174 5.2.4: once the peer has refused a
		 * transfer there is no point sending the rest of it.
		 */

		pthread_mutex_lock(&conn->txMutex);
		refused = x->refused;
		pthread_mutex_unlock(&conn->txMutex);
		if (refused)
		{
			break;
		}
	}

	e->tx.close(e->tx.user, cursor);
	return result;
}

void *tcpclv4XmitThread(void *parm)
{
	Tcpclv4Conn   *conn = parm;
	Tcpclv4Engine *e = conn->owner;
	char	      *buffer;

	buffer = MTAKE(e->cfg.txBufSize);
	if (buffer == NULL)
	{
		putErrmsg("tcpclv4: no memory for a transmit buffer.",
				conn->peerName);
		tcpclv4ConnFail(conn);
		return NULL;
	}

	for (;;)
	{
		Tcpclv4Xfer *x;
		Tcpclv4Xfer *done;
		int	     failed;

		pthread_mutex_lock(&conn->txMutex);
		while (conn->txQueue == NULL && !conn->txStopped)
		{
			pthread_cond_wait(&conn->txCond, &conn->txMutex);
		}

		x = conn->txQueue;
		if (x == NULL) /* Stopped, and nothing left. */
		{
			pthread_mutex_unlock(&conn->txMutex);
			break;
		}

		if (conn->txStopped)
		{
			/*
			 * The session is going away; leave the queue
			 * for the drain to report.
			 */

			pthread_mutex_unlock(&conn->txMutex);
			break;
		}

		/*
		 * Move it to the window before writing a single
		 * octet of it, so that it is never on neither list.
		 */

		oK(txUnlink(&conn->txQueue, &conn->txQueueTail, x));
		x->transferId = conn->nextTxId++;
		x->inFlight = 1;
		txAppend(&conn->txWindow, &conn->txWindowTail, x);
		pthread_mutex_unlock(&conn->txMutex);

		failed = (sendTransfer(conn, x, buffer) < 0);

		/*
		 * Let go of the transfer.  From here the receiver
		 * thread may retire it, so it must not be touched
		 * again outside the lock.
		 */

		pthread_mutex_lock(&conn->txMutex);
		x->inFlight = 0;
		if (failed)
		{
			x->refused = 1;
		}

		done = tcpclv4TxFinished(conn, x);
		pthread_mutex_unlock(&conn->txMutex);

		if (done != NULL)
		{
			e->tx.done(e->tx.user, done->bundle,
					TCPCLV4_XFER_SUCCEEDED(done));
			MRELEASE(done);
		}

		if (failed)
		{
			tcpclv4ConnFail(conn);
			break;
		}
	}

	MRELEASE(buffer);
	writeErrmsgMemos();
	return NULL;
}

/* Handing a bundle to a session */

/*
 * Find an established session that may carry bundles to the node
 * named by nodeId.  *exists reports whether any session to that node
 * is alive, so the caller can wait for one that is still negotiating
 * instead of opening a second connection.  Called with e->mutex held.
 *
 * Two nodes that dial each other at the same time end up with two
 * established sessions between them, which RFC 9174 neither forbids
 * nor tells either end how to resolve.  Rather than tear one down -
 * a decision the peer has no way to agree to - the choice here is
 * made deterministic: the oldest session wins, and an authenticated
 * node ID beats an unauthenticated one.  Traffic then concentrates
 * on one session and the other falls idle, where the idle timer of
 * RFC 9174 6.2 (-t) can retire it.
 */

static Tcpclv4Conn *findConn(Tcpclv4Engine *e, const char *nodeId, int *exists)
{
	Tcpclv4Conn *conn;
	Tcpclv4Conn *best = NULL;

	*exists = 0;
	if (!tcpclv4NodeIdIsSet(nodeId))
	{
		return NULL;
	}

	for (conn = e->conns; conn != NULL; conn = conn->next)
	{
		if (conn->failed || conn->receiverDone)
		{
			continue;
		}

		if (conn->state == TCS_ENDING)
		{
			continue; /* RFC 9174 6.1: no new transfers. */
		}

		if (conn->state != TCS_ESTABLISHED)
		{
			/*
			 * Still negotiating: it knows only the node it
			 * was dialled for, which is enough to keep the
			 * caller from opening a second connection.
			 */

			if (tcpclv4NodeIdMatches(conn->dialNodeId, nodeId))
			{
				*exists = 1;
			}

			continue;
		}

		/*
		 * routeNodeId is left empty for any session whose peer
		 * identity is not established well enough to route on,
		 * and matches nothing (see applySessInit).
		 */

		if (!tcpclv4NodeIdMatches(conn->routeNodeId, nodeId))
		{
			continue;
		}

		*exists = 1;

		/*
		 * The list runs newest first, so an equally good later
		 * match is the older session.
		 */

		if (best == NULL ||
				conn->nodeIdAuthenticated >=
						best->nodeIdAuthenticated)
		{
			best = conn;
		}
	}

	if (best != NULL)
	{
		/*
		 * Hold the session for as long as this sender is
		 * using it, so that the clock thread cannot reap it
		 * out from under the queue insertion below.
		 */

		best->txSenders++;
	}

	return best;
}

static void releaseConn(Tcpclv4Engine *e, Tcpclv4Conn *conn)
{
	pthread_mutex_lock(&e->mutex);
	conn->txSenders--;
	pthread_cond_broadcast(&e->cond);
	pthread_mutex_unlock(&e->mutex);
}

/*
 * Queue one transfer on a session, waiting for room in its window.
 * Returns 0 when the session has taken the bundle, -1 otherwise.
 */

static int queueXfer(Tcpclv4Conn *conn, SdrObject bundle, vast length)
{
	int		window = conn->owner->cfg.txWindow;
	vast		windowBytes = conn->owner->cfg.txWindowBytes;
	Tcpclv4Xfer    *x;
	struct timespec deadline;
	struct timespec waitStart;
	int		waited = 0;
	int		result = 0;

	if ((uint64_t) length > conn->transferMtu)
	{
		writeMemoNote("[?] tcpclv4: bundle exceeds the peer's"
			      " Transfer MRU;",
				conn->peerName);
		return -1;
	}

	x = MTAKE(sizeof(Tcpclv4Xfer));
	if (x == NULL)
	{
		putErrmsg("tcpclv4: no memory for a transfer.", NULL);
		return -1;
	}

	memset(x, 0, sizeof(*x));
	x->bundle = bundle;
	x->length = length;

	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_sec += TCPCLV4_XFER_TIMEOUT;
	pthread_mutex_lock(&conn->txMutex);

	/*
	 * Wait for room, unless the window is empty - a bundle larger
	 * than the whole byte budget still has to go somewhere.
	 */

	while (!conn->txStopped && conn->txCount > 0 &&
			((window > 0 && conn->txCount >= window) ||
					(windowBytes > 0 &&
							conn->txBytes + length >
									windowBytes)))
	{
		if (!waited)
		{
			clock_gettime(CLOCK_MONOTONIC, &waitStart);
			waited = 1;
		}

		if (pthread_cond_timedwait(&conn->txCond, &conn->txMutex,
				    &deadline) == ETIMEDOUT)
		{
			writeMemoNote("[?] tcpclv4 timed out waiting for"
				      " transmission window room on",
					conn->peerName);
			result = -1;
			break;
		}
	}

	if (waited)
	{
		tcpclv4CountWait(&waitStart, &conn->ctr.txWaits,
				&conn->ctr.txWaitUsec);
	}

	if (result == 0 && conn->txStopped)
	{
		result = -1;
	}

	if (result == 0)
	{
		txAppend(&conn->txQueue, &conn->txQueueTail, x);
		conn->txCount++;
		conn->txBytes += length;
		TCPCLV4_SET(conn->txActive, 1);
		TCPCLV4_SET(conn->secSinceData, 0);
		pthread_cond_broadcast(&conn->txCond);
		tcpclv4Count(conn, TCPCLV4_CTR_TX_QUEUED, 1, (uvast) length);
	}

	pthread_mutex_unlock(&conn->txMutex);
	if (result < 0)
	{
		MRELEASE(x);
	}

	return result;
}

int tcpclv4EngineSendTo(Tcpclv4Engine *e, const char *nodeId,
		const char *ductName, SdrObject bundle, vast length)
{
	Tcpclv4Conn    *conn;
	struct timespec deadline;
	int		exists;
	int		dialed = 0;
	int		result;

	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_sec += TCPCLV4_CLAIM_TIMEOUT;
	pthread_mutex_lock(&e->mutex);
	for (;;)
	{
		if (!TCPCLV4_GET(e->running) || e->releasing)
		{
			pthread_mutex_unlock(&e->mutex);
			return -1;
		}

		conn = findConn(e, nodeId, &exists);
		if (conn != NULL)
		{
			break;
		}

		if (exists)
		{
			/*
			 * A session to this node is coming up; wait
			 * for it rather than opening a second one.
			 * Establishment and session failure both
			 * broadcast on e->cond.
			 */

			if (pthread_cond_timedwait(&e->cond, &e->mutex,
					    &deadline) == ETIMEDOUT)
			{
				pthread_mutex_unlock(&e->mutex);
				writeMemoNote("[?] tcpclv4 timed out waiting"
					      " for a session to",
						(char *) (uintptr_t) ductName);
				return -1;
			}

			continue;
		}

		if (dialed) /* Dialled once already, and it is gone. */
		{
			pthread_mutex_unlock(&e->mutex);
			return -1;
		}

		/*
		 * No session at all: dial one.  tcpclv4OpenSession takes
		 * e->mutex itself, and the session it starts appears in
		 * the list before it returns, so the next pass round
		 * sees it and waits for it to establish.
		 */

		pthread_mutex_unlock(&e->mutex);
		if (tcpclv4OpenSession(e, nodeId, ductName) < 0)
		{
			return -1;
		}

		dialed = 1;
		pthread_mutex_lock(&e->mutex);
	}

	pthread_mutex_unlock(&e->mutex);
	result = queueXfer(conn, bundle, length);
	releaseConn(e, conn);
	return result;
}
