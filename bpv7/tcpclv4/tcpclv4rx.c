// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4rx.c: the receive path of the TCPCLv4 session engine.
 *
 * Runs on each session's receiver thread once the
 * session is established: reassembles the XFER_SEGMENT
 * sequence of one transfer (RFC 9174 5.2.2) into a
 * bundle and hands it to the caller's receiver, and
 * handles the messages that arrive alongside -
 * XFER_ACK, XFER_REFUSE, KEEPALIVE, SESS_TERM.
 *
 * The reassembly state of a session belongs to this
 * thread alone; the clock thread only reads rxActive.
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
 * Take a session's two acquisition windows - the one this thread
 * fills and the one the delivery thread hands to BP - each the whole
 * acquisition window, so that the memory a session receives in is
 * fixed from the start.  Called once the session is negotiated and
 * before it is established, so that a node short of working memory
 * turns the session down rather than failing it part way through a
 * transfer.  Returns 0, or -1 when either window cannot be had (the
 * session's teardown releases the other).
 */

int tcpclv4RxAllocWindows(Tcpclv4Conn *conn)
{
	int size = conn->owner->cfg.acqWindow;

	conn->rxWindow = MTAKE(size);
	conn->dlvWindow = MTAKE(size);
	return (conn->rxWindow == NULL || conn->dlvWindow == NULL) ? -1 : 0;
}

/*
 * Acknowledgments have to reach the peer in transfer order, and the
 * END segment's is sent by the delivery thread once BP has the
 * bundle.  So anything this thread sends about a transfer waits for
 * the hand-off to drain first.  For the common single-segment
 * transfer that costs nothing: this thread sends no acknowledgment
 * at all, and goes straight on to read the next transfer while BP
 * acquires the last one.
 */

static int rxAwaitDelivery(Tcpclv4Conn *conn)
{
	struct timespec waitStart;
	int		waited = 0;
	int		bad;

	/*
	 * Only the last window of a transfer makes the delivery
	 * thread write anything, so only that one has to be waited
	 * for.  A window in the middle of a transfer is acquired
	 * while this thread reads on, which is what keeps a
	 * multi-segment transfer pipelined.
	 */

	pthread_mutex_lock(&conn->dlvMutex);
	while (conn->dlvPending && conn->dlvLast && !conn->dlvStopped &&
			!conn->dlvFailed)
	{
		if (!waited)
		{
			clock_gettime(CLOCK_MONOTONIC, &waitStart);
			waited = 1;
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

	return bad ? -1 : 0;
}

static int rxSendAck(Tcpclv4Conn *conn, uint8_t flags, uint64_t transferId,
		uint64_t ackLength)
{
	return rxAwaitDelivery(conn) < 0 ?
			-1 :
			tcpclv4SendXferAck(conn, flags, transferId, ackLength);
}

static int rxSendRefuse(Tcpclv4Conn *conn, uint8_t reason, uint64_t transferId)
{
	tcpclv4Count(conn, TCPCLV4_CTR_RX_REFUSED, 1, (uvast) conn->rxLen);
	tcpclv4CountRefusal(conn, 0, reason);
	return rxAwaitDelivery(conn) < 0 ?
			-1 :
			tcpclv4SendXferRefuse(conn, reason, transferId);
}

/*
 * Hand one window of the transfer to the delivery thread, which
 * acquires it into BP - beginning the transfer on the first window,
 * ending and acknowledging it on the last.  The buffers are swapped
 * rather than copied, so this thread goes on filling the one the
 * delivery thread has just emptied.
 *
 * last says this window ends the transfer; cancel abandons a
 * transfer already begun, so that BP releases what it has taken.
 */

static int handOverWindow(Tcpclv4Conn *conn, uint64_t transferId, uint8_t flags,
		int last, int cancel)
{
	unsigned char  *buf;
	struct timespec waitStart;
	int		waited = 0;

	/*
	 * Waiting here is BP's backpressure reaching the peer: the
	 * delivery thread is still acquiring the last window.
	 */

	pthread_mutex_lock(&conn->dlvMutex);
	while (conn->dlvPending && !conn->dlvStopped && !conn->dlvFailed)
	{
		if (!waited)
		{
			clock_gettime(CLOCK_MONOTONIC, &waitStart);
			waited = 1;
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
		return -1;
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
	conn->dlvPending = 1;
	conn->rxWinLen = 0;
	conn->rxBegun = (last || cancel) ? 0 : 1;
	pthread_cond_broadcast(&conn->dlvCond);
	pthread_mutex_unlock(&conn->dlvMutex);
	return 0;
}

/*
 * Flush the window if it holds anything, or if this is the end of the
 * transfer (an empty last window still ends it).
 */

static int rxFlush(Tcpclv4Conn *conn, uint64_t transferId, uint8_t flags, int last)
{
	if (conn->rxWinLen == 0 && !last && conn->rxBegun)
	{
		return 0;
	}

	return handOverWindow(conn, transferId, flags, last, 0);
}

/*
 * Abandon a transfer the delivery thread has begun.  A transfer that
 * never reached it - refused at its first segment - needs nothing.
 */

static int rxAbandon(Tcpclv4Conn *conn, uint64_t transferId)
{
	conn->rxWinLen = 0;
	if (!conn->rxBegun)
	{
		return 0;
	}

	return handOverWindow(conn, transferId, 0, 0, 1);
}

/*
 * Mark the transfer in progress refused.  RFC 9174 5.2.4 has the
 * sender stop where it is - "the receiver does not receive a segment
 * with the END flag set to 1 for the aborted bundle" - so a refused
 * transfer is no longer one this session is receiving, and the idle
 * timer must not be held open by it.  Its ID is remembered, because
 * segments of it already on the wire are still to be refused rather
 * than rejected.
 */

static void rxRefuse(Tcpclv4Conn *conn)
{
	Tcpclv4Engine *e = conn->owner;

	conn->rxRefused = 1;
	pthread_mutex_lock(&e->mutex);
	TCPCLV4_SET(conn->rxActive, 0);
	pthread_mutex_unlock(&e->mutex);
}

/*
 * Read and discard len octets, to stay in sync with the message
 * stream while a transfer is being refused.
 */

static int drainOctets(Tcpclv4Conn *conn, uint64_t len)
{
	unsigned char scratch[4096];

	while (len > 0)
	{
		int chunk = (len > sizeof scratch ? (int) sizeof scratch :
						    (int) len);

		if (tcpclv4ConnRecv(conn, scratch, chunk) != chunk)
		{
			return -1;
		}

		len -= chunk;
	}

	return 0;
}

/*
 * Read one XFER_SEGMENT header (whose length varies with the START
 * flag) into buf and decode it.  Returns 0 on success, -1 on
 * failure.
 */

static int recvXferSegmentHdr(Tcpclv4Conn *conn, uint8_t *buf, size_t cap,
		Tcpclv4XferSegment *seg)
{
	uint32_t extLen = 0;
	int	 off;

	buf[0] = TMSG_XFER_SEGMENT;
	if (tcpclv4ConnRecv(conn, buf + 1, 9) != 9) /* flags + Transfer ID. */
	{
		return -1;
	}

	off = 10;
	if (buf[1] & TMSG_FLAG_START)
	{
		if (tcpclv4ConnRecv(conn, buf + off, 4) != 4)
		{
			return -1;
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
			return -1;
		}

		if (extLen > 0)
		{
			if (tcpclv4ConnRecv(conn, buf + off, extLen) !=
					(int) extLen)
			{
				return -1;
			}

			off += extLen;
		}
	}

	if (tcpclv4ConnRecv(conn, buf + off, 8) != 8) /* Data length. */
	{
		return -1;
	}

	off += 8;
	if ((size_t) off > cap ||
			tcpclv4MsgDecodeXferSegmentHdr(buf, off, seg) != off)
	{
		writeMemoNote("[?] tcpclv4 got a malformed XFER_SEGMENT from",
				conn->peerName);
		return -1;
	}

	return 0;
}

/*
 * Non-zero when the segment carries a transfer extension item that is
 * both unknown to us (all of them are) and marked CRITICAL, which
 * RFC 9174 5.2.5 answers with XFER_REFUSE "Extension Failure".
 */

static int segmentHasCriticalExt(const Tcpclv4XferSegment *seg)
{
	Tcpclv4ExtItem item;
	size_t	       off = 0;
	int	       rc;

	while ((rc = tcpclv4MsgNextExtItem(seg->xferExt, seg->xferExtLen, &off,
				&item)) == 1)
	{
		if (item.flags & TMSG_EXT_CRITICAL)
		{
			return 1;
		}
	}

	return rc < 0 ? 1 : 0;
}

static int handleXferSegment(Tcpclv4Conn *conn)
{
	Tcpclv4Engine	  *e = conn->owner;
	Tcpclv4XferSegment seg;
	uint8_t		   hdr[32 + TCPCLV4_MAX_EXT_LEN];
	int		   dataLen;

	if (recvXferSegmentHdr(conn, hdr, sizeof(hdr), &seg) < 0)
	{
		return -1;
	}

	tcpclv4Count(conn, TCPCLV4_CTR_SEG_RX, 1, (uvast) seg.dataLength);

	/*
	 * RFC 9174 4.6: the peer must honour the Segment MRU we
	 * advertised.  An oversized segment cannot be drained safely
	 * (its length is attacker-chosen), so end the session.
	 */

	if (seg.dataLength > (uint64_t) e->cfg.segmentMru)
	{
		writeMemoNote("[?] tcpclv4 got a segment larger than the"
			      " advertised Segment MRU from",
				conn->peerName);
		oK(tcpclv4SendSessTerm(conn, TMSG_TERM_RESOURCE_EXHAUSTION, 0));
		return -1;
	}

	dataLen = (int) seg.dataLength;

	if (seg.flags & TMSG_FLAG_START)
	{
		if (TCPCLV4_GET(conn->rxActive))
		{
			/*
			 * RFC 9174 5.2.2 forbids interleaving
			 * transfers within one session.
			 */

			writeMemoNote("[?] tcpclv4 got interleaved transfers"
				      " from",
					conn->peerName);
			oK(tcpclv4SendMsgReject(conn, TMSG_REJECT_UNEXPECTED,
					TMSG_XFER_SEGMENT));
			return -1;
		}

		pthread_mutex_lock(&e->mutex);
		TCPCLV4_SET(conn->rxActive, 1);
		pthread_mutex_unlock(&e->mutex);
		conn->rxId = seg.transferId;
		conn->rxLen = 0;
		conn->rxWinLen = 0;
		conn->rxBegun = 0;
		conn->rxRefused = 0;

		if (conn->state == TCS_ENDING)
		{
			/*
			 * RFC 9174 6.1: no new incoming transfer is
			 * accepted while the session is Ending.
			 */

			rxRefuse(conn);
			oK(rxSendRefuse(conn, TMSG_REFUSE_SESS_TERM,
					seg.transferId));
		}
		else if (segmentHasCriticalExt(&seg))
		{
			rxRefuse(conn);
			oK(rxSendRefuse(conn, TMSG_REFUSE_EXT_FAILURE,
					seg.transferId));
		}

		if (!conn->rxRefused)
		{
			/*
			 * RFC 9174 5.2.5.1: when the peer says how long
			 * the whole transfer is, an over-large one is
			 * refused here rather than part way through -
			 * before a single octet of it has been
			 * acquired.
			 */

			uint64_t total = 0;

			if (tcpclv4MsgFindXferLength(seg.xferExt,
					    seg.xferExtLen, &total) == 1 &&
					total > e->cfg.transferMru)
			{
				rxRefuse(conn);
				oK(rxSendRefuse(conn, TMSG_REFUSE_NO_RESOURCES,
						seg.transferId));
			}
		}
	}
	else
	{
		/*
		 * A refused transfer is no longer active, but its
		 * segments keep arriving until the sender notices
		 * (RFC 9174 5.2.4: "subsequent segments of the bundle
		 * SHALL also be refused"), so they are still its
		 * own rather than segments outside any transfer.
		 */

		if ((!TCPCLV4_GET(conn->rxActive) && !conn->rxRefused) ||
				seg.transferId != conn->rxId)
		{
			writeMemoNote("[?] tcpclv4 got a segment outside any"
				      " transfer from",
					conn->peerName);
			oK(tcpclv4SendMsgReject(conn, TMSG_REJECT_UNEXPECTED,
					TMSG_XFER_SEGMENT));
			return -1;
		}
	}

	/*
	 * RFC 9174 4.6: the whole transfer must fit the Transfer MRU
	 * we advertised; refuse (and drain) the rest if it does not.
	 */

	if (!conn->rxRefused && conn->rxLen + seg.dataLength > e->cfg.transferMru)
	{
		/*
		 * The transfer turned out longer than the peer said,
		 * or it said nothing; either way it does not fit the
		 * Transfer MRU we advertised (RFC 9174 4.6).  What has
		 * been acquired of it is released before the rest is
		 * drained.
		 */

		rxRefuse(conn);
		if (rxAbandon(conn, seg.transferId) < 0)
		{
			return -1;
		}

		oK(rxSendRefuse(conn, TMSG_REFUSE_NO_RESOURCES, seg.transferId));
	}

	if (conn->rxRefused)
	{
		if (drainOctets(conn, seg.dataLength) < 0)
		{
			return -1;
		}
	}
	else
	{
		int taken = 0;

		/*
		 * Read the segment into the window, handing the window
		 * over whenever it fills: what is read is bounded by
		 * the window, not by the size of the transfer.
		 */

		while (taken < dataLen)
		{
			int room = e->cfg.acqWindow - conn->rxWinLen;
			int piece;

			if (room <= 0)
			{
				if (rxFlush(conn, seg.transferId, seg.flags, 0) <
						0)
				{
					return -1;
				}

				continue;
			}

			piece = dataLen - taken;
			if (piece > room)
			{
				piece = room;
			}

			if (tcpclv4ConnRecv(conn, conn->rxWindow + conn->rxWinLen,
					    piece) != piece)
			{
				return -1;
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

			conn->rxRefused = 0;
			return 0;
		}

		if (conn->rxLen == 0)
		{
			/*
			 * RFC 9174 5.2.2: a transfer carries a bundle,
			 * and a bundle is never empty.  Handed to BP,
			 * an empty one fails an assertion in
			 * bpContinueAcq that by default aborts the
			 * whole daemon; refuse it instead.  None of it
			 * reached the delivery thread, which is handed
			 * a window only once one fills.
			 */

			writeMemoNote("[?] tcpclv4 got an empty transfer from",
					conn->peerName);
			oK(rxSendRefuse(conn, TMSG_REFUSE_NOT_ACCEPTABLE,
					seg.transferId));
			return 0;
		}

		/*
		 * RFC 9174 5.2.3 acknowledges a segment only once it
		 * has been processed, which for the last segment means
		 * BP has the bundle.  The delivery thread ends the
		 * transfer and sends that acknowledgment, so that the
		 * acquisition - an SDR transaction, and a wait for ZCO
		 * space when reception is congested - overlaps with
		 * reading whatever the peer sends next.
		 */

		return rxFlush(conn, seg.transferId, seg.flags, 1);
	}

	if (!conn->rxRefused)
	{
		/*
		 * The octets are received, and either acquired or in
		 * the window waiting to be; what the last segment's
		 * acknowledgment additionally promises - that BP has
		 * the bundle - is the delivery thread's to send.
		 */

		if (rxSendAck(conn, seg.flags, seg.transferId, conn->rxLen) < 0)
		{
			return -1;
		}
	}

	return 0;
}

static int handleXferAck(Tcpclv4Conn *conn)
{
	Tcpclv4Engine *e = conn->owner;
	Tcpclv4XferAck ack;
	uint8_t	       buf[18];
	Tcpclv4Xfer   *done = NULL;
	Tcpclv4Xfer   *head;
	int	       unexpected = 0;

	buf[0] = TMSG_XFER_ACK;
	if (tcpclv4ConnRecv(conn, buf + 1, 17) != 17)
	{
		return -1;
	}

	if (tcpclv4MsgDecodeXferAck(buf, 18, &ack) != 18)
	{
		return -1;
	}

	pthread_mutex_lock(&conn->txMutex);
	head = conn->txWindow;
	if (head == NULL || ack.transferId != head->transferId)
	{
		/*
		 * RFC 9174 5.2.2 keeps a session's transfers in
		 * sequence, so an acknowledgment can only be for the
		 * oldest one still outstanding.  5.1.2 names anything
		 * else a "Message Unexpected" case, which does not
		 * require closing the session.
		 */

		unexpected = 1;
	}
	else if (ack.ackLength <= conn->txAckedLen ||
			ack.ackLength > (uint64_t) head->length)
	{
		/*
		 * A cumulative length that does not advance, or that
		 * claims more than was sent, tells us nothing usable
		 * about the transfer; give up on it.
		 */

		unexpected = 1;
		head->refused = 1;
		done = tcpclv4TxFinished(conn, head);
	}
	else
	{
		conn->txAckedLen = ack.ackLength;
		if (conn->txAckedLen == (uint64_t) head->length)
		{
			head->acked = 1;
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
		oK(tcpclv4SendMsgReject(conn, TMSG_REJECT_UNEXPECTED,
				TMSG_XFER_ACK));
	}

	return 0;
}

static int handleXferRefuse(Tcpclv4Conn *conn)
{
	Tcpclv4Engine	 *e = conn->owner;
	Tcpclv4XferRefuse refuse;
	uint8_t		  buf[10];
	Tcpclv4Xfer	 *done = NULL;
	Tcpclv4Xfer	 *x;

	buf[0] = TMSG_XFER_REFUSE;
	if (tcpclv4ConnRecv(conn, buf + 1, 9) != 9)
	{
		return -1;
	}

	if (tcpclv4MsgDecodeXferRefuse(buf, 10, &refuse) != 10)
	{
		return -1;
	}

	tcpclv4CountRefusal(conn, 1, refuse.reason);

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
		 * The transmit thread stops sending the rest of a
		 * refused transfer when it next looks; whichever of
		 * the two lets go of it last retires it.
		 */

		x->refused = 1;

		/*
		 * RFC 9174 5.2.4: "Completed" says the receiver
		 * already has the whole bundle, and lets the sender
		 * consider the transfer done.  Reporting it as a
		 * failure instead would have BP offer the bundle
		 * again, and be refused again, for as long as the
		 * bundle lived.
		 */

		if (refuse.reason == TMSG_REFUSE_COMPLETED)
		{
			x->completed = 1;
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
		oK(tcpclv4SendMsgReject(conn, TMSG_REJECT_UNEXPECTED,
				TMSG_XFER_REFUSE));
	}

	return 0;
}

/* Delivery thread */

void *tcpclv4DeliveryThread(void *parm)
{
	Tcpclv4Conn   *conn = parm;
	Tcpclv4Engine *e = conn->owner;

	for (;;)
	{
		int failed;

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
		 * One window of a transfer: begin it if this is its
		 * first, acquire what the window holds, and - on its
		 * last - end it and acknowledge it.  RFC 9174 5.2.3
		 * acknowledges the last segment only once it has been
		 * fully processed, which for a transfer means BP has
		 * taken the bundle.
		 */

		failed = 0;
		if (conn->dlvCancel)
		{
			e->rx.cancel(conn->rx);
			conn->dlvAcquiring = 0;
		}
		else
		{
			if (conn->dlvFirst)
			{
				failed = (e->rx.begin(conn->rx) < 0);
				conn->dlvAcquiring = !failed;
			}

			if (!failed)
			{
				failed = (e->rx.append(conn->rx, conn->dlvWindow,
							  conn->dlvLen) < 0);
			}

			if (!failed && conn->dlvLast)
			{
				failed = (e->rx.end(conn->rx) < 0);
				conn->dlvAcquiring = 0;
				if (!failed)
				{
					tcpclv4Count(conn,
							TCPCLV4_CTR_RX_DELIVERED,
							1,
							(uvast) conn->dlvAckLen);
					failed = (tcpclv4SendXferAck(conn,
								  conn->dlvFlags,
								  conn->dlvId,
								  conn->dlvAckLen) <
							0);
				}
			}
		}

		pthread_mutex_lock(&conn->dlvMutex);
		conn->dlvPending = 0;
		if (failed)
		{
			conn->dlvFailed = 1;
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
	 * A transfer left part way in - the session died under it -
	 * is abandoned rather than left holding ZCO space for as long
	 * as the daemon runs.
	 */

	if (conn->dlvAcquiring)
	{
		e->rx.cancel(conn->rx);
		conn->dlvAcquiring = 0;
		tcpclv4Count(conn, TCPCLV4_CTR_RX_CANCELLED, 1,
				(uvast) conn->dlvAckLen);
	}

	writeErrmsgMemos();
	return NULL;
}

void tcpclv4DeliveryStop(Tcpclv4Conn *conn)
{
	if (!conn->hasDlvMutex)
	{
		return;
	}

	pthread_mutex_lock(&conn->dlvMutex);
	conn->dlvStopped = 1;
	pthread_cond_broadcast(&conn->dlvCond);
	pthread_mutex_unlock(&conn->dlvMutex);
}

/*
 * Begin ending the session (RFC 9174 6.1).  Once a SESS_TERM has been
 * sent, no new transfer may begin, so the transmit thread is stopped
 * here: a transfer already under way finishes, and anything still
 * queued is reported to BP as unsent, to be offered again over the
 * next session rather than started on this one.  Returns 0, or -1
 * when the SESS_TERM could not be sent.
 */

static int startTermination(Tcpclv4Conn *conn, uint8_t reason)
{
	Tcpclv4Engine *e = conn->owner;

	pthread_mutex_lock(&e->mutex);
	conn->state = TCS_ENDING;
	pthread_cond_broadcast(&e->cond);
	pthread_mutex_unlock(&e->mutex);

	tcpclv4TxStop(conn);
	return tcpclv4SendSessTerm(conn, reason, 0) < 0 ? -1 : 0;
}

/*
 * Returns 1 when the session is to be closed cleanly, 0 to keep
 * reading, -1 on failure.
 */

static int handleSessTerm(Tcpclv4Conn *conn)
{
	Tcpclv4Engine  *e = conn->owner;
	Tcpclv4SessTerm term;
	uint8_t		buf[3];

	buf[0] = TMSG_SESS_TERM;
	if (tcpclv4ConnRecv(conn, buf + 1, 2) != 2)
	{
		return -1;
	}

	if (tcpclv4MsgDecodeSessTerm(buf, 3, &term) != 3)
	{
		return -1;
	}

	pthread_mutex_lock(&e->mutex);
	conn->state = TCS_ENDING;
	pthread_cond_broadcast(&e->cond);
	pthread_mutex_unlock(&e->mutex);

	/*
	 * RFC 9174 6.1: no new transfer may begin once either end has
	 * sent a SESS_TERM, so whatever is still queued goes back to
	 * BP for the next session rather than being started on this
	 * one.  A transfer already under way is allowed to finish.
	 */

	tcpclv4TxStop(conn);

	if (term.flags & TMSG_TERM_FLAG_REPLY)
	{
		return 1; /* Our own termination was acknowledged. */
	}

	/*
	 * RFC 9174 6.1: an end that receives a SESS_TERM without having
	 * sent one answers it, repeating its content with the REPLY flag
	 * set.  That includes one this end's clock thread or shutdown
	 * has decided on but not yet written: it is answered here, and
	 * the SESS_TERM decided on is then not sent.
	 */

	switch (tcpclv4SendSessTerm(conn, term.reason, 1))
	{
	case 0:
		/*
		 * Stay in the loop: the peer may still finish an
		 * in-progress transfer before it closes.
		 */

		return 0;

	case 1:
		/*
		 * This end's SESS_TERM was on the wire before the
		 * peer's arrived: the two crossed, and each end has
		 * sent the one it owes.
		 */

		return 1;

	default:
		return -1;
	}
}

/*
 * The message loop of an established session.  Returns 0 on a clean
 * end, -1 on failure.
 */

int tcpclv4MessageLoop(Tcpclv4Conn *conn)
{
	Tcpclv4Engine *e = conn->owner;
	uint8_t	       type;
	int	       result;

	/*
	 * Now that negotiation is over - and, with it, any handing
	 * off of the stream to the TLS layer - reads can run ahead
	 * of the field being parsed.
	 */

	tcpclv4ConnStartBuffering(conn);

	for (;;)
	{
		result = tcpclv4ConnRecv(conn, &type, 1);
		if (result != 1)
		{
			/*
			 * 0 is the peer closing; RFC 9174 6.1 makes
			 * a close during a transfer a failure of that
			 * transfer, which the sender learns from the
			 * session going away.
			 */

			return result == 0 && conn->state == TCS_ENDING ? 0 : -1;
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
			if (handleXferSegment(conn) < 0)
			{
				return -1;
			}

			break;

		case TMSG_XFER_ACK:
			if (handleXferAck(conn) < 0)
			{
				return -1;
			}

			break;

		case TMSG_XFER_REFUSE:
			if (handleXferRefuse(conn) < 0)
			{
				return -1;
			}

			break;

		case TMSG_KEEPALIVE:
			tcpclv4Count(conn, TCPCLV4_CTR_KEEPALIVE_RX, 1, 0);
			break;

		case TMSG_MSG_REJECT:
		{
			uint8_t rejectedType;

			/*
			 * RFC 9174 5.1.2: a MSG_REJECT is never
			 * answered with a MSG_REJECT - two ends that
			 * did so would reject one another for as long
			 * as the connection lasted - so this reports
			 * it and decides what the session can still
			 * do.
			 */

			if (tcpclv4RecvMsgReject(conn, &rejectedType) < 0)
			{
				return -1;
			}

			if (rejectedType == TMSG_XFER_SEGMENT ||
					rejectedType == TMSG_XFER_ACK ||
					rejectedType == TMSG_SESS_INIT)
			{
				/*
				 * The peer has rejected the machinery
				 * transfers run on, so the two ends no
				 * longer agree about the state of this
				 * session and no message will bring them
				 * back into step.  End it cleanly: the
				 * outstanding transfers are reported to
				 * BP as unsent and offered again on the
				 * next session.
				 */

				writeMemoNote("[?] tcpclv4 ending a session"
					      " whose transfers were rejected"
					      " by",
						conn->peerName);
				if (startTermination(conn, TMSG_TERM_UNKNOWN) < 0)
				{
					return -1;
				}
			}

			break;
		}

		case TMSG_SESS_TERM:
			result = handleSessTerm(conn);
			if (result != 0)
			{
				return result < 0 ? -1 : 0;
			}

			break;

		case TMSG_SESS_INIT:
			/*
			 * RFC 9174 5.1.2: a SESS_INIT after the
			 * session is established is "Message
			 * Unexpected".
			 */

			oK(tcpclv4SendMsgReject(conn, TMSG_REJECT_UNEXPECTED,
					type));
			return -1;

		default:
			/*
			 * RFC 9174 5.1.2: an unknown message type is
			 * rejected and the connection closed.
			 */

			oK(tcpclv4SendMsgReject(conn, TMSG_REJECT_TYPE_UNKNOWN,
					type));
			return -1;
		}
	}
}
