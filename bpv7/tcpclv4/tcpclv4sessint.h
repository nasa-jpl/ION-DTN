// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4sessint.h: internal interface of the TCPCLv4 session engine.
 *
 * The engine is split across several translation units that share one session
 * object, so the types that would otherwise be private to tcpclv4session.c live
 * here.  Nothing outside the engine includes this header; the engine's public
 * interface is the much smaller tcpclv4session.h.
 *
 * The units are layered: tcpclv4io.c writes and reads whole messages on a
 * session, tcpclv4negotiate.c runs the contact and SESS_INIT exchange,
 * tcpclv4rx.c runs the message loop of an established session, tcpclv4tx.c
 * sends a bundle as a transfer, and tcpclv4session.c owns the session list and
 * the engine's threads.
 */

#ifndef TCPCLV4SESSINT_H
#define TCPCLV4SESSINT_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/uio.h>
#include <time.h>
#include "platform.h"
#include "sdrxn.h"
#include "tcpclv4.h"
#include "tcpclv4session.h"
#include "tcpclv4tls.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * An extension item list has to be buffered before it can be walked; RFC 9174
 * 4.8 asks extensions to avoid large data lengths, so a generous cap here is
 * also a defence against a hostile peer.
 */
#define TCPCLV4_MAX_EXT_LEN	  1024

/* Accept-loop poll interval; bounds shutdown latency. */
#define TCPCLV4_ACCEPT_POLL_MS	  500

/*
 * Reception is buffered once a session is established: the message stream is
 * then read in bufferfuls rather than a read per protocol field, which
 * collapses the five reads an XFER_SEGMENT header costs - together with any
 * acknowledgments that arrived behind it - into one.
 */
#define TCPCLV4_RXBUF_SIZE	  (64 * 1024)

/*
 * A read at least this large bypasses the buffer and lands directly in the
 * caller's memory, so a bulk segment payload is not copied twice.
 */
#define TCPCLV4_RXBUF_DIRECT	  4096

/*
 * Ceiling on how long a sender waits for a session to this node to become
 * usable - to finish negotiating, or to finish the transfer another sender is
 * running.  Waiting longer than this serves the bundle less well than letting
 * BP requeue it.
 */
#define TCPCLV4_CLAIM_TIMEOUT	  10

/*
 * Ceiling on how long a sender waits for room in a session's transmission
 * window.  The clock thread normally detects a dead peer much sooner, but a
 * session with KEEPALIVEs disabled has no such timer, so no sender is left
 * blocked indefinitely.
 */
#define TCPCLV4_XFER_TIMEOUT	  300

/*
 * Segments coalesced into a single write.  A peer that advertises a small
 * Segment MRU would otherwise cost one write per segment.
 */
#define TCPCLV4_TX_SEGS_PER_WRITE 16

/*
 * A session's second counters and its two activity flags are written by
 * whichever of its own threads sent or received something, and read by the
 * clock thread a second at a time.  The two never hold the same lock - a
 * sender holds sendMutex or txMutex, the clock thread holds the engine lock -
 * and taking the engine lock on every send to close that gap would serialise
 * the sends against it.  So they are read and written atomically instead.
 * Relaxed ordering is all this needs: nothing is published through these
 * fields, and the clock thread is entitled to a value one tick stale - it acts
 * on whole seconds.
 */
#define TCPCLV4_GET(field)	  __atomic_load_n(&(field), __ATOMIC_RELAXED)
#define TCPCLV4_SET(field, v) __atomic_store_n(&(field), (v), __ATOMIC_RELAXED)
#define TCPCLV4_BUMP(field) \
	((void) __atomic_fetch_add(&(field), 1, __ATOMIC_RELAXED))
#define TCPCLV4_ADD(field, n) \
	((void) __atomic_fetch_add(&(field), (n), __ATOMIC_RELAXED))

/*
 * What a session carries, counted as it happens.  Each tally is a count and a
 * byte total, kept for the whole of the session's life and only ever added to.
 * Senders, the session's transmit, receiver and delivery threads and the clock
 * thread all add to them, under different locks or none, so they are updated
 * atomically for the same reason as the second counters above (TCPCLV4_ADD,
 * TCPCLV4_GET).
 */
enum Tcpclv4Counter
{
	TCPCLV4_CTR_TX_QUEUED = 0, /* Bundles taken for transmission. */
	TCPCLV4_CTR_TX_SENT,	   /* Acknowledged whole, or "Completed". */
	TCPCLV4_CTR_TX_FAILED,	   /* Refused by the peer, or not written. */
	TCPCLV4_CTR_TX_UNSENT,	   /* Still queued as the session ended. */
	TCPCLV4_CTR_RX_DELIVERED,  /* Handed to BP. */
	TCPCLV4_CTR_RX_REFUSED,	   /* Refused here; bytes taken before. */
	TCPCLV4_CTR_RX_CANCELLED,  /* Cut short by the end of the session. */
	TCPCLV4_CTR_SEG_TX,	   /* XFER_SEGMENTs; bytes of payload. */
	TCPCLV4_CTR_SEG_RX,
	TCPCLV4_CTR_WIRE_TX,	   /* Writes; octets before TLS. */
	TCPCLV4_CTR_WIRE_RX,	   /* Reads; octets after TLS. */
	TCPCLV4_CTR_KEEPALIVE_TX,
	TCPCLV4_CTR_KEEPALIVE_RX,
	TCPCLV4_CTR_REJECT_TX,	   /* MSG_REJECT. */
	TCPCLV4_CTR_REJECT_RX,
	TCPCLV4_CTR_TALLIES	   /* Number of tallies (array dimension). */
};

/*
 * XFER_REFUSE reason codes counted one by one, RFC 9174 5.2.4: Unknown through
 * Session Terminating.  A code past those counts as Unknown.
 */
#define TCPCLV4_CTR_REASONS 7

struct Tcpclv4Tally
{
	uvast count;
	uvast bytes;
};

struct Tcpclv4Counters
{
	struct Tcpclv4Tally tally[TCPCLV4_CTR_TALLIES];
	uvast refusedByPeer[TCPCLV4_CTR_REASONS]; /* XFER_REFUSE received. */
	uvast refusedByUs[TCPCLV4_CTR_REASONS];	  /* XFER_REFUSE sent. */

	/*
	 * Time spent stalled, which says where a slow session's bottleneck is:
	 * a sender waiting for room in the transmission window is held up by
	 * the peer or the network, the receiver waiting on the delivery thread
	 * is held up by BP.
	 */
	uvast txWaits;
	uvast txWaitUsec;
	uvast dlvWaits;
	uvast dlvWaitUsec;
};

/*
 * TCPCL session states (the subset the engine acts on; RFC 9174 3.3 names
 * more, but they collapse to these for our purposes).
 */
enum Tcpclv4State
{
	TCS_NEGOTIATING = 0, /* Contact/TLS/SESS_INIT in progress. */
	TCS_ESTABLISHED = 1, /* SESS_INIT exchanged both ways. */
	TCS_ENDING = 2	     /* SESS_TERM sent or received. */
};

/*
 * One bundle being transmitted as one TCPCL transfer.  It is created when a
 * sender hands the bundle over and destroyed when its outcome has been
 * reported, and until then it sits on exactly one of the session's two
 * transmission lists.
 */
struct Tcpclv4Xfer
{
	struct Tcpclv4Xfer *next;
	SdrObject	    bundle;    /* Opaque to the engine. */
	vast		    length;
	uint64_t	    transferId;
	bool		    inFlight;  /* Transmit thread still holds it. */
	bool		    acked;     /* Peer acknowledged all of it. */
	bool		    refused;   /* Peer refused it, or it failed. */
	bool		    completed; /* Peer already had the bundle. */
};

/*
 * How a finished transfer is reported to BP.  Acknowledgment of the whole
 * length is the ordinary success; RFC 9174 5.2.4 gives one other, the
 * "Completed" refusal, which says the receiver already has the bundle and lets
 * the sender consider the transfer done rather than offering it again for as
 * long as the bundle lives.
 */
#define TCPCLV4_XFER_SUCCEEDED(x) \
	((x)->completed || ((x)->acked && !(x)->refused))

struct Tcpclv4Conn
{
	struct Tcpclv4Conn   *next;
	struct Tcpclv4Engine *owner;
	int		      sock;
	bool		      activeRole; /* true = we opened the connection. */
	struct Tcpclv4TlsConn *tls;	  /* NULL when TLS was not enabled. */
	enum Tcpclv4State      state;
	bool		       failed;
	bool		       receiverDone;
	bool		       hasReceiver;
	bool	  cleanClose;  /* Session ended by SESS_TERM exchange. */
	bool	  established; /* Set by the receiver thread. */
	time_t	  started;     /* When the connection was made. */
	pthread_t receiver;

	char peerName[TCPCLV4_MAX_HOST_LEN]; /* Duct name / peer address. */
	/* Numeric address, accepted sessions only. */
	char peerAddr[TCPCLV4_MAX_HOST_LEN];
	char peerNodeId[TCPCLV4_MAX_NODEID_LEN]; /* What the peer claims. */
	/* From the egress plan; empty when we accepted. */
	char dialNodeId[TCPCLV4_MAX_NODEID_LEN];
	/* The outduct name dialled; empty when we accepted. */
	char dialDuct[TCPCLV4_MAX_HOST_LEN];
	/* Node this session may carry bundles to; empty means inbound only. */
	char routeNodeId[TCPCLV4_MAX_NODEID_LEN];
	bool peerAuthenticated;	  /* Certificate chain validated. */
	bool nodeIdAuthenticated; /* NODE-ID matched (RFC 9174 4.4.4.3). */
	bool busy;		  /* Refuse: too many sessions open. */

	/* Negotiated session parameters (RFC 9174 4.7). */
	uint16_t keepalive;	   /* min of the two proposals, seconds. */
	uint64_t segmentMtu;	   /* = peer's Segment MRU. */
	uint64_t transferMtu;	   /* = peer's Transfer MRU. */

	pthread_mutex_t sendMutex; /* Serialises every socket write. */
	bool		hasSendMutex;

	/*
	 * This end's SESS_TERM is on the wire (RFC 9174 6.1), or failed on its
	 * way there; under sendMutex, which tcpclv4SendSessTerm holds across
	 * the test and the write.  The SESS_TERM a thread has decided on but
	 * not yet written counts for nothing: the receiver may have to answer
	 * the peer's first.
	 */
	bool termSent;

	/*
	 * Transmission.  A sender thread appends to txQueue and returns; this
	 * session's transmit thread moves each transfer to txWindow before it
	 * writes the transfer's first octet and leaves it there until an
	 * XFER_ACK retires it.  A bundle is therefore on one of the two lists
	 * from before any of it is sent until its outcome is reported, so a
	 * session that fails loses none of them.  Only the transmit thread
	 * writes XFER_SEGMENTs, which is what keeps transfers from
	 * interleaving when several are outstanding.
	 */
	pthread_mutex_t	    txMutex;
	bool		    hasTxMutex;
	pthread_cond_t	    txCond;
	bool		    hasTxCond;
	pthread_t	    xmit;
	bool		    hasXmit;
	struct Tcpclv4Xfer *txQueue;	/* Awaiting transmission. */
	struct Tcpclv4Xfer *txQueueTail;
	struct Tcpclv4Xfer *txWindow;	/* Awaiting acknowledgment. */
	struct Tcpclv4Xfer *txWindowTail;
	int		    txCount;	/* On the two lists together. */
	vast		    txBytes;	/* On the two lists together. */
	int		    txSenders;	/* Senders holding this session. */
	uint64_t	    nextTxId;
	uint64_t	    txAckedLen; /* Ack length for the window head. */
	bool		    txStopped;	/* No further transfers accepted. */
	/*
	 * txCount != 0; read by the clock thread, for the idle timer only.
	 * TCPCLV4_GET/SET.
	 */
	int		    txActive;

	/*
	 * Reception, touched only by this session's receiver thread (plus
	 * rxActive, which the clock thread reads).
	 */
	void	      *rx;	 /* Caller's per-session context. */
	unsigned char *rxBuf;	 /* Read-ahead; NULL = unbuffered. */
	size_t	       rxBufLen; /* Octets held. */
	size_t	       rxBufOff; /* Octets of those already consumed. */

	/*
	 * A transfer is not held whole.  It is read into a window of at most
	 * cfg.acqWindow octets, which is handed to the delivery thread
	 * whenever it fills and at the end of the transfer, so a bundle of any
	 * size is received in bounded memory.  This window and the delivery
	 * thread's are both allocated at cfg.acqWindow before the session is
	 * established (tcpclv4RxAllocWindows), so a session's receive memory
	 * is fixed.
	 */
	unsigned char *rxWindow;
	size_t	       rxWinLen;  /* Octets in the window. */
	uint64_t       rxLen;	  /* Octets of the transfer received. */
	uint64_t       rxId;
	bool	       rxBegun;	  /* The delivery thread has begun it. */
	int	       rxActive;  /* TCPCLV4_GET/SET; see txActive. */
	bool	       rxRefused; /* Draining a refused transfer. */

	/*
	 * Reception hand-off.  One window of a transfer is left here for the
	 * delivery thread, so that BP's acquisition of what has arrived
	 * overlaps with reading what comes next.  Exactly one window fits: a
	 * receiver that outruns BP has to block here, because the ZCO
	 * attendant's backpressure is meant to reach the peer rather than be
	 * absorbed by a growing queue.
	 *
	 * The delivery thread is the only one that touches the caller's
	 * reception context, so it makes every acquisition call: the begin of
	 * a transfer, each window of it, and the end or cancel that closes it.
	 * It also sends the END segment's acknowledgment, once BP has the
	 * bundle (RFC 9174 5.2.3).  Acknowledgments must stay in order, so the
	 * receiver thread holds any of its own until the hand-off is idle.
	 */
	pthread_mutex_t dlvMutex;
	bool		hasDlvMutex;
	pthread_cond_t	dlvCond;
	bool		hasDlvCond;
	pthread_t	dlv;
	bool		hasDlv;
	unsigned char  *dlvWindow;    /* Swapped with rxWindow. */
	size_t		dlvLen;
	uint64_t	dlvId;
	uint64_t	dlvAckLen;    /* Cumulative length to acknowledge. */
	uint8_t		dlvFlags;
	bool		dlvFirst;     /* Begin the transfer first. */
	bool		dlvLast;      /* End it, and acknowledge it. */
	bool		dlvCancel;    /* Abandon what was begun. */
	bool		dlvAcquiring; /* A transfer is part way in. */
	bool		dlvPending;
	bool		dlvStopped;
	bool		dlvFailed;

	/*
	 * Second counters advanced by the clock thread and reset by the
	 * session's own threads; TCPCLV4_GET/SET/BUMP.
	 */
	int secSinceTx;	  /* Since any message was sent. */
	int secSinceRx;	  /* Since any message was received. */
	int secSinceData; /* Since any non-KEEPALIVE message either way. */
	int secNegotiating;

	struct Tcpclv4Counters ctr; /* TCPCLV4_ADD/GET; see Tcpclv4Counters. */
};

/*
 * Per-neighbour reconnection backoff (RFC 9174 4.1).  The backoff is advanced
 * by anything that stops a session from being reached - a refused connection,
 * but equally a contact header, TLS handshake or SESS_INIT that fails - and
 * reset only once a session has actually been established.  A peer that
 * accepts TCP and then rejects the session is the common misconfiguration, and
 * it is exactly the case that a connect-only backoff never slows down.
 */
struct Tcpclv4Dial
{
	struct Tcpclv4Dial *next;
	char		    nodeId[TCPCLV4_MAX_NODEID_LEN];
	int		    interval; /* Current backoff, seconds. */
	int		    secUntilRetry;
};

/*
 * Per-session state the clock thread collects under the engine lock and acts
 * on outside it.
 */
struct Tcpclv4Tick
{
	struct Tcpclv4Conn *conn;
	bool		    sendKa;
	bool		    sendTerm;
	bool		    silent; /* sendTerm is for a silent peer. */
	bool		    timedOut;
};

struct Tcpclv4Engine
{
	int			  listenSock;
	struct Tcpclv4Config	  cfg;
	char			  nodeId[TCPCLV4_MAX_NODEID_LEN];
	struct Tcpclv4Receiver	  rx;
	struct Tcpclv4Transmitter tx;

	struct Tcpclv4TlsCreds *serverCreds; /* TLS server role (passive entity). */
	struct Tcpclv4TlsCreds *clientCreds; /* TLS client role (active entity). */

	pthread_t	acceptThread;
	pthread_t	clockThread;
	bool		hasAcceptThread;
	bool		hasClockThread;
	pthread_mutex_t mutex;
	pthread_cond_t	cond;
	/*
	 * Cleared without the lock at shutdown and polled by the accept and
	 * clock threads; TCPCLV4_GET/SET.
	 */
	int		running;

	struct Tcpclv4Conn *conns;
	int		    connCount;
	int		    maxSessions; /* cfg.maxSessions, for brevity. */
	struct Tcpclv4Dial *dials;
	/* Clock thread scratch, maxSessions + TCPCLV4_BUSY_SLACK entries. */
	struct Tcpclv4Tick *ticks;
	unsigned int	    randState; /* Backoff randomization (4.1). */

	/* Senders must give up; under mutex. */
	bool		      releasing;
	/* Threads in a dial; under mutex. */
	struct Tcpclv4Dialer *dialers;
};

/* Session I/O */

/*
 * Result of a session read: TCPCLV4_IO_OK when the requested octets were all
 * read, TCPCLV4_IO_CLOSED when the peer closed the connection cleanly at a
 * message boundary, or TCPCLV4_IO_ERROR on failure.  A stream that ends part
 * way through a message is an error, not a clean close.
 */
enum Tcpclv4Io
{
	TCPCLV4_IO_OK = 0,
	TCPCLV4_IO_CLOSED,
	TCPCLV4_IO_ERROR
};

/*
 * Receive exactly len octets into into.  Returns TCPCLV4_IO_OK, or
 * TCPCLV4_IO_CLOSED / TCPCLV4_IO_ERROR per Tcpclv4Io.  Only the receiver
 * thread reads.
 */
enum Tcpclv4Io tcpclv4ConnRecv(struct Tcpclv4Conn *conn, void *into, size_t len);

/*
 * Turn on read-ahead for this session, which is safe only once the session is
 * established (see the definition).
 */
void tcpclv4ConnStartBuffering(struct Tcpclv4Conn *conn);

/*
 * Send len octets as one indivisible unit, taking sendMutex for the whole
 * message.  Returns true on success, false on failure.
 */
bool tcpclv4ConnSend(struct Tcpclv4Conn *conn, const void *data, size_t len);

/* Apply the socket options every TCPCL socket wants. */
void tcpclv4TuneSocket(const struct Tcpclv4Config *cfg, int sock);

/*
 * Select the congestion control of -G on sock.  Returns true, also when -G was
 * not given, or false with errno set.
 */
bool tcpclv4SetCongestion(const struct Tcpclv4Config *cfg, int sock);

/* Mark a session dead and wake everybody waiting on it. */
void tcpclv4ConnFail(struct Tcpclv4Conn *conn);

/*
 * Names for the log, so that a rejection or a refusal reads as what it is
 * rather than as a number.
 */
const char *tcpclv4MsgTypeName(uint8_t type);
const char *tcpclv4RefuseReasonName(uint8_t reason);

/*
 * Read and report the rest of an inbound MSG_REJECT (RFC 9174 5.1.2), whose
 * type octet the caller has already read.  Never answers with a MSG_REJECT of
 * its own, which 5.1.2 forbids.  Returns true with *rejectedType set, false
 * when the message could not be read.
 */
bool tcpclv4RecvMsgReject(struct Tcpclv4Conn *conn, uint8_t *rejectedType);

bool tcpclv4SendKeepalive(struct Tcpclv4Conn *conn);

/*
 * Send this end's one SESS_TERM (RFC 9174 6.1), with the REPLY flag if reply.
 * Returns 0 once it is written, 1 when this end's SESS_TERM had gone already
 * and nothing was sent, -1 on failure.
 */
int  tcpclv4SendSessTerm(struct Tcpclv4Conn *conn, uint8_t reason, bool reply);
bool tcpclv4SendMsgReject(struct Tcpclv4Conn *conn, uint8_t reason,
		uint8_t rejectedType);
bool tcpclv4SendXferAck(struct Tcpclv4Conn *conn, uint8_t flags,
		uint64_t transferId, uint64_t ackLength);
bool tcpclv4SendXferRefuse(struct Tcpclv4Conn *conn, uint8_t reason,
		uint64_t transferId);

/* Session establishment */

/*
 * Run the whole session establishment sequence on a fresh socket: contact
 * header, optional TLS handshake, SESS_INIT exchange. Returns true with the
 * session established, false otherwise.
 */
bool tcpclv4Establish(struct Tcpclv4Conn *conn);

/*
 * Send a sequence of buffers as one write, so that a run of segments costs one
 * call rather than one per segment.  Caller holds sendMutex.
 */
bool tcpclv4ConnSendIov(struct Tcpclv4Conn *conn, struct iovec *iov,
		size_t count);

/* Transmission */

/*
 * The transmit thread of an established session: writes the queued transfers,
 * one at a time, streaming each out of its bundle.
 */
void *tcpclv4XmitThread(void *parm);

/*
 * Stop accepting transfers and wake everyone waiting on the window, so the
 * transmit thread and any blocked sender can leave.
 */
void tcpclv4TxStop(struct Tcpclv4Conn *conn);

/*
 * Report the outcome of every transfer still queued or outstanding, as a
 * failure, and free them.  Called once the session's threads have been joined
 * and no sender still holds the session.
 */
void tcpclv4TxDrain(struct Tcpclv4Conn *conn);

/*
 * A windowed transfer is finished once the transmit thread has let go of it
 * and the peer has either acknowledged all of it or refused it. Unlinks and
 * returns it, or NULL when it is not finished yet. Called with txMutex held;
 * the caller reports the outcome after unlocking, because that call reaches
 * into BP.
 */
struct Tcpclv4Xfer *tcpclv4TxFinished(struct Tcpclv4Conn *conn,
		struct Tcpclv4Xfer			 *x);

/* Reception */

/*
 * Allocate a negotiated session's two acquisition windows, each the full
 * acquisition window.  Returns true, or false when working memory is short;
 * freeConn releases what was allocated either way.
 */
bool tcpclv4RxAllocWindows(struct Tcpclv4Conn *conn);

/*
 * The delivery thread of an established session: hands reassembled transfers
 * to BP and acknowledges them.
 */
void *tcpclv4DeliveryThread(void *parm);

/* Stop the delivery thread and wake it. */
void tcpclv4DeliveryStop(struct Tcpclv4Conn *conn);

/*
 * The message loop of an established session.  Returns true on a clean end of
 * session, false when the session failed.
 */
bool tcpclv4MessageLoop(struct Tcpclv4Conn *conn);

/* Session lifecycle */

/*
 * Open a session to a peer, honouring the reconnection backoff of RFC 9174 4.1.
 * Returns true when a session is opening or open, false when no attempt was
 * made.  Takes e->mutex itself, so the caller must not hold it.
 */
bool tcpclv4OpenSession(struct Tcpclv4Engine *e, const char *nodeId,
		const char *ductName);

/*
 * Report the outcome of a session this node opened, so that the reconnection
 * backoff of RFC 9174 4.1 advances on anything that kept the session from
 * being established and resets only on a session that was.  A no-op for a
 * session this node accepted.
 */
void tcpclv4DialOutcome(struct Tcpclv4Conn *conn, bool established);

/*
 * Non-zero when this session is one more than the node is prepared to carry,
 * so that negotiation ends it with SESS_TERM "Busy" (RFC 9174 6.1) rather than
 * a bare close.
 */
bool tcpclv4ConnIsBusy(struct Tcpclv4Conn *conn);

/* Add count and bytes to one of a session's tallies, TCPCLV4_CTR_*. */
void tcpclv4Count(struct Tcpclv4Conn *conn, enum Tcpclv4Counter tally,
		uvast count, uvast bytes);

/*
 * Count one XFER_REFUSE by its reason code: one the peer sent us when byPeer
 * is true, one we sent it otherwise.
 */
void tcpclv4CountRefusal(struct Tcpclv4Conn *conn, bool byPeer, uint8_t reason);

/*
 * Count one wait, begun at the CLOCK_MONOTONIC time since, in a session's wait
 * count and its total of microseconds.
 */
void tcpclv4CountWait(const struct timespec *since, uvast *waits, uvast *usec);

#ifdef __cplusplus
}
#endif

#endif /* TCPCLV4SESSINT_H */
