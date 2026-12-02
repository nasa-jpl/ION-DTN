// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4io.c: message-level I/O for the TCPCLv4 session engine.
 *
 * Everything that puts octets on a session, or takes them off, without
 * interpreting them: the framing reads and writes (plain socket or TLS record),
 * the socket options a TCPCL connection wants, and the encoders for the short
 * session messages whose whole content is known at the call site.
 *
 * RFC 9174 5.2.4 makes a TCPCL message indivisible, so every writer here takes
 * the session's sendMutex for the duration of one message.  Reads are the other
 * way round - a message is taken apart a field at a time - so an established
 * session reads through a buffer that one stream read fills.
 */

// clang-format off
#include "platform.h" /* First: its feature-test macros. */
// clang-format on

#include <errno.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include "ion.h"
#include "tcpclv4.h"
#include "tcpclv4msg.h"
#include "tcpclv4sessint.h"
#include "tcpclv4session.h"
#include "tcpclv4tls.h"

/*
 * Read exactly len octets off the stream itself, bypassing the buffer.
 * Returns TCPCLV4_IO_OK, TCPCLV4_IO_CLOSED at end of stream, or
 * TCPCLV4_IO_ERROR on failure.
 */
static enum Tcpclv4Io connRecvExactly(struct Tcpclv4Conn *conn, void *into,
		size_t len)
{
	char *cursor = (char *) into;

	if (conn->tls != NULL)
	{
		size_t got = 0;

		while (got < len)
		{
			int n = tcpclv4TlsRecv(conn->tls, cursor + got,
					len - got);

			if (n < 0)
			{
				return TCPCLV4_IO_ERROR;
			}

			if (n == 0)
			{
				return TCPCLV4_IO_CLOSED;
			}

			tcpclv4Count(conn, TCPCLV4_CTR_WIRE_RX, 1, (uvast) n);
			got += (size_t) n;
		}

		return TCPCLV4_IO_OK;
	}

	{
		int got = itcp_recv(&conn->sock, cursor, (int) len);

		if (got < 0)
		{
			return TCPCLV4_IO_ERROR;
		}

		if (got == 0)
		{
			return TCPCLV4_IO_CLOSED;
		}

		tcpclv4Count(conn, TCPCLV4_CTR_WIRE_RX, 1, (uvast) got);
		return TCPCLV4_IO_OK;
	}
}

/*
 * One read on the stream, taking however much the peer has ready into `into`
 * (capacity cap) and setting *got to the count.
 * Returns TCPCLV4_IO_OK (got > 0), TCPCLV4_IO_CLOSED at end of stream, or
 * TCPCLV4_IO_ERROR on failure.  The end-of-stream mapping follows itcp_recv,
 * which reports an interrupted or reset socket as an orderly end of stream
 * rather than as a failure.
 */
static enum Tcpclv4Io connRecvSome(struct Tcpclv4Conn *conn, void *into,
		size_t cap, size_t *got)
{
	int n;

	if (conn->tls != NULL)
	{
		n = tcpclv4TlsRecv(conn->tls, into, cap);
	}
	else if (conn->sock == -1) /* Socket has been closed. */
	{
		return TCPCLV4_IO_CLOSED;
	}
	else
	{
		n = recv(conn->sock, into, (int) cap, 0);
		if (n < 0)
		{
			switch (errno)
			{
			case EINTR: /* Shutdown. */
			case EBADF:
			case ECONNRESET:
				return TCPCLV4_IO_CLOSED;

			default:
				putSysErrmsg("tcpclv4: recv() error on TCP"
					     " socket",
						NULL);
				return TCPCLV4_IO_ERROR;
			}
		}
	}

	if (n < 0) /* A TLS read failed. */
	{
		return TCPCLV4_IO_ERROR;
	}

	if (n == 0)
	{
		return TCPCLV4_IO_CLOSED;
	}

	tcpclv4Count(conn, TCPCLV4_CTR_WIRE_RX, 1, (uvast) n);
	*got = (size_t) n;
	return TCPCLV4_IO_OK;
}

/*
 * Turn on read-ahead for this session.  This is safe only once the session is
 * established: up to that point the stream may hand off to the TLS layer
 * immediately after the contact header, and an octet read ahead into this
 * buffer is an octet the TLS layer never sees.
 */
void tcpclv4ConnStartBuffering(struct Tcpclv4Conn *conn)
{
	if (conn->rxBuf != NULL)
	{
		return;
	}

	conn->rxBuf = MTAKE(TCPCLV4_RXBUF_SIZE);
	if (conn->rxBuf == NULL)
	{
		/*
		 * Not fatal: the session goes on reading a protocol field at a
		 * time, just more expensively.
		 */
		writeMemoNote("[?] tcpclv4: no memory for a receive buffer;"
			      " reading unbuffered from",
				conn->peerName);
		return;
	}

	conn->rxBufLen = 0;
	conn->rxBufOff = 0;
}

/*
 * Receive exactly len octets.  Returns TCPCLV4_IO_OK, TCPCLV4_IO_CLOSED if the
 * peer closed the connection at a message boundary, or TCPCLV4_IO_ERROR on
 * failure.  Only the receiver thread reads.
 *
 * A TCPCL message is read out a field at a time - an XFER_SEGMENT header alone
 * costs five calls - so once the session is established the reads are served
 * from a buffer that one stream read fills. That also picks up whatever
 * followed the message in the same segment, which is where pipelined
 * acknowledgments arrive.
 */
enum Tcpclv4Io tcpclv4ConnRecv(struct Tcpclv4Conn *conn, void *into, size_t len)
{
	char  *cursor = (char *) into;
	size_t got = 0;
	size_t avail;

	if (conn->rxBuf == NULL) /* Not buffered (yet). */
	{
		return connRecvExactly(conn, into, len);
	}

	avail = conn->rxBufLen - conn->rxBufOff;
	if (avail > 0)
	{
		got = (avail < len ? avail : len);
		memcpy(cursor, conn->rxBuf + conn->rxBufOff, got);
		conn->rxBufOff += got;
		if (got == len)
		{
			return TCPCLV4_IO_OK;
		}
	}

	/*
	 * A bulk remainder - a segment payload - is read straight into the
	 * caller's memory instead of being copied twice.
	 */
	if (len - got >= TCPCLV4_RXBUF_DIRECT)
	{
		enum Tcpclv4Io io =
				connRecvExactly(conn, cursor + got, len - got);

		if (io == TCPCLV4_IO_OK)
		{
			return TCPCLV4_IO_OK;
		}

		/*
		 * A stream that ends part way through a message truncated it;
		 * that is a failure, not a clean close.
		 */
		return (got > 0 && io == TCPCLV4_IO_CLOSED) ? TCPCLV4_IO_ERROR :
							      io;
	}

	while (got < len)
	{
		size_t	       want;
		size_t	       n = 0;
		enum Tcpclv4Io io = connRecvSome(conn, conn->rxBuf,
				TCPCLV4_RXBUF_SIZE, &n);

		if (io != TCPCLV4_IO_OK)
		{
			return (got > 0 && io == TCPCLV4_IO_CLOSED) ?
					TCPCLV4_IO_ERROR :
					io;
		}

		conn->rxBufLen = n;
		want = (len - got < n ? len - got : n);
		memcpy(cursor + got, conn->rxBuf, want);
		conn->rxBufOff = want;
		got += want;
	}

	return TCPCLV4_IO_OK;
}

/*
 * Send len octets as one indivisible unit.  RFC 9174 5.2.4 notes that a TCPCL
 * message cannot be cut short or preempted by another, so every writer takes
 * sendMutex for the whole message.  Returns true on success, false on failure.
 */
static bool connSendLocked(struct Tcpclv4Conn *conn, const void *data, size_t len)
{
	if (conn->tls != NULL)
	{
		return tcpclv4TlsSend(conn->tls, data, len);
	}

	return itcp_send(&conn->sock, data, (int) len) == (int) len;
}

bool tcpclv4ConnSend(struct Tcpclv4Conn *conn, const void *data, size_t len)
{
	bool result;

	pthread_mutex_lock(&conn->sendMutex);
	result = connSendLocked(conn, data, len);
	pthread_mutex_unlock(&conn->sendMutex);
	if (result)
	{
		TCPCLV4_SET(conn->secSinceTx, 0);
		tcpclv4Count(conn, TCPCLV4_CTR_WIRE_TX, 1, (uvast) len);
	}

	return result;
}

/*
 * Send a sequence of buffers as one write.  Handing a segment's header and its
 * payload to the kernel separately is what makes a TCPCL sender pay Nagle's
 * small-write penalty on every segment: the header goes out alone and the
 * payload then waits for its acknowledgment. A single writev - or, under TLS,
 * a single corked record - keeps a run of segments in one write.  Caller holds
 * sendMutex.
 */
static bool connSendIovLocked(struct Tcpclv4Conn *conn, struct iovec *iov,
		size_t count, size_t remaining)
{
	size_t i;

	if (conn->tls != NULL)
	{
		bool result = true;

		tcpclv4TlsCork(conn->tls);
		for (i = 0; i < count; i++)
		{
			if (iov[i].iov_len == 0)
			{
				continue;
			}

			if (!tcpclv4TlsSend(conn->tls, iov[i].iov_base,
					    iov[i].iov_len))
			{
				result = false;
				break;
			}
		}

		if (!tcpclv4TlsUncork(conn->tls))
		{
			result = false;
		}

		return result;
	}

	while (remaining > 0)
	{
		ssize_t sent = writev(conn->sock, iov, (int) count);

		if (sent < 0)
		{
			if (errno == EINTR)
			{
				continue;
			}

			return false;
		}

		remaining -= (size_t) sent;
		if (remaining == 0)
		{
			return true;
		}

		/*
		 * A partial write: drop the octets already sent and go round
		 * again with what is left.
		 */
		while (sent > 0 && (size_t) sent >= iov[0].iov_len)
		{
			sent -= iov[0].iov_len;
			iov++;
			count--;
			if (count == 0)
			{
				return true;
			}
		}

		if (sent > 0)
		{
			iov[0].iov_base = (void *) ((char *) iov[0].iov_base +
					sent);
			iov[0].iov_len -= (size_t) sent;
		}
	}

	return true;
}

bool tcpclv4ConnSendIov(struct Tcpclv4Conn *conn, struct iovec *iov, size_t count)
{
	size_t total = 0;
	size_t i;

	if (count == 0)
	{
		return true;
	}

	for (i = 0; i < count; i++)
	{
		total += iov[i].iov_len;
	}

	if (!connSendIovLocked(conn, iov, count, total))
	{
		return false;
	}

	tcpclv4Count(conn, TCPCLV4_CTR_WIRE_TX, 1, (uvast) total);
	return true;
}

/*
 * Select the TCP congestion control named with -G on a socket.  Linux and
 * FreeBSD have TCP_CONGESTION; where it is missing, -G cannot be honoured.
 * Returns true (also when -G was not given), or false with errno set.
 */
bool tcpclv4SetCongestion(const struct Tcpclv4Config *cfg, int sock)
{
	if (cfg->congestion[0] == '\0')
	{
		return true;
	}

#ifdef TCP_CONGESTION
	return setsockopt(sock, IPPROTO_TCP, TCP_CONGESTION, cfg->congestion,
			       (socklen_t) strlen(cfg->congestion)) == 0;
#else
	errno = ENOPROTOOPT;
	return false;
#endif
}

/*
 * Settings every TCPCL socket wants: TCP_NODELAY, because a TCPCL sender
 * alternates a small header with a large payload and Nagle would hold each
 * header until the previous write was acknowledged, and the operator's socket
 * buffer sizes and congestion control when they asked for them.
 */
void tcpclv4TuneSocket(const struct Tcpclv4Config *cfg, int sock)
{
	int on = 1;

	(void) setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));

	if (cfg->rcvBufSize > 0)
	{
		int size = cfg->rcvBufSize;

		(void) setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &size,
				sizeof(size));
	}

	if (cfg->sndBufSize > 0)
	{
		int size = cfg->sndBufSize;

		(void) setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &size,
				sizeof(size));
	}

	/* Known to work: tcpclv4EngineStart tried it on its own socket. */
	(void) tcpclv4SetCongestion(cfg, sock);
}

/*
 * Mark a session dead and wake everybody waiting on it.  The socket is shut
 * down rather than closed so that a blocked reader returns while the
 * descriptor stays valid until the session is reaped.
 */
void tcpclv4ConnFail(struct Tcpclv4Conn *conn)
{
	struct Tcpclv4Engine *e = conn->owner;

	pthread_mutex_lock(&e->mutex);
	conn->failed = true;
	pthread_cond_broadcast(&e->cond);
	pthread_mutex_unlock(&e->mutex);
	if (conn->sock != -1)
	{
		(void) shutdown(conn->sock, SHUT_RDWR);
	}
}

/* Message reception */

/*
 * Names for the log, so that a rejection or a refusal says what it was rather
 * than a bare number.
 */
static const char *rejectReasonName(uint8_t reason)
{
	switch (reason)
	{
	case TMSG_REJECT_TYPE_UNKNOWN:
		return "message type unknown";

	case TMSG_REJECT_UNSUPPORTED:
		return "message unsupported";

	case TMSG_REJECT_UNEXPECTED:
		return "message unexpected";

	default:
		return "unknown reason";
	}
}

const char *tcpclv4RefuseReasonName(uint8_t reason)
{
	switch (reason)
	{
	case TMSG_REFUSE_COMPLETED:
		return "already completed";

	case TMSG_REFUSE_NO_RESOURCES:
		return "no resources";

	case TMSG_REFUSE_RETRANSMIT:
		return "retransmit";

	case TMSG_REFUSE_NOT_ACCEPTABLE:
		return "not acceptable";

	case TMSG_REFUSE_EXT_FAILURE:
		return "extension failure";

	case TMSG_REFUSE_SESS_TERM:
		return "session terminating";

	default:
		return "unknown reason";
	}
}

const char *tcpclv4MsgTypeName(uint8_t type)
{
	switch (type)
	{
	case TMSG_XFER_SEGMENT:
		return "XFER_SEGMENT";

	case TMSG_XFER_ACK:
		return "XFER_ACK";

	case TMSG_XFER_REFUSE:
		return "XFER_REFUSE";

	case TMSG_KEEPALIVE:
		return "KEEPALIVE";

	case TMSG_SESS_TERM:
		return "SESS_TERM";

	case TMSG_MSG_REJECT:
		return "MSG_REJECT";

	case TMSG_SESS_INIT:
		return "SESS_INIT";

	default:
		return "message of unknown type";
	}
}

/*
 * Read the rest of an inbound MSG_REJECT, whose type octet the caller has
 * already taken off the stream, and say what it was.
 *
 * RFC 9174 5.1.2 forbids answering a MSG_REJECT with a MSG_REJECT - two
 * implementations that did so would reject each other for as long as the
 * connection lasted - so this only reports.  Returns true with *rejectedType
 * set, or false when the message could not be read.
 */
bool tcpclv4RecvMsgReject(struct Tcpclv4Conn *conn, uint8_t *rejectedType)
{
	struct Tcpclv4MsgReject rej;
	uint8_t			buf[3];
	char			txt[512];
	size_t			consumed;

	buf[0] = TMSG_MSG_REJECT;
	if (tcpclv4ConnRecv(conn, buf + 1, 2) != TCPCLV4_IO_OK)
	{
		return false;
	}

	if (tcpclv4MsgDecodeMsgReject(buf, 3, &rej, &consumed) !=
			TCPCLV4_DECODE_OK)
	{
		return false;
	}

	*rejectedType = rej.rejectedType;
	tcpclv4Count(conn, TCPCLV4_CTR_REJECT_RX, 1, 0);
	isprintf(txt, sizeof(txt),
			"[?] tcpclv4 got MSG_REJECT from '%s': %s, rejecting"
			" our %s.",
			conn->peerName, rejectReasonName(rej.reason),
			tcpclv4MsgTypeName(rej.rejectedType));
	writeMemo(txt);
	return true;
}

/* Message transmission */

bool tcpclv4SendKeepalive(struct Tcpclv4Conn *conn)
{
	uint8_t buf[1];
	size_t	len;

	if (!tcpclv4MsgEncodeKeepalive(buf, sizeof(buf), &len) ||
			!tcpclv4ConnSend(conn, buf, len))
	{
		return false;
	}

	tcpclv4Count(conn, TCPCLV4_CTR_KEEPALIVE_TX, 1, 0);
	return true;
}

/*
 * RFC 9174 6.1 has each end send one SESS_TERM: its own, or the REPLY to the
 * peer's when that came first.  Which came first is settled here, under
 * sendMutex, by whether this end's has been written - not by whether some
 * thread has decided to write it - so that the clock thread ending an idle
 * session, the receiver answering the peer and the engine shutting down cannot
 * each take the other to have sent it.
 */
int tcpclv4SendSessTerm(struct Tcpclv4Conn *conn, uint8_t reason, bool reply)
{
	struct Tcpclv4SessTerm term;
	uint8_t		       buf[3];
	size_t		       len;
	bool		       sent;

	memset(&term, 0, sizeof(term));
	term.flags = reply ? TMSG_TERM_FLAG_REPLY : 0;
	term.reason = reason;
	if (!tcpclv4MsgEncodeSessTerm(buf, sizeof(buf), &term, &len))
	{
		return -1;
	}

	pthread_mutex_lock(&conn->sendMutex);
	if (conn->termSent)
	{
		pthread_mutex_unlock(&conn->sendMutex);
		return 1;
	}

	sent = connSendLocked(conn, buf, len);
	conn->termSent = true;
	pthread_mutex_unlock(&conn->sendMutex);
	writeMemoNote("[i] tcpclv4 sending SESS_TERM to", conn->peerName);
	if (sent)
	{
		TCPCLV4_SET(conn->secSinceTx, 0);
		tcpclv4Count(conn, TCPCLV4_CTR_WIRE_TX, 1, (uvast) len);
	}

	return sent ? 0 : -1;
}

bool tcpclv4SendMsgReject(struct Tcpclv4Conn *conn, uint8_t reason,
		uint8_t rejectedType)
{
	struct Tcpclv4MsgReject rej;
	uint8_t			buf[3];
	size_t			len;

	memset(&rej, 0, sizeof(rej));
	rej.reason = reason;
	rej.rejectedType = rejectedType;
	if (!tcpclv4MsgEncodeMsgReject(buf, sizeof(buf), &rej, &len))
	{
		return false;
	}

	writeMemoNote("[?] tcpclv4 sending MSG_REJECT to", conn->peerName);
	if (!tcpclv4ConnSend(conn, buf, len))
	{
		return false;
	}

	tcpclv4Count(conn, TCPCLV4_CTR_REJECT_TX, 1, 0);
	return true;
}

bool tcpclv4SendXferAck(struct Tcpclv4Conn *conn, uint8_t flags,
		uint64_t transferId, uint64_t ackLength)
{
	struct Tcpclv4XferAck ack;
	uint8_t		      buf[18];
	size_t		      len;

	memset(&ack, 0, sizeof(ack));
	ack.flags = flags; /* RFC 9174 5.2.3: echo the segment's flags. */
	ack.transferId = transferId;
	ack.ackLength = ackLength;
	if (!tcpclv4MsgEncodeXferAck(buf, sizeof(buf), &ack, &len))
	{
		return false;
	}

	return tcpclv4ConnSend(conn, buf, len);
}

bool tcpclv4SendXferRefuse(struct Tcpclv4Conn *conn, uint8_t reason,
		uint64_t transferId)
{
	struct Tcpclv4XferRefuse refuse;
	uint8_t			 buf[10];
	size_t			 len;

	memset(&refuse, 0, sizeof(refuse));
	refuse.reason = reason;
	refuse.transferId = transferId;
	if (!tcpclv4MsgEncodeXferRefuse(buf, sizeof(buf), &refuse, &len))
	{
		return false;
	}

	return tcpclv4ConnSend(conn, buf, len);
}
