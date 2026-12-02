// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4negotiate.c: contact and session negotiation for the TCPCLv4 session
 * engine.
 *
 * The sequence a fresh socket goes through before it carries any bundle: the
 * contact header exchange (RFC 9174 4.2, 4.3), the TLS handshake and the peer
 * authentication that goes with it (4.4), and the SESS_INIT exchange that
 * settles the session parameters and the peer's node ID (4.6, 4.7).
 *
 * The peer identity established here is what the rest of the engine routes on,
 * so this unit is also where the NODE-ID authentication policy of 4.4.4.3 is
 * applied.
 */

// clang-format off
#include "platform.h" /* First: its feature-test macros. */
// clang-format on

#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include "ion.h"
#include "tcpclv4.h"
#include "tcpclv4msg.h"
#include "tcpclv4nodeid.h"
#include "tcpclv4sessint.h"
#include "tcpclv4session.h"
#include "tcpclv4tls.h"

static bool sendSessInit(struct Tcpclv4Conn *conn)
{
	struct Tcpclv4Engine  *e = conn->owner;
	struct Tcpclv4SessInit init;
	uint8_t		       buf[64 + TCPCLV4_MAX_NODEID_LEN];
	size_t		       len;

	memset(&init, 0, sizeof(init));
	init.keepalive = e->cfg.keepalive;
	init.segmentMru = e->cfg.segmentMru;
	init.transferMru = e->cfg.transferMru;
	init.nodeId = (const uint8_t *) e->nodeId;
	init.nodeIdLen = (uint16_t) strlen(e->nodeId);
	if (!tcpclv4MsgEncodeSessInit(buf, sizeof(buf), &init, &len))
	{
		return false;
	}

	return tcpclv4ConnSend(conn, buf, len);
}

/* Contact and session negotiation */

/*
 * Exchange contact headers (RFC 9174 4.2, 4.3) and return the negotiated
 * Enable TLS value in *enableTls.  Returns true on success, false when the
 * connection is to be closed.
 */
static bool exchangeContact(struct Tcpclv4Conn *conn, bool *enableTls)
{
	struct Tcpclv4Engine *e = conn->owner;
	struct Tcpclv4Contact ours;
	struct Tcpclv4Contact peer;
	uint8_t		      buf[TMSG_CONTACT_LEN];
	size_t		      len;
	size_t		      consumed;
	bool canTls = (e->cfg.tlsPolicy != TCPCLV4_TLS_DISABLE);

	memset(&ours, 0, sizeof(ours));
	ours.version = TMSG_VERSION;
	ours.flags = canTls ? TMSG_CONTACT_CAN_TLS : 0;
	if (!tcpclv4MsgEncodeContact(buf, sizeof(buf), &ours, &len))
	{
		return false;
	}

	/*
	 * RFC 9174 4.1: the active entity sends first; the passive entity
	 * replies only after a Contact Header arrives, so that it commits no
	 * resources to an unknown peer.
	 */
	if (conn->activeRole)
	{
		if (!tcpclv4ConnSend(conn, buf, len))
		{
			return false;
		}
	}

	if (tcpclv4ConnRecv(conn, buf, TMSG_CONTACT_LEN) != TCPCLV4_IO_OK)
	{
		writeMemoNote("[i] tcpclv4 got no contact header from",
				conn->peerName);
		return false;
	}

	if (tcpclv4MsgDecodeContact(buf, TMSG_CONTACT_LEN, &peer, &consumed) !=
			TCPCLV4_DECODE_OK)
	{
		/*
		 * RFC 9174 6.1: on a bad magic string, close the TCP
		 * connection without sending SESS_TERM.
		 */
		writeMemoNote("[?] tcpclv4 got a bad contact header from",
				conn->peerName);
		return false;
	}

	if (!conn->activeRole)
	{
		if (!tcpclv4MsgEncodeContact(buf, sizeof(buf), &ours, &len) ||
				!tcpclv4ConnSend(conn, buf, len))
		{
			return false;
		}
	}

	if (peer.version != TMSG_VERSION)
	{
		if (conn->activeRole)
		{
			/*
			 * RFC 9174 4.3: a lower version from the passive
			 * entity closes the connection.
			 */
			writeMemoNote("[?] tcpclv4 peer speaks another TCPCL"
				      " version",
					conn->peerName);
		}
		else
		{
			(void) tcpclv4SendSessTerm(conn,
					TMSG_TERM_VERSION_MISMATCH, false);
		}

		return false;
	}

	/*
	 * RFC 9174 4.3: Enable TLS is the logical AND of the two CAN_TLS
	 * flags, then local policy is applied.
	 */
	*enableTls = canTls && (peer.flags & TMSG_CONTACT_CAN_TLS);
	if (!*enableTls && e->cfg.tlsPolicy == TCPCLV4_TLS_REQUIRE)
	{
		writeMemoNote("[?] tcpclv4 requires TLS but peer cannot",
				conn->peerName);
		(void) tcpclv4SendSessTerm(conn, TMSG_TERM_CONTACT_FAILURE,
				false);
		return false;
	}

	return true;
}

/*
 * Log that the peer of a session this node dialled is some other node than the
 * one dialled, naming both and the address: the cause is a plan that routes
 * the node to an address where another node answers. Each field is cut short,
 * so that the line stays one memo long.
 */
static void noteWrongNode(const struct Tcpclv4Conn *conn, const char *claimed,
		bool authenticated)
{
	char txt[256];

	isprintf(txt, sizeof(txt),
			"[?] tcpclv4 dialled %.40s at %.56s, but the peer there"
			" is %.40s (%s); ending the session.",
			conn->dialNodeId, conn->dialDuct, claimed,
			authenticated ? "authenticated" : "not authenticated");
	writeMemo(txt);
}

/*
 * Apply the peer's SESS_INIT: negotiate the session parameters (RFC 9174 4.7)
 * and adopt the peer's node ID (RFC 9174 4.6). Returns true on success, false
 * when the session is unacceptable.
 */
static bool applySessInit(struct Tcpclv4Conn *conn,
		const struct Tcpclv4SessInit *peer)
{
	struct Tcpclv4Engine *e = conn->owner;
	size_t		      off = 0;
	struct Tcpclv4ExtItem item;
	char		      claimed[TCPCLV4_MAX_NODEID_LEN] = { 0 };
	bool		      authenticated = false;
	int		      rc;

	if (peer->segmentMru == 0 || peer->transferMru == 0)
	{
		/*
		 * RFC 9174 4.7: an unacceptable MRU ends the session with
		 * "Contact Failure".
		 */
		writeMemoNote("[?] tcpclv4 got an unusable MRU from",
				conn->peerName);
		(void) tcpclv4SendSessTerm(conn, TMSG_TERM_CONTACT_FAILURE,
				false);
		return false;
	}

	/*
	 * RFC 9174 4.8: an unknown session extension item marked CRITICAL
	 * terminates the session with "Contact Failure".
	 */
	while ((rc = tcpclv4MsgNextExtItem(peer->sessExt, peer->sessExtLen,
				&off, &item)) == 1)
	{
		if (item.flags & TMSG_EXT_CRITICAL)
		{
			writeMemoNote("[?] tcpclv4 got a critical session"
				      " extension it cannot handle from",
					conn->peerName);
			(void) tcpclv4SendSessTerm(conn,
					TMSG_TERM_CONTACT_FAILURE, false);
			return false;
		}
	}

	if (rc < 0)
	{
		writeMemoNote("[?] tcpclv4 got a malformed session extension"
			      " list from",
				conn->peerName);
		(void) tcpclv4SendSessTerm(conn, TMSG_TERM_CONTACT_FAILURE,
				false);
		return false;
	}

	/*
	 * RFC 9174 4.6: the node ID is a URI.  A peer may send none, but what
	 * it does send has to be one, or it would be the session's identity
	 * and the log's text as it stands.
	 */
	if (peer->nodeIdLen > 0 &&
			!tcpclv4NodeIdIsWellFormed(peer->nodeId, peer->nodeIdLen))
	{
		writeMemoNote("[?] tcpclv4 got a malformed node ID from",
				conn->peerName);
		(void) tcpclv4SendSessTerm(conn, TMSG_TERM_CONTACT_FAILURE,
				false);
		return false;
	}

	if (peer->nodeIdLen > 0 && peer->nodeIdLen < TCPCLV4_MAX_NODEID_LEN)
	{
		memcpy(claimed, peer->nodeId, peer->nodeIdLen);
		claimed[peer->nodeIdLen] = '\0';
	}

	/*
	 * RFC 9174 4.4.4.3: immediately before parameter negotiation, validate
	 * the certificate NODE-ID against the node ID the peer claims in its
	 * SESS_INIT.  Only a certificate that was itself validated can
	 * authenticate anything, so -n (do not verify) and a plaintext session
	 * leave the node ID unauthenticated.
	 */
	if (conn->tls != NULL && !e->cfg.noVerify &&
			e->cfg.eidPolicy != TCPCLV4_EIDPOL_NONE &&
			claimed[0] != '\0')
	{
		switch (tcpclv4TlsMatchNodeId(conn->tls, claimed))
		{
		case TCPCLV4_NODEID_SUCCESS:
			authenticated = true;
			break;

		case TCPCLV4_NODEID_FAILURE:
			/*
			 * NODE-IDs are present and none of them is the node ID
			 * claimed: the peer is not who it says it is.
			 * Terminate, whatever the policy.
			 */
			writeMemoNote("[?] tcpclv4: peer's certificate does"
				      " not authenticate the node ID it"
				      " claims;",
					conn->peerName);
			(void) tcpclv4SendSessTerm(conn,
					TMSG_TERM_CONTACT_FAILURE, false);
			return false;

		default: /* ABSENT, or no usable certificate. */
			if (e->cfg.eidPolicy == TCPCLV4_EIDPOL_REQUIRE)
			{
				writeMemoNote("[?] tcpclv4: peer's certificate"
					      " carries no NODE-ID and policy"
					      " requires one;",
						conn->peerName);
				(void) tcpclv4SendSessTerm(conn,
						TMSG_TERM_CONTACT_FAILURE, false);
				return false;
			}

			break;
		}
	}

	/*
	 * RFC 9174 4.6: a session this node dialled is for the node it was
	 * dialled for - the node the egress plan routes to that address, or
	 * the proximate node of a bundle in an outduct no plan cites.  A
	 * session whose peer gives another node ID "MAY be allowed to be
	 * established", but only as one to the node it names, which is of no
	 * use to the bundles it was dialled for: they would find no session to
	 * their node and dial again, each time for another session to the
	 * other node, kept up by keepalives for good while -t is 0.  So it is
	 * ended with "Contact Failure", as every SESS_INIT this node turns
	 * down is, and the dial counts as failed, which backs off the next
	 * one.
	 *
	 * That holds even when the certificate authenticated the other node
	 * ID: the peer is then who it says, and the plan is what is wrong.
	 * The log says which, and names both nodes and the address, for the
	 * operator who has to correct the plan.  A peer that gives no node ID
	 * at all leaves the plan's (below).
	 */
	if (conn->activeRole && tcpclv4NodeIdIsSet(claimed) &&
			!tcpclv4NodeIdMatches(claimed, conn->dialNodeId))
	{
		noteWrongNode(conn, claimed, authenticated);
		(void) tcpclv4SendSessTerm(conn, TMSG_TERM_CONTACT_FAILURE,
				false);
		return false;
	}

	pthread_mutex_lock(&e->mutex);
	conn->segmentMtu = peer->segmentMru;
	conn->transferMtu = peer->transferMru;
	conn->keepalive = (peer->keepalive < e->cfg.keepalive ? peer->keepalive :
								e->cfg.keepalive);
	istrcpy(conn->peerNodeId, claimed, sizeof(conn->peerNodeId));
	conn->nodeIdAuthenticated = authenticated;

	/*
	 * Which node, if any, this session may carry bundles to.  The node ID
	 * is kept as the peer spelled it rather than reduced to a node number,
	 * so a peer named by any EID scheme is routable; tcpclv4NodeIdMatches
	 * knows the one scheme whose spelling is not its identity.
	 */
	if (authenticated)
	{
		/*
		 * RFC 9174 4.6: the session is associated with the node ID the
		 * peer gave, now that the certificate says the peer is
		 * entitled to it.  Had this node dialled some other node, the
		 * session would have been ended above.
		 */
		istrcpy(conn->routeNodeId, claimed, sizeof(conn->routeNodeId));
	}
	else if (conn->activeRole)
	{
		/*
		 * We opened this session, so its node ID came from the egress
		 * plan and not from the wire, and the peer has claimed that
		 * node ID or none (a different one ended the session above).
		 */
		istrcpy(conn->routeNodeId, conn->dialNodeId,
				sizeof(conn->routeNodeId));
	}
	else if (e->cfg.eidPolicy == TCPCLV4_EIDPOL_NONE &&
			tcpclv4NodeIdIsSet(claimed))
	{
		/*
		 * The operator has explicitly given up on authenticating node
		 * IDs, so the session is associated with the node ID the peer
		 * claims.  That is what lets a pair of nodes share one
		 * connection instead of each dialling its own, and trusting
		 * the claim is exactly the trade that -E none names.
		 */
		istrcpy(conn->routeNodeId, claimed, sizeof(conn->routeNodeId));
	}
	else
	{
		/*
		 * An accepted session whose node ID is unauthenticated never
		 * carries bundles outward (RFC 9174 7.9, "Threat: BP Node
		 * Impersonation"): any peer could otherwise name itself as
		 * some node and collect that node's traffic.  It can still
		 * deliver bundles inward.
		 */
		conn->routeNodeId[0] = '\0';
	}

	pthread_mutex_unlock(&e->mutex);
	return true;
}

/*
 * Read the peer's SESS_INIT, which RFC 9174 4.6 makes the first message of the
 * session.  Returns true on success, false otherwise.
 */
static bool recvSessInit(struct Tcpclv4Conn *conn)
{
	struct Tcpclv4SessInit peer;
	uint8_t		      *buf;
	uint8_t	 fixed[21]; /* type, keepalive, 2 MRUs, node ID len. */
	uint16_t nodeIdLen;
	uint32_t extLen;
	bool	 result = false;
	size_t	 off;
	size_t	 consumed;

	if (tcpclv4ConnRecv(conn, fixed, 1) != TCPCLV4_IO_OK)
	{
		return false;
	}

	if (fixed[0] == TMSG_SESS_TERM)
	{
		writeMemoNote("[i] tcpclv4 peer refused the session",
				conn->peerName);
		return false;
	}

	if (fixed[0] == TMSG_MSG_REJECT)
	{
		/*
		 * The peer rejected something we sent, so there is no
		 * SESS_INIT coming.  RFC 9174 5.1.2 forbids answering a
		 * MSG_REJECT with another, so this only reports it and closes.
		 */
		uint8_t rejectedType;

		(void) tcpclv4RecvMsgReject(conn, &rejectedType);
		return false;
	}

	if (fixed[0] != TMSG_SESS_INIT)
	{
		(void) tcpclv4SendMsgReject(conn, TMSG_REJECT_UNEXPECTED,
				fixed[0]);
		return false;
	}

	if (tcpclv4ConnRecv(conn, fixed + 1, 20) != TCPCLV4_IO_OK)
	{
		return false;
	}

	nodeIdLen = (uint16_t) ((fixed[19] << 8) | fixed[20]);
	if (nodeIdLen >= TCPCLV4_MAX_NODEID_LEN)
	{
		writeMemoNote("[?] tcpclv4 got an oversized node ID from",
				conn->peerName);
		return false;
	}

	/*
	 * The whole message is buffered so that the codec, not this function,
	 * does the field parsing.
	 */

	buf = MTAKE(sizeof(fixed) + nodeIdLen + 4 + TCPCLV4_MAX_EXT_LEN);
	if (buf == NULL)
	{
		putErrmsg("tcpclv4: no memory for SESS_INIT.", NULL);
		return false;
	}

	memcpy(buf, fixed, sizeof(fixed));
	off = sizeof(fixed);
	if (nodeIdLen > 0)
	{
		if (tcpclv4ConnRecv(conn, buf + off, nodeIdLen) != TCPCLV4_IO_OK)
		{
			MRELEASE(buf);
			return false;
		}

		off += nodeIdLen;
	}

	if (tcpclv4ConnRecv(conn, buf + off, 4) != TCPCLV4_IO_OK)
	{
		MRELEASE(buf);
		return false;
	}

	extLen = ((uint32_t) buf[off] << 24) | ((uint32_t) buf[off + 1] << 16) |
			((uint32_t) buf[off + 2] << 8) | (uint32_t) buf[off + 3];
	off += 4;
	if (extLen > TCPCLV4_MAX_EXT_LEN)
	{
		writeMemoNote("[?] tcpclv4 got an oversized session extension"
			      " list from",
				conn->peerName);
		MRELEASE(buf);
		return false;
	}

	if (extLen > 0)
	{
		if (tcpclv4ConnRecv(conn, buf + off, extLen) != TCPCLV4_IO_OK)
		{
			MRELEASE(buf);
			return false;
		}

		off += extLen;
	}

	if (tcpclv4MsgDecodeSessInit(buf, off, &peer, &consumed) ==
					TCPCLV4_DECODE_OK &&
			consumed == off)
	{
		result = applySessInit(conn, &peer);
	}
	else
	{
		writeMemoNote("[?] tcpclv4 got a malformed SESS_INIT from",
				conn->peerName);
	}

	MRELEASE(buf);
	return result;
}

/*
 * Apply the certificate profile of RFC 9174 4.4.2 to the peer's end-entity
 * certificate, as 4.4.4.1 requires.  Returns true when the certificate may be
 * used for this session, false when it may not - in which case the session has
 * been terminated.
 */
static bool checkCertProfile(struct Tcpclv4Conn *conn)
{
	struct Tcpclv4Engine *e = conn->owner;

	/*
	 * RFC 5280 4.2.1.3: a key usage extension that withholds
	 * digitalSignature says the key is not for signing, and a TLS 1.3
	 * handshake authenticates the peer by a signature. Such a certificate
	 * cannot have authenticated this one.
	 */
	if (tcpclv4TlsCheckKeyUsage(conn->tls) == TCPCLV4_KU_WRONG)
	{
		writeMemoNote("[?] tcpclv4: peer's certificate key usage"
			      " does not allow the signature that"
			      " authenticated it (RFC 9174 4.4.4.1);",
				conn->peerName);
		(void) tcpclv4SendSessTerm(conn, TMSG_TERM_CONTACT_FAILURE,
				false);
		return false;
	}

	switch (tcpclv4TlsCheckKeyPurpose(conn->tls))
	{
	case TCPCLV4_EKU_WRONG:
		/*
		 * The extension is there and names neither the TLS purpose
		 * this role needs nor id-kp-bundleSecurity, so the certificate
		 * was issued for something else.
		 */
		writeMemoNote("[?] tcpclv4: peer's certificate is not valid"
			      " for this role (RFC 9174 4.4.2);",
				conn->peerName);
		(void) tcpclv4SendSessTerm(conn, TMSG_TERM_CONTACT_FAILURE,
				false);
		return false;

	case TCPCLV4_EKU_NO_BUNDLE:
		/*
		 * Usable for the TLS role, but it does not say it is for
		 * TCPCL.  RFC 9174 4.4.5 recommends requiring that it does;
		 * 4.4.2 only says a certificate SHOULD carry
		 * id-kp-bundleSecurity, so refusing is a policy rather than a
		 * conformance matter.
		 */

		if (e->cfg.ekuPolicy == TCPCLV4_EKUPOL_REQUIRE)
		{
			writeMemoNote("[?] tcpclv4: peer's certificate"
				      " carries no id-kp-bundleSecurity and"
				      " policy requires one;",
					conn->peerName);
			(void) tcpclv4SendSessTerm(conn,
					TMSG_TERM_CONTACT_FAILURE, false);
			return false;
		}

		if (e->cfg.ekuPolicy == TCPCLV4_EKUPOL_PREFER)
		{
			writeMemoNote("[i] tcpclv4: peer's certificate"
				      " carries no id-kp-bundleSecurity"
				      " (RFC 9174 4.4.5);",
					conn->peerName);
		}

		break;

	case TCPCLV4_EKU_ABSENT:
		/*
		 * No extension, so no restriction (RFC 5280 4.2.1.12) -
		 * usable, though not the profile 4.4.2 asks an issuer for.
		 * Say so once, so that the deviation is visible without being
		 * fatal to a working deployment.
		 */
		writeMemoNote("[i] tcpclv4: peer's certificate carries no"
			      " extended key usage (RFC 9174 4.4.2);",
				conn->peerName);
		break;

	default:
		break;
	}

	return true;
}

/*
 * Run the whole session establishment sequence on a fresh socket. Returns true
 * once the session is established, false otherwise.
 */
bool tcpclv4Establish(struct Tcpclv4Conn *conn)
{
	struct Tcpclv4Engine *e = conn->owner;
	bool		      enableTls = false;

	if (!exchangeContact(conn, &enableTls))
	{
		return false;
	}

	if (enableTls)
	{
		/*
		 * RFC 9174 4.4.3: the active entity is the TLS client, the
		 * passive entity the TLS server.
		 */
		conn->tls = tcpclv4TlsHandshake(&e->cfg,
				conn->activeRole ? e->clientCreds : e->serverCreds,
				conn->sock, conn->activeRole ? 0 : 1,
				conn->peerName);
		if (conn->tls == NULL)
		{
			/*
			 * RFC 9174 4.4.3: on handshake failure both entities
			 * close the TCP connection; there is no session yet to
			 * terminate.
			 */
			return false;
		}

		conn->peerAuthenticated = tcpclv4TlsPeerAuthenticated(conn->tls);

		/*
		 * RFC 9174 4.4.4.1: apply security policy to the key usage and
		 * extended key usage extensions, in accordance with RFC 5280
		 * and the profile of 4.4.2. Chain validation covers neither on
		 * its own, so a certificate issued for something else entirely
		 * would otherwise be taken as authenticating the peer, and
		 * everything resting on that certificate - the NODE-ID of
		 * 4.4.4.3 above all - would rest on it.
		 *
		 * The handshake refuses such a certificate itself.  This is
		 * for a session the TLS library took up again without judging
		 * the certificate anew, and it is what notes a certificate
		 * that is usable but short of the profile.
		 */
		if (!e->cfg.noVerify && !checkCertProfile(conn))
		{
			return false;
		}
	}

	/*
	 * RFC 9174 6.1 has a "Busy" reason for a node that cannot take on the
	 * session, and 4.3 already establishes that SESS_TERM before SESS_INIT
	 * is how the passive entity declines one (it is what a version
	 * mismatch sends).  Saying so is worth more to the peer than a bare
	 * close, which it can only read as a network fault: told "Busy", it
	 * backs off and comes back.
	 *
	 * This is deliberately after the handshake, since a message cannot be
	 * sent in the clear once Enable TLS was negotiated. The handshake is
	 * not free, which is why only a bounded few sessions past the limit
	 * are accepted this far (the accept thread closes the rest outright).
	 */
	if (tcpclv4ConnIsBusy(conn))
	{
		writeMemoNote("[?] tcpclv4 refusing a session, too many"
			      " sessions open:",
				conn->peerName);
		(void) tcpclv4SendSessTerm(conn, TMSG_TERM_BUSY, false);
		return false;
	}

	/*
	 * RFC 9174 4.4.3 has the active entity send SESS_INIT first; both
	 * directions are independent, so send ours right away and then read
	 * the peer's.
	 */
	if (!sendSessInit(conn) || !recvSessInit(conn))
	{
		return false;
	}

	/*
	 * The acquisition windows are taken now, whole, so that a node short
	 * of working memory turns the session down at the start (RFC 9174 6.1,
	 * "Resource Exhaustion") rather than failing it part way through a
	 * transfer.  Not being established, it also advances the reconnection
	 * backoff.
	 */
	if (!tcpclv4RxAllocWindows(conn))
	{
		writeMemoNote("[?] tcpclv4: no memory for a session's"
			      " acquisition windows; refusing",
				conn->peerName);
		(void) tcpclv4SendSessTerm(conn, TMSG_TERM_RESOURCE_EXHAUSTION,
				false);
		return false;
	}

	pthread_mutex_lock(&e->mutex);
	conn->state = TCS_ESTABLISHED;
	TCPCLV4_SET(conn->secSinceRx, 0);
	TCPCLV4_SET(conn->secSinceTx, 0);
	TCPCLV4_SET(conn->secSinceData, 0);
	pthread_cond_broadcast(&e->cond);
	pthread_mutex_unlock(&e->mutex);

	{
		char	    txt[512];
		const char *security;

		if (conn->tls == NULL)
		{
			security = "no TLS";
		}
		else if (!conn->peerAuthenticated)
		{
			security = "TLS, peer not verified";
		}
		else if (conn->nodeIdAuthenticated)
		{
			security = "TLS, node ID authenticated";
		}
		else
		{
			security = "TLS, node ID not authenticated";
		}

		isprintf(txt, sizeof(txt),
				"[i] tcpclv4 session established with '%s'"
				" (node '%s', %s, %s, keepalive %d s, segment"
				" MTU %" PRIu64 ").",
				conn->peerName,
				conn->peerNodeId[0] ? conn->peerNodeId : "unknown",
				security,
				conn->routeNodeId[0] == '\0' ? "inbound only" :
							       "bidirectional",
				conn->keepalive, conn->segmentMtu);
		writeMemo(txt);
	}

	return true;
}
