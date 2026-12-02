// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4session.c: TCPCLv4 (RFC 9174) session engine.
 *
 * The engine proper: the listening socket that accepts inbound TCP connections,
 * the on-demand outbound ones and their reconnection backoff, the list of live
 * sessions, and the two engine threads.
 *
 * Each session gets a receiver thread that runs the negotiation and then the
 * message loop; the clock thread drives keepalives, timeouts and idle session
 * termination.  Bundle transmission is done by the caller's sender threads.
 */

// clang-format off
#include "platform.h" /* First: its feature-test macros. */
// clang-format on

#include "tcpclv4session.h"
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "ion.h"
#include "ion_network.h"
#include "platform_sm.h"
#include "tcpclv4.h"
#include "tcpclv4msg.h"
#include "tcpclv4nodeid.h"
#include "tcpclv4sessint.h"
#include "tcpclv4tls.h"

/* Session counters */

void tcpclv4Count(struct Tcpclv4Conn *conn, enum Tcpclv4Counter tally,
		uvast count, uvast bytes)
{
	TCPCLV4_ADD(conn->ctr.tally[tally].count, count);
	TCPCLV4_ADD(conn->ctr.tally[tally].bytes, bytes);
}

void tcpclv4CountRefusal(struct Tcpclv4Conn *conn, bool byPeer, uint8_t reason)
{
	uvast *reasons = byPeer ? conn->ctr.refusedByPeer : conn->ctr.refusedByUs;

	if (reason >= TCPCLV4_CTR_REASONS)
	{
		reason = 0; /* RFC 9174 5.2.4: treat as Unknown. */
	}

	TCPCLV4_BUMP(reasons[reason]);
}

void tcpclv4CountWait(const struct timespec *since, uvast *waits, uvast *usec)
{
	struct timespec now;
	vast		elapsed;

	clock_gettime(CLOCK_MONOTONIC, &now);
	elapsed = (vast) (now.tv_sec - since->tv_sec) * 1000000 +
			(now.tv_nsec - since->tv_nsec) / 1000;
	TCPCLV4_BUMP(*waits);
	if (elapsed > 0)
	{
		TCPCLV4_ADD(*usec, (uvast) elapsed);
	}
}

static uvast tallyCount(struct Tcpclv4Conn *conn, int tally)
{
	return TCPCLV4_GET(conn->ctr.tally[tally].count);
}

static uvast tallyBytes(struct Tcpclv4Conn *conn, int tally)
{
	return TCPCLV4_GET(conn->ctr.tally[tally].bytes);
}

/*
 * Say what a session carried as it ends, so that the log answers "what went
 * over that session, and was it held up" without a tool.  Called once every
 * bundle it held has been reported, so that the bundles left unsent are among
 * the counts.  Bytes are bundle lengths; stalled is time spent waiting for
 * room in the transmission window (out) and for BP to take what arrived (in).
 */
static void noteSessionEnd(struct Tcpclv4Conn *conn)
{
	char out[192];
	char in[192];
	char txt[sizeof(out) + sizeof(in) + 32];

	if (!conn->established)
	{
		writeMemoNote("[i] tcpclv4 session ended with", conn->peerName);
		return;
	}

	isprintf(txt, sizeof(txt),
			"[i] tcpclv4 session ended with: %.64s (%.64s) after"
			" %ld s.",
			conn->peerName, conn->peerNodeId,
			(long) (time(NULL) - conn->started));
	writeMemo(txt);

	isprintf(out, sizeof(out),
			"out: " UVAST_FIELDSPEC " sent (" UVAST_FIELDSPEC
			" bytes), " UVAST_FIELDSPEC " failed, " UVAST_FIELDSPEC
			" unsent, " UVAST_FIELDSPEC " ms stalled",
			tallyCount(conn, TCPCLV4_CTR_TX_SENT),
			tallyBytes(conn, TCPCLV4_CTR_TX_SENT),
			tallyCount(conn, TCPCLV4_CTR_TX_FAILED),
			tallyCount(conn, TCPCLV4_CTR_TX_UNSENT),
			TCPCLV4_GET(conn->ctr.txWaitUsec) / 1000);
	isprintf(in, sizeof(in),
			"in: " UVAST_FIELDSPEC " delivered (" UVAST_FIELDSPEC
			" bytes), " UVAST_FIELDSPEC " refused, " UVAST_FIELDSPEC
			" cancelled, " UVAST_FIELDSPEC " ms stalled",
			tallyCount(conn, TCPCLV4_CTR_RX_DELIVERED),
			tallyBytes(conn, TCPCLV4_CTR_RX_DELIVERED),
			tallyCount(conn, TCPCLV4_CTR_RX_REFUSED),
			tallyCount(conn, TCPCLV4_CTR_RX_CANCELLED),
			TCPCLV4_GET(conn->ctr.dlvWaitUsec) / 1000);
	isprintf(txt, sizeof(txt), "[i] tcpclv4 session %s; %s.", out, in);
	writeMemo(txt);
}

/* Session lifecycle */

static void freeConn(struct Tcpclv4Conn *conn)
{
	/*
	 * Every bundle still queued or outstanding is reported as a failed
	 * transmission, so that BP requeues it.  By now the session's own
	 * threads have been joined and no sender still holds it, so nothing
	 * else can touch the lists.
	 */
	tcpclv4TxDrain(conn);
	if (conn->hasReceiver)
	{
		noteSessionEnd(conn);
	}

	if (conn->tls != NULL)
	{
		tcpclv4TlsClose(conn->tls, conn->cleanClose);
	}

	if (conn->sock != -1)
	{
		close(conn->sock);
	}

	if (conn->rxBuf != NULL)
	{
		MRELEASE(conn->rxBuf);
	}

	if (conn->rxWindow != NULL)
	{
		MRELEASE(conn->rxWindow);
	}

	if (conn->dlvWindow != NULL)
	{
		MRELEASE(conn->dlvWindow);
	}

	if (conn->hasSendMutex)
	{
		pthread_mutex_destroy(&conn->sendMutex);
	}

	if (conn->hasTxMutex)
	{
		pthread_mutex_destroy(&conn->txMutex);
	}

	if (conn->hasTxCond)
	{
		pthread_cond_destroy(&conn->txCond);
	}

	if (conn->hasDlvMutex)
	{
		pthread_mutex_destroy(&conn->dlvMutex);
	}

	if (conn->hasDlvCond)
	{
		pthread_cond_destroy(&conn->dlvCond);
	}

	MRELEASE(conn);
}

/*
 * Say so when a second established session to the same node appears. Two nodes
 * that dial each other at the same time get two sessions, which RFC 9174
 * neither forbids nor resolves; sender selection settles on one of them (see
 * findConn) and the other falls idle, but an operator who is paying for the
 * second connection should be able to see that it is there.
 */
static void noteDuplicateSession(struct Tcpclv4Conn *conn)
{
	struct Tcpclv4Engine *e = conn->owner;
	struct Tcpclv4Conn   *other;
	bool		      duplicate = false;

	if (!tcpclv4NodeIdIsSet(conn->routeNodeId))
	{
		return;
	}

	pthread_mutex_lock(&e->mutex);
	for (other = e->conns; other != NULL; other = other->next)
	{
		if (other == conn || other->failed || other->receiverDone ||
				other->state != TCS_ESTABLISHED)
		{
			continue;
		}

		if (tcpclv4NodeIdMatches(other->routeNodeId, conn->routeNodeId))
		{
			duplicate = true;
			break;
		}
	}

	pthread_mutex_unlock(&e->mutex);

	if (duplicate)
	{
		writeMemoNote("[i] tcpclv4 has more than one session to node",
				conn->routeNodeId);
	}
}

static void *receiverThread(void *parm)
{
	struct Tcpclv4Conn   *conn = parm;
	struct Tcpclv4Engine *e = conn->owner;
	bool		      established = tcpclv4Establish(conn);

	conn->established = established;

	/*
	 * RFC 9174 4.1: the reconnection backoff advances on anything that
	 * kept a session from being established, and resets only on one that
	 * was.
	 */
	tcpclv4DialOutcome(conn, established);

	if (established)
	{
		noteDuplicateSession(conn);
		conn->rx = e->rx.open(e->rx.user);
		if (conn->rx == NULL)
		{
			putErrmsg("tcpclv4 can't open reception context.",
					conn->peerName);
			ionKillMainThread("tcpclv4");
		}
		else
		{
			/*
			 * The transmit and delivery threads live exactly as
			 * long as the message loop, and are started and joined
			 * here so that both are gone before the session is
			 * declared finished.
			 */
			if (pthread_begin(&conn->xmit, NULL, tcpclv4XmitThread,
					    conn) == 0)
			{
				conn->hasXmit = true;
			}
			else
			{
				putSysErrmsg("tcpclv4 can't start transmit"
					     " thread",
						conn->peerName);
			}

			if (pthread_begin(&conn->dlv, NULL,
					    tcpclv4DeliveryThread, conn) == 0)
			{
				conn->hasDlv = true;
			}
			else
			{
				putSysErrmsg("tcpclv4 can't start delivery"
					     " thread",
						conn->peerName);
			}

			if (conn->hasXmit && conn->hasDlv)
			{
				conn->cleanClose = tcpclv4MessageLoop(conn);
			}

			/*
			 * Shut the socket down before joining, so that a
			 * transmit thread blocked in a write to a peer that
			 * has stopped reading comes back.
			 */

			tcpclv4ConnFail(conn);
			tcpclv4TxStop(conn);
			if (conn->hasXmit)
			{
				pthread_join(conn->xmit, NULL);
				conn->hasXmit = false;
			}

			tcpclv4DeliveryStop(conn);
			if (conn->hasDlv)
			{
				pthread_join(conn->dlv, NULL);
				conn->hasDlv = false;
			}

			e->rx.close(conn->rx);
			conn->rx = NULL;
		}
	}

	/*
	 * The TLS session is torn down in freeConn, once this thread has been
	 * joined: until then another thread may still be writing a SESS_TERM
	 * through it.  That is also where the end of the session is logged,
	 * once the bundles it still held have been reported and counted.
	 */

	tcpclv4ConnFail(conn);

	pthread_mutex_lock(&e->mutex);
	conn->receiverDone = true;
	pthread_cond_broadcast(&e->cond);
	pthread_mutex_unlock(&e->mutex);
	writeErrmsgMemos();
	return NULL;
}

/*
 * Create a session around an already-connected socket and start its receiver
 * thread.  nodeId and ductName are the node and outduct dialled, NULL for a
 * session accepted.  On success the engine owns the socket.  Called with
 * e->mutex NOT held.
 */
static struct Tcpclv4Conn *startConn(struct Tcpclv4Engine *e, int sock,
		bool activeRole, const char *nodeId, const char *ductName,
		const char *peerName, const char *peerAddr, bool busy)
{
	struct Tcpclv4Conn *conn;

	conn = MTAKE(sizeof(struct Tcpclv4Conn));
	if (conn == NULL)
	{
		putErrmsg("tcpclv4: no memory for session.", NULL);
		return NULL;
	}

	memset(conn, 0, sizeof(*conn));
	conn->owner = e;
	conn->sock = sock;
	conn->activeRole = activeRole;
	conn->state = TCS_NEGOTIATING;
	conn->busy = busy;
	conn->started = time(NULL);
	conn->segmentMtu = TCPCLV4_DEFAULT_SEGMENT_MRU;

	/*
	 * Placeholders until the peer's SESS_INIT gives us its own MRUs;
	 * nothing is transmitted before that.
	 */

	conn->transferMtu = TCPCLV4_DEFAULT_TRANSFER_MRU;
	istrcpy(conn->peerName, peerName, sizeof(conn->peerName));
	if (peerAddr != NULL)
	{
		istrcpy(conn->peerAddr, peerAddr, sizeof(conn->peerAddr));
	}

	if (nodeId != NULL)
	{
		/*
		 * We dialled this one, so the node it is meant to reach comes
		 * from the egress plan rather than from the wire; until
		 * SESS_INIT says otherwise, that is also the node it may carry
		 * bundles to.
		 */
		istrcpy(conn->dialNodeId, nodeId, sizeof(conn->dialNodeId));
		istrcpy(conn->routeNodeId, nodeId, sizeof(conn->routeNodeId));
	}

	if (ductName != NULL)
	{
		istrcpy(conn->dialDuct, ductName, sizeof(conn->dialDuct));
	}

	pthread_mutex_init(&conn->sendMutex, NULL);
	conn->hasSendMutex = true;
	pthread_mutex_init(&conn->txMutex, NULL);
	conn->hasTxMutex = true;
	pthread_cond_init(&conn->txCond, NULL);
	conn->hasTxCond = true;
	pthread_mutex_init(&conn->dlvMutex, NULL);
	conn->hasDlvMutex = true;
	pthread_cond_init(&conn->dlvCond, NULL);
	conn->hasDlvCond = true;

	/*
	 * Listing the session, starting its receiver and noting that it has
	 * one all happen under e->mutex: a receiver that ends at once could
	 * otherwise let reapConns free the session, and skip joining the
	 * thread, before hasReceiver is set.
	 */

	pthread_mutex_lock(&e->mutex);
	conn->next = e->conns;
	e->conns = conn;
	e->connCount++;
	if (pthread_begin(&conn->receiver, NULL, receiverThread, conn))
	{
		putSysErrmsg("tcpclv4 can't start receiver thread", peerName);
		conn->sock = -1; /* Caller closes the socket. */
		conn->failed = true;
		conn->receiverDone = true;
		pthread_mutex_unlock(&e->mutex);
		return NULL;
	}

	conn->hasReceiver = true;
	pthread_mutex_unlock(&e->mutex);
	return conn;
}

/*
 * Join and free every session whose receiver thread has exited and that no
 * sender still holds.  Only the clock thread calls this, so no other thread
 * ever removes a session from the list.
 */
static void reapConns(struct Tcpclv4Engine *e)
{
	struct Tcpclv4Conn  *dead = NULL;
	struct Tcpclv4Conn  *conn;
	struct Tcpclv4Conn **pp;

	pthread_mutex_lock(&e->mutex);
	pp = &e->conns;
	while (*pp != NULL)
	{
		conn = *pp;
		if (conn->receiverDone && conn->txSenders == 0)
		{
			*pp = conn->next;
			conn->next = dead;
			dead = conn;
			e->connCount--;
			continue;
		}

		pp = &conn->next;
	}

	pthread_mutex_unlock(&e->mutex);

	while (dead != NULL)
	{
		conn = dead;
		dead = conn->next;
		if (conn->hasReceiver)
		{
			pthread_join(conn->receiver, NULL);
		}

		freeConn(conn);
	}
}

/* Accept thread */

/*
 * How many sessions with this peer address are part way through negotiation.
 * Called with e->mutex held.
 */
static int countNegotiating(struct Tcpclv4Engine *e, const char *peerHost)
{
	struct Tcpclv4Conn *conn;
	int		    count = 0;

	if (peerHost == NULL || peerHost[0] == '\0')
	{
		return 0;
	}

	for (conn = e->conns; conn != NULL; conn = conn->next)
	{
		if (conn->failed || conn->receiverDone ||
				conn->state != TCS_NEGOTIATING)
		{
			continue;
		}

		if (strcmp(conn->peerAddr, peerHost) == 0)
		{
			count++;
		}
	}

	return count;
}

static void *acceptThread(void *parm)
{
	struct Tcpclv4Engine   *e = parm;
	struct pollfd		pfd;
	struct sockaddr_storage peerAddr;
	socklen_t		peerLen;
	char			peerName[TCPCLV4_MAX_HOST_LEN];
	char			peerHost[TCPCLV4_MAX_HOST_LEN];
	int			negotiating;
	int			connCount;
	bool			busy;
	int			newSock;

	while (TCPCLV4_GET(e->running))
	{
		pfd.fd = e->listenSock;
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, TCPCLV4_ACCEPT_POLL_MS) <= 0)
		{
			continue; /* Timeout, or interrupted; re-check. */
		}

		peerLen = sizeof(peerAddr);
		newSock = accept(e->listenSock, (struct sockaddr *) &peerAddr,
				&peerLen);
		if (newSock < 0)
		{
			if (errno == EINTR || errno == ECONNABORTED)
			{
				continue;
			}

			if (TCPCLV4_GET(e->running))
			{
				putSysErrmsg("tcpclv4 accept() failed", NULL);
				ionKillMainThread("tcpclv4");
			}

			break;
		}

		if (!TCPCLV4_GET(e->running))
		{
			close(newSock);
			break;
		}

		{
			char host[NI_MAXHOST];
			char serv[NI_MAXSERV];

			if (getnameinfo((struct sockaddr *) &peerAddr, peerLen,
					    host, sizeof(host), serv, sizeof(serv),
					    NI_NUMERICHOST | NI_NUMERICSERV) == 0)
			{
				isprintf(peerName, sizeof(peerName), "%s:%s",
						host, serv);
				istrcpy(peerHost, host, sizeof(peerHost));
			}
			else
			{
				istrcpy(peerName, "(unknown peer)",
						sizeof(peerName));
				peerHost[0] = '\0';
			}
		}

		/*
		 * RFC 9174 7.10 (denial of service): negotiation is the phase
		 * an unauthenticated peer can drive, and it can be made to
		 * last the whole contact timeout, so it is rationed per peer
		 * address rather than only globally - otherwise one address
		 * holds every session slot on the node and no other peer can
		 * get in.  Established sessions are not rationed this way, so
		 * a legitimate peer reconnecting is unaffected.
		 */
		pthread_mutex_lock(&e->mutex);
		negotiating = countNegotiating(e, peerHost);
		connCount = e->connCount;
		pthread_mutex_unlock(&e->mutex);

		if (peerHost[0] != '\0' &&
				negotiating >= TCPCLV4_MAX_PEER_NEGOTIATING)
		{
			writeMemoNote("[?] tcpclv4 refusing a connection,"
				      " too many sessions being negotiated"
				      " with",
					peerName);
			close(newSock);
			continue;
		}

		/*
		 * Past the session limit the connection is still worth a
		 * SESS_TERM "Busy" (RFC 9174 6.1), which tells the peer to
		 * come back rather than leaving it to read a bare close as a
		 * network fault.  That courtesy costs a handshake, so only a
		 * bounded few get it.
		 */
		busy = (connCount >= e->maxSessions);
		if (connCount >= e->maxSessions + TCPCLV4_BUSY_SLACK)
		{
			writeMemoNote("[?] tcpclv4 refusing a connection,"
				      " session limit reached:",
					peerName);
			close(newSock);
			continue;
		}

		if (watchSocket(newSock) < 0)
		{
			close(newSock);
			putErrmsg("tcpclv4 can't watch socket.", NULL);
			continue;
		}

		tcpclv4TuneSocket(&e->cfg, newSock);

		if (startConn(e, newSock, false, NULL, NULL, peerName, peerHost,
				    busy) == NULL)
		{
			close(newSock);
		}

		sm_TaskYield();
	}

	writeErrmsgMemos();
	writeMemo("[i] tcpclv4 accept thread has ended.");
	return NULL;
}

/* Clock thread */

/*
 * One second of session upkeep: keepalives (RFC 9174 5.1.1), reception
 * timeout, negotiation timeout (RFC 9174 4.1) and idle session termination
 * (RFC 9174 6.2).
 */
static void clockTick(struct Tcpclv4Engine *e)
{
	struct Tcpclv4Tick *tick = e->ticks;
	struct Tcpclv4Conn *conn;
	struct Tcpclv4Dial *dial;
	int		    room = e->maxSessions + TCPCLV4_BUSY_SLACK;
	int		    count = 0;
	int		    i;

	pthread_mutex_lock(&e->mutex);
	for (dial = e->dials; dial != NULL; dial = dial->next)
	{
		if (dial->secUntilRetry > 0)
		{
			dial->secUntilRetry--;
		}
	}

	for (conn = e->conns; conn != NULL && count < room; conn = conn->next)
	{
		if (conn->failed || conn->receiverDone)
		{
			continue;
		}

		tick[count].conn = conn;
		tick[count].sendKa = false;
		tick[count].sendTerm = false;
		tick[count].silent = false;
		tick[count].timedOut = false;
		TCPCLV4_BUMP(conn->secSinceTx);
		TCPCLV4_BUMP(conn->secSinceRx);
		TCPCLV4_BUMP(conn->secSinceData);

		if (conn->state == TCS_NEGOTIATING)
		{
			conn->secNegotiating++;
			if (conn->secNegotiating > TCPCLV4_CONTACT_TIMEOUT)
			{
				tick[count].timedOut = true;
			}

			count++;
			continue;
		}

		if (conn->keepalive > 0)
		{
			if (TCPCLV4_GET(conn->secSinceTx) >= conn->keepalive)
			{
				tick[count].sendKa = true;
			}

			/*
			 * RFC 9174 5.1.1: silence for longer than the
			 * negotiated interval ends the session; two intervals
			 * allows for one lost KEEPALIVE.  It is ended by a
			 * SESS_TERM that says so, and a peer that has not
			 * answered that by the next tick is dropped.
			 */
			if (TCPCLV4_GET(conn->secSinceRx) > 2 * conn->keepalive)
			{
				if (conn->state == TCS_ESTABLISHED)
				{
					conn->state = TCS_ENDING;
					tick[count].sendTerm = true;
					tick[count].silent = true;
				}
				else
				{
					tick[count].timedOut = true;
				}
			}
		}

		if (e->cfg.idleSec > 0 && conn->state == TCS_ESTABLISHED &&
				!TCPCLV4_GET(conn->txActive) &&
				!TCPCLV4_GET(conn->rxActive) &&
				TCPCLV4_GET(conn->secSinceData) >= e->cfg.idleSec)
		{
			conn->state = TCS_ENDING;
			tick[count].sendTerm = true;
		}

		count++;
	}

	pthread_mutex_unlock(&e->mutex);

	/*
	 * Socket writes happen outside the engine lock.  Sessions are only
	 * ever freed by this thread, so the snapshot stays valid.
	 */
	for (i = 0; i < count; i++)
	{
		conn = tick[i].conn;
		if (tick[i].timedOut)
		{
			writeMemoNote("[?] tcpclv4 session timed out with",
					conn->peerName);
			tcpclv4ConnFail(conn);
			continue;
		}

		if (tick[i].sendTerm)
		{
			if (tick[i].silent)
			{
				writeMemoNote("[?] tcpclv4 peer has gone"
					      " silent, ending session with",
						conn->peerName);
			}
			else
			{
				writeMemoNote("[i] tcpclv4 terminating idle"
					      " session with",
						conn->peerName);
			}

			/*
			 * RFC 9174 6.1: no new transfer may begin once a
			 * SESS_TERM has gone out.  Should the peer's have been
			 * read meanwhile - both ends' timers may run out
			 * together - the receiver has answered it, and this
			 * one is not sent.
			 */
			tcpclv4TxStop(conn);
			if (tcpclv4SendSessTerm(conn, TMSG_TERM_IDLE_TIMEOUT,
					    false) < 0)
			{
				tcpclv4ConnFail(conn);
			}

			continue;
		}

		if (tick[i].sendKa && !tcpclv4SendKeepalive(conn))
		{
			tcpclv4ConnFail(conn);
		}
	}

	reapConns(e);
}

static void *clockThread(void *parm)
{
	struct Tcpclv4Engine *e = parm;

	while (TCPCLV4_GET(e->running))
	{
		snooze(1);
		clockTick(e);
	}

	writeErrmsgMemos();
	writeMemo("[i] tcpclv4 clock thread has ended.");
	return NULL;
}

/* Reconnection backoff */

static struct Tcpclv4Dial *findDial(struct Tcpclv4Engine *e, const char *nodeId)
{
	struct Tcpclv4Dial *dial;

	for (dial = e->dials; dial != NULL; dial = dial->next)
	{
		if (tcpclv4NodeIdMatches(dial->nodeId, nodeId))
		{
			return dial;
		}
	}

	dial = MTAKE(sizeof(struct Tcpclv4Dial));
	if (dial == NULL)
	{
		return NULL;
	}

	memset(dial, 0, sizeof(*dial));
	istrcpy(dial->nodeId, nodeId, sizeof(dial->nodeId));
	dial->interval = 1;
	dial->next = e->dials;
	e->dials = dial;
	return dial;
}

/*
 * Set the wait before the next attempt on this neighbour and double the
 * interval for the attempt after that, to the cap of RFC 9174 4.1.  The wait
 * is drawn from the upper half of the interval rather than being the interval
 * itself: 4.1 asks for randomization, so that a set of nodes knocked off the
 * air together does not come back in lockstep and collide again.  Called with
 * e->mutex held.
 */
static void backOff(struct Tcpclv4Engine *e, struct Tcpclv4Dial *dial)
{
	int half = dial->interval / 2;

	dial->secUntilRetry = dial->interval - half +
			(int) (rand_r(&e->randState) % (unsigned) (half + 1));
	dial->interval <<= 1;
	if (dial->interval > TCPCLV4_MAX_RECONNECT)
	{
		dial->interval = TCPCLV4_MAX_RECONNECT;
	}
}

void tcpclv4DialOutcome(struct Tcpclv4Conn *conn, bool established)
{
	struct Tcpclv4Engine *e = conn->owner;
	struct Tcpclv4Dial   *dial;

	if (!conn->activeRole || !tcpclv4NodeIdIsSet(conn->dialNodeId))
	{
		return; /* Not a session this node dialled. */
	}

	pthread_mutex_lock(&e->mutex);
	dial = findDial(e, conn->dialNodeId);
	if (dial != NULL)
	{
		if (established)
		{
			/*
			 * RFC 9174 4.1: the delay is reset once a session has
			 * been established - which is not the same as the TCP
			 * connection having been accepted.  A peer that
			 * accepts the connection and then rejects the session
			 * (a certificate it will not trust, a NODE-ID it
			 * cannot authenticate, a TLS policy it cannot meet) is
			 * the ordinary misconfiguration, and resetting on
			 * connect would have this node retry it at full speed
			 * for as long as it lasted.
			 */
			dial->interval = 1;
			dial->secUntilRetry = 0;
		}
		else
		{
			backOff(e, dial);
		}
	}

	pthread_mutex_unlock(&e->mutex);
}

uvast tcpclv4SessionFootprint(const struct Tcpclv4Config *cfg)
{
	return (uvast) cfg->txBufSize + 2 * (uvast) cfg->acqWindow +
			TCPCLV4_RXBUF_SIZE + sizeof(struct Tcpclv4Conn);
}

bool tcpclv4ConnIsBusy(struct Tcpclv4Conn *conn)
{
	return conn->busy;
}

/* Engine */

static void noteCongestionFailure(const char *name)
{
	switch (errno)
	{
	case ENOENT:
		putErrmsg("tcpclv4: -G names no TCP congestion control this"
			  " kernel has loaded.",
				name);
		break;

	case EPERM:
		putErrmsg("tcpclv4: -G names a TCP congestion control this"
			  " user may not select (Linux:"
			  " net.ipv4.tcp_allowed_congestion_control).",
				name);
		break;

	case ENOPROTOOPT:
		putErrmsg("tcpclv4: -G is not supported on this system.", name);
		break;

	default:
		putSysErrmsg("tcpclv4 can't select the -G congestion control",
				name);
	}
}

struct Tcpclv4Engine *tcpclv4EngineStart(const struct Tcpclv4Config *cfg,
		const struct Tcpclv4Receiver			    *rx,
		const struct Tcpclv4Transmitter			    *tx)
{
	struct Tcpclv4Engine *e;
	IonEndpointSpec	      spec;
	IonNetworkAddress     addr;
	char		      ductName[TCPCLV4_MAX_HOST_LEN + 16];
	char		      addrStr[INET6_ADDR_WITH_PORT_STRLEN];
	int		      on = 1;

	e = MTAKE(sizeof(struct Tcpclv4Engine));
	if (e == NULL)
	{
		putErrmsg("tcpclv4: no memory for engine.", NULL);
		return NULL;
	}

	memset(e, 0, sizeof(*e));
	e->listenSock = -1;
	e->cfg = *cfg;
	e->rx = *rx;
	e->tx = *tx;
	e->maxSessions = (cfg->maxSessions > 0 ? cfg->maxSessions :
						 TCPCLV4_DEFAULT_MAX_SESSIONS);
	e->randState = (unsigned int) (getpid() ^ (int) time(NULL));
	pthread_mutex_init(&e->mutex, NULL);
	pthread_cond_init(&e->cond, NULL);

	/*
	 * The clock thread collects what it has to do under the engine lock
	 * and does it outside, so it needs somewhere to put a session's worth
	 * of decisions.  It is allocated once here rather than taken off that
	 * thread's stack, since -L makes the session limit an operator's
	 * choice.
	 */
	e->ticks = MTAKE(sizeof(struct Tcpclv4Tick) *
			(e->maxSessions + TCPCLV4_BUSY_SLACK));
	if (e->ticks == NULL)
	{
		putErrmsg("tcpclv4: no memory for session upkeep.", NULL);
		tcpclv4EngineStop(e);
		return NULL;
	}

	memset(e->ticks, 0,
			sizeof(struct Tcpclv4Tick) *
					(e->maxSessions + TCPCLV4_BUSY_SLACK));

	{
		char nbrBuf[FQN_MAX_LENGTH];

		putFqn(nbrBuf, getOwnFqnn());
		isprintf(e->nodeId, sizeof(e->nodeId), "ipn:%s.0", nbrBuf);
	}

	/*
	 * parseTcpclv4DuctName stripped the brackets off an IPv6 literal, and
	 * "::1:4556" is itself an IPv6 address, which parseNetworkEndpoint
	 * would take whole and give no port.
	 */
	if (strchr(cfg->host, ':') != NULL)
	{
		isprintf(ductName, sizeof(ductName), "[%s]:%d", cfg->host,
				cfg->port);
	}
	else
	{
		isprintf(ductName, sizeof(ductName), "%s:%d", cfg->host,
				cfg->port);
	}

	if (parseNetworkEndpoint(ductName, &spec) < 0 ||
			resolveNetworkAddressTCP(&spec, &addr) < 0)
	{
		putErrmsg("tcpclv4 can't resolve its induct address.", ductName);
		tcpclv4EngineStop(e);
		return NULL;
	}

	if (createNetworkSocket(SOCK_STREAM, &addr, &e->listenSock) < 0)
	{
		putSysErrmsg("tcpclv4 can't create server socket", ductName);
		tcpclv4EngineStop(e);
		return NULL;
	}

	(void) setsockopt(e->listenSock, SOL_SOCKET, SO_REUSEADDR, &on,
			sizeof(on));

	/*
	 * The listening socket is where -G is tried out, so that an algorithm
	 * the kernel lacks, or will not let this user select, stops the daemon
	 * here instead of leaving every session on the default unnoticed.
	 * tcpclv4TuneSocket then sets it on each session socket.
	 */
	if (!tcpclv4SetCongestion(cfg, e->listenSock))
	{
		noteCongestionFailure(cfg->congestion);
		tcpclv4EngineStop(e);
		return NULL;
	}

	if (listen(e->listenSock, 5) < 0)
	{
		putSysErrmsg("tcpclv4 can't listen on server socket", ductName);
		tcpclv4EngineStop(e);
		return NULL;
	}

	if (cfg->tlsPolicy != TCPCLV4_TLS_DISABLE)
	{
		e->serverCreds = tcpclv4TlsCredsNew(cfg, true);
		e->clientCreds = tcpclv4TlsCredsNew(cfg, false);
		if (e->serverCreds == NULL || e->clientCreds == NULL)
		{
			tcpclv4EngineStop(e);
			return NULL;
		}
	}

	TCPCLV4_SET(e->running, 1);
	if (pthread_begin(&e->acceptThread, NULL, acceptThread, e))
	{
		putSysErrmsg("tcpclv4 can't start accept thread", NULL);
		TCPCLV4_SET(e->running, 0);
		tcpclv4EngineStop(e);
		return NULL;
	}

	e->hasAcceptThread = true;
	if (pthread_begin(&e->clockThread, NULL, clockThread, e))
	{
		putSysErrmsg("tcpclv4 can't start clock thread", NULL);
		tcpclv4EngineStop(e);
		return NULL;
	}

	e->hasClockThread = true;
	writeMemoNote("[i] tcpclv4 listening on",
			(char *) (uintptr_t) formatNetworkAddress(&addr,
					addrStr, sizeof(addrStr)));
	return e;
}

/*
 * A sender thread in a dial, on the engine's list of them while it connects,
 * so that tcpclv4EngineReleaseSenders can interrupt it.
 */
struct Tcpclv4Dialer
{
	pthread_t	      thread;
	struct Tcpclv4Dialer *next;
};

/*
 * Put the calling thread on the list of those dialling, unless the senders
 * have been released.  Returns true if it may dial.
 */
static bool beginDial(struct Tcpclv4Engine *e, struct Tcpclv4Dialer *self)
{
	pthread_mutex_lock(&e->mutex);
	if (e->releasing)
	{
		pthread_mutex_unlock(&e->mutex);
		return false;
	}

	self->thread = pthread_self();
	self->next = e->dialers;
	e->dialers = self;
	pthread_mutex_unlock(&e->mutex);
	return true;
}

/*
 * Take the calling thread off that list.  Returns false if the senders were
 * released meanwhile: the connect may have been interrupted, and its outcome
 * tells nothing about the peer.
 */
static bool endDial(struct Tcpclv4Engine *e, struct Tcpclv4Dialer *self)
{
	struct Tcpclv4Dialer **link;
	int		       released;

	pthread_mutex_lock(&e->mutex);
	for (link = &e->dialers; *link != NULL; link = &(*link)->next)
	{
		if (*link == self)
		{
			*link = self->next;
			break;
		}
	}

	released = e->releasing;
	pthread_mutex_unlock(&e->mutex);
	return !released;
}

void tcpclv4EngineReleaseSenders(struct Tcpclv4Engine *e, int signum)
{
	struct Tcpclv4Dialer *d;

	if (e == NULL)
	{
		return;
	}

	pthread_mutex_lock(&e->mutex);
	e->releasing = true;
	pthread_cond_broadcast(&e->cond);
	while (e->dialers != NULL)
	{
		for (d = e->dialers; d != NULL; d = d->next)
		{
			(void) pthread_kill(d->thread, signum);
		}

		pthread_mutex_unlock(&e->mutex);
		microsnooze(100000);
		pthread_mutex_lock(&e->mutex);
	}

	pthread_mutex_unlock(&e->mutex);
}

/*
 * Open a session to a peer, honouring the reconnection backoff of RFC 9174
 * 4.1.  Returns true when a session attempt was started, false otherwise.
 */
bool tcpclv4OpenSession(struct Tcpclv4Engine *e, const char *nodeId,
		const char *ductName)
{
	struct Tcpclv4Dial  *dial;
	struct Tcpclv4Conn  *conn;
	const char	    *known;
	struct Tcpclv4Dialer self;
	char		     spec[TCPCLV4_MAX_HOST_LEN + 16];
	char		     host[TCPCLV4_MAX_HOST_LEN];
	uint16_t	     port = e->cfg.port;
	int		     sock = -1;
	int		     result;

	pthread_mutex_lock(&e->mutex);

	/*
	 * A session to this node may have appeared since the caller looked -
	 * one this node accepted, or one another sender dialled.  Two nodes
	 * that dial each other at the same time will still end up with two
	 * sessions, which is legal but wasteful; this at least keeps one node
	 * from doing it to itself.
	 *
	 * A session is matched as findConn matches it: while it is
	 * negotiating, by the node it was dialled for, and once it is
	 * established, by the node it may carry bundles to.  A session that
	 * cannot carry this node's bundles must not stand in for one that can.
	 */
	for (conn = e->conns; conn != NULL; conn = conn->next)
	{
		if (conn->failed || conn->receiverDone ||
				conn->state == TCS_ENDING)
		{
			continue;
		}

		known = (conn->state == TCS_ESTABLISHED ? conn->routeNodeId :
							  conn->dialNodeId);
		if (tcpclv4NodeIdMatches(known, nodeId))
		{
			pthread_mutex_unlock(&e->mutex);
			return true; /* One is already open or opening. */
		}
	}

	dial = findDial(e, nodeId);
	if (dial == NULL)
	{
		pthread_mutex_unlock(&e->mutex);
		return false;
	}

	if (dial->secUntilRetry > 0)
	{
		pthread_mutex_unlock(&e->mutex);
		return false; /* Must not retry yet. */
	}

	if (e->connCount >= e->maxSessions)
	{
		pthread_mutex_unlock(&e->mutex);
		writeMemo("[?] tcpclv4 not dialling: session limit reached.");
		return false;
	}

	pthread_mutex_unlock(&e->mutex);

	if (!parseTcpclv4DuctName(ductName, host, &port))
	{
		writeMemoNote("[?] tcpclv4: bad tcpclv4 outduct name",
				(char *) (uintptr_t) ductName);
		return false;
	}

	istrcpy(spec, ductName, sizeof(spec));
	if (!beginDial(e, &self))
	{
		return false;
	}

	result = itcp_connect_dualstack(spec, (unsigned short) e->cfg.port,
			&sock, NULL);
	if (!endDial(e, &self))
	{
		if (result == 1)
		{
			close(sock);
		}

		return false;
	}

	if (result < 1)
	{
		pthread_mutex_lock(&e->mutex);
		backOff(e, dial);
		pthread_mutex_unlock(&e->mutex);
		if (result == 0)
		{
			writeMemoNote("[i] tcpclv4 can't reach peer",
					(char *) (uintptr_t) ductName);
		}

		return false;
	}

	if (watchSocket(sock) < 0)
	{
		close(sock);
		putErrmsg("tcpclv4 can't watch socket.", ductName);
		return false;
	}

	/*
	 * itcp_connect_dualstack made the connection, so these options,
	 * -G among them, apply only from here: the TCP handshake ran on the
	 *  system's defaults, but no TCPCL message has been sent yet.
	 */
	tcpclv4TuneSocket(&e->cfg, sock);

	/*
	 * The backoff is not reset here.  A connection that is accepted and
	 * then goes no further has not reached a session, and it is the
	 * receiver thread - which knows how the negotiation ended - that
	 * reports the outcome.
	 */

	/*
	 * The peer name doubles as the TLS server_name, so it is the host part
	 * of the duct name, not the whole spec.
	 */
	if (startConn(e, sock, true, nodeId, ductName, host, NULL, false) == NULL)
	{
		close(sock);
		return false;
	}

	return true;
}

void tcpclv4EngineStop(struct Tcpclv4Engine *e)
{
	struct Tcpclv4Conn *conn;
	struct Tcpclv4Conn *next;
	struct Tcpclv4Dial *dial;
	struct Tcpclv4Dial *nextDial;
	int		    count = 0;
	int		    i;

	if (e == NULL)
	{
		return;
	}

	TCPCLV4_SET(e->running, 0);
	if (e->hasClockThread)
	{
		pthread_join(e->clockThread, NULL);
		e->hasClockThread = false;
	}

	if (e->listenSock != -1)
	{
		(void) shutdown(e->listenSock, SHUT_RDWR);
	}

	if (e->hasAcceptThread)
	{
		pthread_join(e->acceptThread, NULL);
		e->hasAcceptThread = false;
	}

	/*
	 * RFC 9174 6.1: terminate cleanly where we can, then drop the
	 * connection.  The receiver threads unblock on the shutdown. One that
	 * meanwhile reads the peer's SESS_TERM answers it, and the session
	 * then gets no second one from below.
	 *
	 * Release any sender still waiting for window room, so that the
	 * sessions can be taken down.
	 */
	for (conn = e->conns; conn != NULL; conn = conn->next)
	{
		tcpclv4TxStop(conn);
		tcpclv4DeliveryStop(conn);
	}

	/*
	 * A receiver thread is still running on each session and sets its
	 * state under the engine lock as its peer terminates it, so the
	 * sessions still worth a SESS_TERM are collected under that lock and
	 * written to outside it: a socket write must not be made to wait on
	 * the engine.  The list itself needs no guarding here - only the clock
	 * thread ever removes a session from it, and it has been joined.  This
	 * is the same snapshot the clock thread takes, and it borrows the same
	 * scratch.
	 */
	pthread_mutex_lock(&e->mutex);
	for (conn = e->conns; conn != NULL &&
			count < e->maxSessions + TCPCLV4_BUSY_SLACK;
			conn = conn->next)
	{
		if (conn->state == TCS_ESTABLISHED && !conn->failed)
		{
			e->ticks[count].conn = conn;
			count++;
		}
	}

	pthread_mutex_unlock(&e->mutex);
	for (i = 0; i < count; i++)
	{
		(void) tcpclv4SendSessTerm(e->ticks[i].conn, TMSG_TERM_UNKNOWN,
				false);
	}

	for (conn = e->conns; conn != NULL; conn = conn->next)
	{
		tcpclv4ConnFail(conn);
	}

	for (conn = e->conns; conn != NULL; conn = next)
	{
		next = conn->next;
		if (conn->hasReceiver)
		{
			pthread_join(conn->receiver, NULL);
		}

		freeConn(conn);
	}

	e->conns = NULL;

	for (dial = e->dials; dial != NULL; dial = nextDial)
	{
		nextDial = dial->next;
		MRELEASE(dial);
	}

	if (e->listenSock != -1)
	{
		close(e->listenSock);
	}

	if (e->ticks != NULL)
	{
		MRELEASE(e->ticks);
	}

	tcpclv4TlsCredsFree(e->serverCreds);
	tcpclv4TlsCredsFree(e->clientCreds);
	pthread_mutex_destroy(&e->mutex);
	pthread_cond_destroy(&e->cond);
	MRELEASE(e);
}
