// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4rx.c: the receive path of the TCPCLv4 session engine.
 *
 * Runs on each session's receiver thread once the session is established:
 * reassembles the XFER_SEGMENT sequence of one transfer (RFC 9174 5.2.2) into
 * a bundle and hands it to the caller's receiver, and handles the messages
 * that arrive alongside - XFER_ACK, XFER_REFUSE, KEEPALIVE, SESS_TERM.
 *
 * The reassembly state of a session belongs to this thread alone; the clock
 * thread only reads rxActive.
 */

// clang-format off
#include "platform.h" /* First: its feature-test macros. */
// clang-format on

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "ion.h"
#include "tcpclv4msg.h"
#include "tcpclv4sessint.h"

/*
 * Take a session's two acquisition windows - the one this thread fills and the
 * one the delivery thread hands to BP - each the whole acquisition window, so
 * that the memory a session receives in is fixed from the start.  Called once
 * the session is negotiated and before it is established, so that a node short
 * of working memory turns the session down rather than failing it part way
 * through a transfer.  Returns true, or false when either window cannot be had
 * (the session's teardown releases the other).
 */
bool tcpclv4RxAllocWindows(struct Tcpclv4Conn *conn)
{
	size_t size = conn->owner->cfg.acqWindow;

	conn->rxWindow = MTAKE(size);
	conn->dlvWindow = MTAKE(size);
	return conn->rxWindow != NULL && conn->dlvWindow != NULL;
}

/*
 * Acknowledgments have to reach the peer in transfer order, and the END
 * segment's is sent by the delivery thread once BP has the bundle.  So
 * anything this thread sends about a transfer waits for the hand-off to drain
 * first.  For the common single-segment transfer that costs nothing: this
 * thread sends no acknowledgment at all, and goes straight on to read the next
 * transfer while BP acquires the last one.
 */
static bool rxAwaitDelivery(struct Tcpclv4Conn *conn)
{
	struct timespec waitStart;
	bool		waited = false;
	bool		bad;

	/*
	 * Only the last window of a transfer makes the delivery thread write
	 * anything, so only that one has to be waited for.  A window in the
	 * middle of a transfer is acquired while this thread reads on, which
	 * is what keeps a multi-segment transfer pipelined.
	 */
	pthread_mutex_lock(&conn->dlvMutex);
	while (conn->dlvPending && conn->dlvLast && !conn->dlvStopped &&
			!conn->dlvFailed)
	{
		if (!waited)
		{
			clock_gettime(CLOCK_MONOTONIC, &waitStart);
			waited = true;
		}

		pthread_cond_wait(&conn->dlvCond, &conn->dlvMutex);
	}

	bad = conn->dlvStopped || conn->dlvFailed;
	pthread_mutex_unlock(&conn->dlvMutex);
	if (waited)
	{
		tcpclv4CountWait(&waitStart, &conn->ctr.dlvWaits,
				&conn->ctr.dlvWaitUsec);
	}

	return !bad;
}

static bool rxSendAck(struct Tcpclv4Conn *conn, uint8_t flags,
		uint64_t transferId, uint64_t ackLength)
{
	return rxAwaitDelivery(conn) &&
			tcpclv4SendXferAck(conn, flags, transferId, ackLength);
}

static bool rxSendRefuse(struct Tcpclv4Conn *conn, uint8_t reason,
		uint64_t transferId)
{
	tcpclv4Count(conn, TCPCLV4_CTR_RX_REFUSED, 1, (uvast) conn->rxLen);
	tcpclv4CountRefusal(conn, false, reason);
	return rxAwaitDelivery(conn) &&
			tcpclv4SendXferRefuse(conn, reason, transferId);
}

/*
 * Hand one window of the transfer to the delivery thread, which acquires it
 * into BP - beginning the transfer on the first window, ending and
 * acknowledging it on the last.  The buffers are swapped rather than copied,
 * so this thread goes on filling the one the delivery thread has just emptied.
 *
 * last says this window ends the transfer; cancel abandons a transfer already
 * begun, so that BP releases what it has taken.
 */
static bool handOverWindow(struct Tcpclv4Conn *conn, uint64_t transferId,
		uint8_t flags, bool last, bool cancel)
{
	unsigned char  *buf;
	struct timespec waitStart;
	bool		waited = false;

	/*
	 * Waiting here is BP's backpressure reaching the peer: the delivery
	 * thread is still acquiring the last window.
	 */
	pthread_mutex_lock(&conn->dlvMutex);
	while (conn->dlvPending && !conn->dlvStopped && !conn->dlvFailed)
	{
		if (!waited)
		{
			clock_gettime(CLOCK_MONOTONIC, &waitStart);
			waited = true;
		}

		pthread_cond_wait(&conn->dlvCond, &conn->dlvMutex);
	}

	if (waited)
	{
		tcpclv4CountWait(&waitStart, &conn->ctr.dlvWaits,
				&conn->ctr.dlvWaitUsec);
	}

	if (conn->dlvStopped || conn->dlvFailed)
	{
		pthread_mutex_unlock(&conn->dlvMutex);
		return false;
	}

	buf = conn->dlvWindow;
	conn->dlvWindow = conn->rxWindow;
	conn->rxWindow = buf;
	conn->dlvLen = cancel ? 0 : conn->rxWinLen;
	conn->dlvId = transferId;
	conn->dlvAckLen = conn->rxLen;
	conn->dlvFlags = flags;
	conn->dlvFirst = !conn->rxBegun;
	conn->dlvLast = last;
	conn->dlvCancel = cancel;
	conn->dlvPending = true;
	conn->rxWinLen = 0;
	conn->rxBegun = (last || cancel) ? false : true;
	pthread_cond_broadcast(&conn->dlvCond);
	pthread_mutex_unlock(&conn->dlvMutex);
	return true;
}

/*
 * Flush the window if it holds anything, or if this is the end of the transfer
 * (an empty last window still ends it).
 */
static bool rxFlush(struct Tcpclv4Conn *conn, uint64_t transferId,
		uint8_t flags, bool last)
{
	if (conn->rxWinLen == 0 && !last && conn->rxBegun)
	{
		return true;
	}

	return handOverWindow(conn, transferId, flags, last, false);
}

/*
 * Abandon a transfer the delivery thread has begun.  A transfer that never
 * reached it - refused at its first segment - needs nothing.
 */
static bool rxAbandon(struct Tcpclv4Conn *conn, uint64_t transferId)
{
	conn->rxWinLen = 0;
	if (!conn->rxBegun)
	{
		return true;
	}

	return handOverWindow(conn, transferId, 0, false, true);
}

/*
 * Mark the transfer in progress refused.  RFC 9174 5.2.4 has the sender stop
 * where it is - "the receiver does not receive a segment with the END flag set
 * to 1 for the aborted bundle" - so a refused transfer is no longer one this
 * session is receiving, and the idle timer must not be held open by it.  Its
 * ID is remembered, because segments of it already on the wire are still to be
 * refused rather than rejected.
 */
static void rxRefuse(struct Tcpclv4Conn *conn)
{
	struct Tcpclv4Engine *e = conn->owner;

	conn->rxRefused = true;
	pthread_mutex_lock(&e->mutex);
	TCPCLV4_SET(conn->rxActive, 0);
	pthread_mutex_unlock(&e->mutex);
}

/*
 * Read and discard len octets, to stay in sync with the message stream while a
 * transfer is being refused.
 */
static bool drainOctets(struct Tcpclv4Conn *conn, uint64_t len)
{
	unsigned char scratch[4096];

	while (len > 0)
	{
		size_t chunk = (len > sizeof(scratch) ? sizeof(scratch) :
							(size_t) len);

		if (tcpclv4ConnRecv(conn, scratch, chunk) != TCPCLV4_IO_OK)
		{
			return false;
		}

		len -= chunk;
	}

	return true;
}

/*
 * Read one XFER_SEGMENT header (whose length varies with the START flag) into
 * buf and decode it.  Returns true on success, false on failure.
 */
static bool recvXferSegmentHdr(struct Tcpclv4Conn *conn, uint8_t *buf,
		size_t cap, struct Tcpclv4XferSegment *seg)
{
	uint32_t extLen = 0;
	size_t	 off;
	size_t	 consumed;

	buf[0] = TMSG_XFER_SEGMENT;
	if (tcpclv4ConnRecv(conn, buf + 1, 9) != TCPCLV4_IO_OK) /* flags + ID. */
	{
		return false;
	}

	off = 10;
	if (buf[1] & TMSG_FLAG_START)
	{
		if (tcpclv4ConnRecv(conn, buf + off, 4) != TCPCLV4_IO_OK)
		{
			return false;
		}

		extLen = ((uint32_t) buf[off] << 24) |
				((uint32_t) buf[off + 1] << 16) |
				((uint32_t) buf[off + 2] << 8) |
				(uint32_t) buf[off + 3];
		off += 4;
		if (extLen > TCPCLV4_MAX_EXT_LEN)
		{
			writeMemoNote("[?] tcpclv4 got an oversized transfer"
				      " extension list from",
					conn->peerName);
			return false;
		}

		if (extLen > 0)
		{
			if (tcpclv4ConnRecv(conn, buf + off, extLen) !=
					TCPCLV4_IO_OK)
			{
				return false;
			}

			off += extLen;
		}
	}

	if (tcpclv4ConnRecv(conn, buf + off, 8) != TCPCLV4_IO_OK) /* Data len. */
	{
		return false;
	}

	off += 8;
	if (off > cap ||
			tcpclv4MsgDecodeXferSegmentHdr(buf, off, seg,
					&consumed) != TCPCLV4_DECODE_OK ||
			consumed != off)
	{
		writeMemoNote("[?] tcpclv4 got a malformed XFER_SEGMENT from",
				conn->peerName);
		return false;
	}

	return true;
}

/*
 * Non-zero when the segment carries a transfer extension item that is both
 * unknown to us (all of them are) and marked CRITICAL, which RFC 9174 5.2.5
 * answers with XFER_REFUSE "Extension Failure".
 */
static bool segmentHasCriticalExt(const struct Tcpclv4XferSegment *seg)
{
	struct Tcpclv4ExtItem item;
	size_t		      off = 0;
	int		      rc;

	while ((rc = tcpclv4MsgNextExtItem(seg->xferExt, seg->xferExtLen, &off,
				&item)) == 1)
	{
		if (item.flags & TMSG_EXT_CRITICAL)
		{
			return true;
		}
	}

	return rc < 0; /* A malformed list is answered as critical. */
}

static bool handleXferSegment(struct Tcpclv4Conn *conn)
{
	struct Tcpclv4Engine	 *e = conn->owner;
	struct Tcpclv4XferSegment seg;
	uint8_t			  hdr[32 + TCPCLV4_MAX_EXT_LEN];
	size_t			  dataLen;

	if (!recvXferSegmentHdr(conn, hdr, sizeof(hdr), &seg))
	{
		return false;
	}

	tcpclv4Count(conn, TCPCLV4_CTR_SEG_RX, 1, (uvast) seg.dataLength);

	/*
	 * RFC 9174 4.6: the peer must honour the Segment MRU we advertised.
	 * An oversized segment cannot be drained safely (its length is
	 * attacker-chosen), so end the session.
	 */
	if (seg.dataLength > e->cfg.segmentMru)
	{
		writeMemoNote("[?] tcpclv4 got a segment larger than the"
			      " advertised Segment MRU from",
				conn->peerName);
		(void) tcpclv4SendSessTerm(conn, TMSG_TERM_RESOURCE_EXHAUSTION,
				false);
		return false;
	}

	dataLen = (size_t) seg.dataLength;

	if (seg.flags & TMSG_FLAG_START)
	{
		if (TCPCLV4_GET(conn->rxActive))
		{
			/*
			 * RFC 9174 5.2.2 forbids interleaving transfers within
			 * one session.
			 */
			writeMemoNote("[?] tcpclv4 got interleaved transfers"
				      " from",
					conn->peerName);
			(void) tcpclv4SendMsgReject(conn, TMSG_REJECT_UNEXPECTED,
					TMSG_XFER_SEGMENT);
			return false;
		}

		pthread_mutex_lock(&e->mutex);
		TCPCLV4_SET(conn->rxActive, 1);
		pthread_mutex_unlock(&e->mutex);
		conn->rxId = seg.transferId;
		conn->rxLen = 0;
		conn->rxWinLen = 0;
		conn->rxBegun = false;
		conn->rxRefused = false;

		if (conn->state == TCS_ENDING)
		{
			/*
			 * RFC 9174 6.1: no new incoming transfer is accepted
			 * while the session is Ending.
			 */
			rxRefuse(conn);
			(void) rxSendRefuse(conn, TMSG_REFUSE_SESS_TERM,
					seg.transferId);
		}
		else if (segmentHasCriticalExt(&seg))
		{
			rxRefuse(conn);
			(void) rxSendRefuse(conn, TMSG_REFUSE_EXT_FAILURE,
					seg.transferId);
		}

		if (!conn->rxRefused)
		{
			/*
			 * RFC 9174 5.2.5.1: when the peer says how long the
			 * whole transfer is, an over-large one is refused here
			 * rather than part way through - before a single octet
			 * of it has been acquired.
			 */
			uint64_t total = 0;

			if (tcpclv4MsgFindXferLength(seg.xferExt,
					    seg.xferExtLen, &total) == 1 &&
					total > e->cfg.transferMru)
			{
				rxRefuse(conn);
				(void) rxSendRefuse(conn,
						TMSG_REFUSE_NO_RESOURCES,
						seg.transferId);
			}
		}
	}
	else
	{
		/*
		 * A refused transfer is no longer active, but its segments
		 * keep arriving until the sender notices (RFC 9174 5.2.4:
		 * "subsequent segments of the bundle SHALL also be refused"),
		 * so they are still its own rather than segments outside any
		 * transfer.
		 */
		if ((!TCPCLV4_GET(conn->rxActive) && !conn->rxRefused) ||
				seg.transferId != conn->rxId)
		{
			writeMemoNote("[?] tcpclv4 got a segment outside any"
				      " transfer from",
					conn->peerName);
			(void) tcpclv4SendMsgReject(conn, TMSG_REJECT_UNEXPECTED,
					TMSG_XFER_SEGMENT);
			return false;
		}
	}

	/*
	 * RFC 9174 4.6: the whole transfer must fit the Transfer MRU we
	 * advertised; refuse (and drain) the rest if it does not.
	 */

	if (!conn->rxRefused && conn->rxLen + seg.dataLength > e->cfg.transferMru)
	{
		/*
		 * The transfer turned out longer than the peer said, or it
		 * said nothing; either way it does not fit the Transfer MRU we
		 * advertised (RFC 9174 4.6).  What has been acquired of it is
		 * released before the rest is drained.
		 */

		rxRefuse(conn);
		if (!rxAbandon(conn, seg.transferId))
		{
			return false;
		}

		(void) rxSendRefuse(conn, TMSG_REFUSE_NO_RESOURCES,
				seg.transferId);
	}

	if (conn->rxRefused)
	{
		if (!drainOctets(conn, seg.dataLength))
		{
			return false;
		}
	}
	else
	{
		size_t taken = 0;

		/*
		 * Read the segment into the window, handing the window over
		 * whenever it fills: what is read is bounded by the window,
		 * not by the size of the transfer.
		 */
		while (taken < dataLen)
		{
			size_t room = e->cfg.acqWindow - conn->rxWinLen;
			size_t piece;

			if (room == 0)
			{
				if (!rxFlush(conn, seg.transferId, seg.flags,
						    false))
				{
					return false;
				}

				continue;
			}

			piece = dataLen - taken;
			if (piece > room)
			{
				piece = room;
			}

			if (tcpclv4ConnRecv(conn, conn->rxWindow + conn->rxWinLen,
					    piece) != TCPCLV4_IO_OK)
			{
				return false;
			}

			conn->rxWinLen += piece;
			conn->rxLen += (uint64_t) piece;
			taken += piece;
		}
	}

	if (seg.flags & TMSG_FLAG_END)
	{
		pthread_mutex_lock(&e->mutex);
		TCPCLV4_SET(conn->rxActive, 0);
		pthread_mutex_unlock(&e->mutex);

		if (conn->rxRefused)
		{
			/*
			 * The sender saw the refusal out and ended the
			 * transfer anyway; nothing of it was kept.
			 */
			conn->rxRefused = false;
			return true;
		}

		if (conn->rxLen == 0)
		{
			/*
			 * RFC 9174 5.2.2: a transfer carries a bundle, and a
			 * bundle is never empty.  Handed to BP, an empty one
			 * fails an assertion in bpContinueAcq that by default
			 * aborts the whole daemon; refuse it instead.  None of
			 * it reached the delivery thread, which is handed a
			 * window only once one fills.
			 */
			writeMemoNote("[?] tcpclv4 got an empty transfer from",
					conn->peerName);
			(void) rxSendRefuse(conn, TMSG_REFUSE_NOT_ACCEPTABLE,
					seg.transferId);
			return true;
		}

		/*
		 * RFC 9174 5.2.3 acknowledges a segment only once it has been
		 * processed, which for the last segment means BP has the
		 * bundle.  The delivery thread ends the transfer and sends
		 * that acknowledgment, so that the acquisition - an SDR
		 * transaction, and a wait for ZCO space when reception is
		 * congested - overlaps with reading whatever the peer sends
		 * next.
		 */
		return rxFlush(conn, seg.transferId, seg.flags, true);
	}

	if (!conn->rxRefused)
	{
		/*
		 * The octets are received, and either acquired or in the
		 * window waiting to be; what the last segment's acknowledgment
		 * additionally promises - that BP has the bundle - is the
		 * delivery thread's to send.
		 */
		if (!rxSendAck(conn, seg.flags, seg.transferId, conn->rxLen))
		{
			return false;
		}
	}

	return true;
}

static bool handleXferAck(struct Tcpclv4Conn *conn)
{
	struct Tcpclv4Engine *e = conn->owner;
	struct Tcpclv4XferAck ack;
	uint8_t		      buf[18];
	struct Tcpclv4Xfer   *done = NULL;
	struct Tcpclv4Xfer   *head;
	bool		      unexpected = false;
	size_t		      consumed;

	buf[0] = TMSG_XFER_ACK;
	if (tcpclv4ConnRecv(conn, buf + 1, 17) != TCPCLV4_IO_OK)
	{
		return false;
	}

	if (tcpclv4MsgDecodeXferAck(buf, 18, &ack, &consumed) != TCPCLV4_DECODE_OK)
	{
		return false;
	}

	pthread_mutex_lock(&conn->txMutex);
	head = conn->txWindow;
	if (head == NULL || ack.transferId != head->transferId)
	{
		/*
		 * RFC 9174 5.2.2 keeps a session's transfers in sequence, so
		 * an acknowledgment can only be for the oldest one still
		 * outstanding.  5.1.2 names anything else a "Message
		 * Unexpected" case, which does not require closing the
		 * session.
		 */
		unexpected = true;
	}
	else if (ack.ackLength <= conn->txAckedLen ||
			ack.ackLength > (uint64_t) head->length)
	{
		/*
		 * A cumulative length that does not advance, or that claims
		 * more than was sent, tells us nothing usable about the
		 * transfer; give up on it.
		 */
		unexpected = true;
		head->refused = true;
		done = tcpclv4TxFinished(conn, head);
	}
	else
	{
		conn->txAckedLen = ack.ackLength;
		if (conn->txAckedLen == (uint64_t) head->length)
		{
			head->acked = true;
			done = tcpclv4TxFinished(conn, head);
		}
	}

	pthread_mutex_unlock(&conn->txMutex);

	if (done != NULL)
	{
		e->tx.done(e->tx.user, done->bundle,
				TCPCLV4_XFER_SUCCEEDED(done));
		MRELEASE(done);
	}

	if (unexpected)
	{
		(void) tcpclv4SendMsgReject(conn, TMSG_REJECT_UNEXPECTED,
				TMSG_XFER_ACK);
	}

	return true;
}

static bool handleXferRefuse(struct Tcpclv4Conn *conn)
{
	struct Tcpclv4Engine	*e = conn->owner;
	struct Tcpclv4XferRefuse refuse;
	uint8_t			 buf[10];
	struct Tcpclv4Xfer	*done = NULL;
	struct Tcpclv4Xfer	*x;
	size_t			 consumed;

	buf[0] = TMSG_XFER_REFUSE;
	if (tcpclv4ConnRecv(conn, buf + 1, 9) != TCPCLV4_IO_OK)
	{
		return false;
	}

	if (tcpclv4MsgDecodeXferRefuse(buf, 10, &refuse, &consumed) !=
			TCPCLV4_DECODE_OK)
	{
		return false;
	}

	tcpclv4CountRefusal(conn, true, refuse.reason);

	pthread_mutex_lock(&conn->txMutex);
	for (x = conn->txWindow; x != NULL; x = x->next)
	{
		if (x->transferId == refuse.transferId)
		{
			break;
		}
	}

	if (x != NULL)
	{
		/*
		 * The transmit thread stops sending the rest of a refused
		 * transfer when it next looks; whichever of the two lets go of
		 * it last retires it.
		 */
		x->refused = true;

		/*
		 * RFC 9174 5.2.4: "Completed" says the receiver already has
		 * the whole bundle, and lets the sender consider the transfer
		 * done.  Reporting it as a failure instead would have BP offer
		 * the bundle again, and be refused again, for as long as the
		 * bundle lived.
		 */
		if (refuse.reason == TMSG_REFUSE_COMPLETED)
		{
			x->completed = true;
		}

		done = tcpclv4TxFinished(conn, x);
		pthread_cond_broadcast(&conn->txCond);
	}

	pthread_mutex_unlock(&conn->txMutex);

	if (done != NULL)
	{
		e->tx.done(e->tx.user, done->bundle,
				TCPCLV4_XFER_SUCCEEDED(done));
		MRELEASE(done);
	}

	if (x != NULL)
	{
		char txt[512];

		isprintf(txt, sizeof(txt),
				"[i] tcpclv4 transfer refused by '%s': %s;"
				" the bundle is %s.",
				conn->peerName,
				tcpclv4RefuseReasonName(refuse.reason),
				refuse.reason == TMSG_REFUSE_COMPLETED ?
						"already there, so it counts"
						" as sent" :
						"left to BP to offer again");
		writeMemo(txt);
	}
	else
	{
		(void) tcpclv4SendMsgReject(conn, TMSG_REJECT_UNEXPECTED,
				TMSG_XFER_REFUSE);
	}

	return true;
}

/* Delivery thread */

void *tcpclv4DeliveryThread(void *parm)
{
	struct Tcpclv4Conn   *conn = parm;
	struct Tcpclv4Engine *e = conn->owner;

	for (;;)
	{
		bool failed;

		pthread_mutex_lock(&conn->dlvMutex);
		while (!conn->dlvPending && !conn->dlvStopped)
		{
			pthread_cond_wait(&conn->dlvCond, &conn->dlvMutex);
		}

		if (!conn->dlvPending) /* Stopped, nothing left. */
		{
			pthread_mutex_unlock(&conn->dlvMutex);
			break;
		}

		pthread_mutex_unlock(&conn->dlvMutex);

		/*
		 * One window of a transfer: begin it if this is its first,
		 * acquire what the window holds, and - on its last - end it
		 * and acknowledge it.  RFC 9174 5.2.3 acknowledges the last
		 * segment only once it has been fully processed, which for a
		 * transfer means BP has taken the bundle.
		 */
		failed = false;
		if (conn->dlvCancel)
		{
			e->rx.cancel(conn->rx);
			conn->dlvAcquiring = false;
		}
		else
		{
			if (conn->dlvFirst)
			{
				failed = !e->rx.begin(conn->rx);
				conn->dlvAcquiring = !failed;
			}

			if (!failed)
			{
				failed = !e->rx.append(conn->rx,
						conn->dlvWindow, conn->dlvLen);
			}

			if (!failed && conn->dlvLast)
			{
				failed = !e->rx.end(conn->rx);
				conn->dlvAcquiring = false;
				if (!failed)
				{
					tcpclv4Count(conn,
							TCPCLV4_CTR_RX_DELIVERED,
							1,
							(uvast) conn->dlvAckLen);
					failed = !tcpclv4SendXferAck(conn,
							conn->dlvFlags,
							conn->dlvId,
							conn->dlvAckLen);
				}
			}
		}

		pthread_mutex_lock(&conn->dlvMutex);
		conn->dlvPending = false;
		if (failed)
		{
			conn->dlvFailed = true;
		}

		pthread_cond_broadcast(&conn->dlvCond);
		pthread_mutex_unlock(&conn->dlvMutex);

		if (failed)
		{
			tcpclv4ConnFail(conn);
			break;
		}
	}

	/*
	 * A transfer left part way in - the session died under it - is
	 * abandoned rather than left holding ZCO space for as long as the
	 * daemon runs.
	 */
	if (conn->dlvAcquiring)
	{
		e->rx.cancel(conn->rx);
		conn->dlvAcquiring = false;
		tcpclv4Count(conn, TCPCLV4_CTR_RX_CANCELLED, 1,
				(uvast) conn->dlvAckLen);
	}

	writeErrmsgMemos();
	return NULL;
}

void tcpclv4DeliveryStop(struct Tcpclv4Conn *conn)
{
	if (!conn->hasDlvMutex)
	{
		return;
	}

	pthread_mutex_lock(&conn->dlvMutex);
	conn->dlvStopped = true;
	pthread_cond_broadcast(&conn->dlvCond);
	pthread_mutex_unlock(&conn->dlvMutex);
}

/*
 * Begin ending the session (RFC 9174 6.1).  Once a SESS_TERM has been sent, no
 * new transfer may begin, so the transmit thread is stopped here: a transfer
 * already under way finishes, and anything still queued is reported to BP as
 * unsent, to be offered again over the next session rather than started on
 * this one.  Returns true, or false when the SESS_TERM could not be sent.
 */
static bool startTermination(struct Tcpclv4Conn *conn, uint8_t reason)
{
	struct Tcpclv4Engine *e = conn->owner;

	pthread_mutex_lock(&e->mutex);
	conn->state = TCS_ENDING;
	pthread_cond_broadcast(&e->cond);
	pthread_mutex_unlock(&e->mutex);

	tcpclv4TxStop(conn);
	return tcpclv4SendSessTerm(conn, reason, false) >= 0;
}

/*
 * Returns 1 when the session is to be closed cleanly, 0 to keep reading, -1 on
 * failure.
 */
static int handleSessTerm(struct Tcpclv4Conn *conn)
{
	struct Tcpclv4Engine  *e = conn->owner;
	struct Tcpclv4SessTerm term;
	uint8_t		       buf[3];
	size_t		       consumed;

	buf[0] = TMSG_SESS_TERM;
	if (tcpclv4ConnRecv(conn, buf + 1, 2) != TCPCLV4_IO_OK)
	{
		return -1;
	}

	if (tcpclv4MsgDecodeSessTerm(buf, 3, &term, &consumed) !=
			TCPCLV4_DECODE_OK)
	{
		return -1;
	}

	pthread_mutex_lock(&e->mutex);
	conn->state = TCS_ENDING;
	pthread_cond_broadcast(&e->cond);
	pthread_mutex_unlock(&e->mutex);

	/*
	 * RFC 9174 6.1: no new transfer may begin once either end has sent a
	 * SESS_TERM, so whatever is still queued goes back to BP for the next
	 * session rather than being started on this one.  A transfer already
	 * under way is allowed to finish.
	 */
	tcpclv4TxStop(conn);

	if (term.flags & TMSG_TERM_FLAG_REPLY)
	{
		return 1; /* Our own termination was acknowledged. */
	}

	/*
	 * RFC 9174 6.1: an end that receives a SESS_TERM without having sent
	 * one answers it, repeating its content with the REPLY flag set.  That
	 * includes one this end's clock thread or shutdown has decided on but
	 * not yet written: it is answered here, and the SESS_TERM decided on
	 * is then not sent.
	 */
	switch (tcpclv4SendSessTerm(conn, term.reason, true))
	{
	case 0:
		/*
		 * Stay in the loop: the peer may still finish an in-progress
		 * transfer before it closes.
		 */
		return 0;

	case 1:
		/*
		 * This end's SESS_TERM was on the wire before the peer's
		 * arrived: the two crossed, and each end has sent the one it
		 * owes.
		 */
		return 1;

	default:
		return -1;
	}
}

/*
 * The message loop of an established session.  Returns true on a clean end,
 * false on failure.
 */
bool tcpclv4MessageLoop(struct Tcpclv4Conn *conn)
{
	struct Tcpclv4Engine *e = conn->owner;
	uint8_t		      type;
	int		      result;
	enum Tcpclv4Io	      io;

	/*
	 * Now that negotiation is over - and, with it, any handing off of the
	 * stream to the TLS layer - reads can run ahead of the field being
	 * parsed.
	 */
	tcpclv4ConnStartBuffering(conn);

	for (;;)
	{
		io = tcpclv4ConnRecv(conn, &type, 1);
		if (io != TCPCLV4_IO_OK)
		{
			/*
			 * TCPCLV4_IO_CLOSED is the peer closing; RFC 9174 6.1
			 * makes a close during a transfer a failure of that
			 * transfer, which the sender learns from the session
			 * going away.
			 */
			return io == TCPCLV4_IO_CLOSED &&
					conn->state == TCS_ENDING;
		}

		pthread_mutex_lock(&e->mutex);
		TCPCLV4_SET(conn->secSinceRx, 0);
		if (type != TMSG_KEEPALIVE)
		{
			TCPCLV4_SET(conn->secSinceData, 0);
		}

		pthread_mutex_unlock(&e->mutex);

		switch (type)
		{
		case TMSG_XFER_SEGMENT:
			if (!handleXferSegment(conn))
			{
				return false;
			}

			break;

		case TMSG_XFER_ACK:
			if (!handleXferAck(conn))
			{
				return false;
			}

			break;

		case TMSG_XFER_REFUSE:
			if (!handleXferRefuse(conn))
			{
				return false;
			}

			break;

		case TMSG_KEEPALIVE:
			tcpclv4Count(conn, TCPCLV4_CTR_KEEPALIVE_RX, 1, 0);
			break;

		case TMSG_MSG_REJECT:
		{
			uint8_t rejectedType;

			/*
			 * RFC 9174 5.1.2: a MSG_REJECT is never answered with
			 * a MSG_REJECT - two ends that did so would reject one
			 * another for as long as the connection lasted - so
			 * this reports it and decides what the session can
			 * still do.
			 */
			if (!tcpclv4RecvMsgReject(conn, &rejectedType))
			{
				return false;
			}

			if (rejectedType == TMSG_XFER_SEGMENT ||
					rejectedType == TMSG_XFER_ACK ||
					rejectedType == TMSG_SESS_INIT)
			{
				/*
				 * The peer has rejected the machinery
				 * transfers run on, so the two ends no longer
				 * agree about the state of this session and no
				 * message will bring them back into step.  End
				 * it cleanly: the outstanding transfers are
				 * reported to BP as unsent and offered again
				 * on the next session.
				 */
				writeMemoNote("[?] tcpclv4 ending a session"
					      " whose transfers were rejected"
					      " by",
						conn->peerName);
				if (!startTermination(conn, TMSG_TERM_UNKNOWN))
				{
					return false;
				}
			}

			break;
		}

		case TMSG_SESS_TERM:
			result = handleSessTerm(conn);
			if (result != 0)
			{
				return result > 0;
			}

			break;

		case TMSG_SESS_INIT:
			/*
			 * RFC 9174 5.1.2: a SESS_INIT after the session is
			 * established is "Message Unexpected".
			 */
			(void) tcpclv4SendMsgReject(conn,
					TMSG_REJECT_UNEXPECTED, type);
			return false;

		default:
			/*
			 * RFC 9174 5.1.2: an unknown message type is rejected
			 * and the connection closed.
			 */
			(void) tcpclv4SendMsgReject(conn,
					TMSG_REJECT_TYPE_UNKNOWN, type);
			return false;
		}
	}
}
