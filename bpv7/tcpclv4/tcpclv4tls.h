// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4tls.h: TLS backend interface for the TCPCLv4 convergence
 * layer.
 *
 * The session engine is backend-neutral; all
 * dependence on a specific TLS library is confined behind this
 * interface and implemented in one tcpclv4tls_<backend>.c file.
 *
 * RFC 9174 4.4.3 makes the active entity (the one that opened the TCP
 * connection) the TLS client and the passive entity the TLS server;
 * the passive entity supplies a certificate and requests one from the
 * active entity, so both roles need their own credentials.
 */

#ifndef TCPCLV4TLS_H
#define TCPCLV4TLS_H

#include "tcpclv4.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Credentials (cert / key / trust anchors), shared by every
 * connection of one engine.  Opaque; defined by the backend.
 */
typedef struct Tcpclv4TlsCreds Tcpclv4TlsCreds;

/* Per-connection TLS session.  Opaque; defined by the backend. */
typedef struct Tcpclv4TlsConn Tcpclv4TlsConn;

/*
 * The TLS library this build speaks through, named and versioned, for
 * the start-up log.  The backends differ in what they accept - see
 * bpv7/tcpclv4/README.md - so which one is running is worth recording
 * next to the certificate faults it reports.
 */
const char *tcpclv4TlsBackend(void);

/*
 * Allocate credentials from cfg for the TLS client (isServer == 0) or
 * the TLS server (isServer != 0) role.  Both roles require cert + key
 * per RFC 9174 4.4.3; peers are verified against cfg->caFile, or the
 * system trust store when none is given.  Returns NULL on failure.
 */
Tcpclv4TlsCreds *tcpclv4TlsCredsNew(const Tcpclv4Config *cfg, int isServer);
void		 tcpclv4TlsCredsFree(Tcpclv4TlsCreds *creds);

/*
 * Run the TLS handshake over the already-connected socket sock.
 * hostName is the DNS name of the passive entity, used for the SNI
 * server_name extension and certificate verification in the client
 * role (RFC 9174 4.4.3); it is ignored in the server role.  Returns
 * NULL on failure, in which case the caller closes the TCP
 * connection (RFC 9174 4.4.3).
 */
Tcpclv4TlsConn *tcpclv4TlsHandshake(const Tcpclv4Config *cfg,
		Tcpclv4TlsCreds *creds, int sock, int isServer,
		const char *hostName);

/* Send exactly len octets.  Returns len on success, -1 on failure. */
int tcpclv4TlsSend(Tcpclv4TlsConn *conn, const void *data, int len);

/*
 * Batch the next sends into as few TLS records as possible: cork,
 * send the pieces, then uncork to flush them.  Used to keep a TCPCL
 * segment's header and payload in one record rather than two.
 */
void tcpclv4TlsCork(Tcpclv4TlsConn *conn);
int  tcpclv4TlsUncork(Tcpclv4TlsConn *conn);

/*
 * Receive up to len octets.  Returns the number received (> 0), 0 on
 * orderly peer shutdown, or -1 on failure.
 */
int tcpclv4TlsRecv(Tcpclv4TlsConn *conn, void *into, int len);

/*
 * Non-zero if the peer supplied a certificate that validated against
 * the configured trust anchors.  RFC 9174 4.6 warns that an
 * unauthenticated peer node ID is not to be trusted for routing.
 */
int tcpclv4TlsPeerAuthenticated(Tcpclv4TlsConn *conn);

/*
 * Result of checking the peer's certificate against the TCPCL
 * certificate profile of RFC 9174 4.4.2.
 */
#define TCPCLV4_EKU_PRESENT   1	   /* Usable, and says so for TCPCL. */
#define TCPCLV4_EKU_ABSENT    0	   /* Unrestricted (RFC 5280 4.2.1.12). */
#define TCPCLV4_EKU_NO_BUNDLE 2	   /* Usable, but no id-kp-bundleSecurity. */
#define TCPCLV4_EKU_WRONG     (-1) /* Restricted, and not to this use. */
#define TCPCLV4_EKU_ERROR     (-2) /* No usable peer certificate. */

/*
 * Check the peer's end-entity certificate against the extended key
 * usage profile of RFC 9174 4.4.2, which asks for rather less than
 * one might assume: a TCPCL certificate SHOULD carry
 * id-kp-bundleSecurity and MAY carry id-kp-clientAuth and
 * id-kp-serverAuth, and is not obliged to carry an EKU extension at
 * all.  So there are three usable shapes and one that is not:
 *
 *   ABSENT        no extension, so no restriction (RFC 5280
 *                 4.2.1.12) - usable, though not the profile 4.4.2
 *                 asks an issuer for.
 *   PRESENT       carries id-kp-bundleSecurity, or
 *                 anyExtendedKeyUsage: the profile 4.4.5 recommends.
 *   NO_BUNDLE     carries the TLS purpose this role needs
 *                 (id-kp-serverAuth for the passive entity,
 *                 id-kp-clientAuth for the active one) but does not
 *                 say it is for TCPCL.
 *   WRONG         carries an extension naming none of those, so it
 *                 was issued for something else; using it here is
 *                 what RFC 5280 forbids.
 *
 * Returns one of TCPCLV4_EKU_*.
 */
int tcpclv4TlsCheckKeyPurpose(Tcpclv4TlsConn *conn);

/*
 * Result of checking the peer's certificate key usage (RFC 9174
 * 4.4.4.1, RFC 5280 4.2.1.3).
 */
#define TCPCLV4_KU_OK	  1    /* Present and allows a signature. */
#define TCPCLV4_KU_ABSENT 0    /* No extension, so no restriction. */
#define TCPCLV4_KU_WRONG  (-1) /* Present and forbids a signature. */
#define TCPCLV4_KU_ERROR  (-2) /* No usable peer certificate. */

/*
 * RFC 9174 4.4.4.1 has the entity apply security policy to the key
 * usage extension, if present, in accordance with RFC 5280 4.2.1.3
 * and the profile of 4.4.2 - which asks for digitalSignature, the
 * bit a TLS 1.3 handshake actually uses.  A certificate whose key
 * usage withholds it cannot have authenticated this handshake, so
 * accepting one would be accepting a signature its issuer said the
 * key was not for.  Returns one of TCPCLV4_KU_*.
 */
int tcpclv4TlsCheckKeyUsage(Tcpclv4TlsConn *conn);

/*
 * Result of validating an identity against certificate claims, in the
 * three-way form RFC 9174 4.4.4 defines.
 */
#define TCPCLV4_NODEID_SUCCESS 1    /* A NODE-ID is present and matches. */
#define TCPCLV4_NODEID_ABSENT  0    /* The certificate carries no NODE-ID. */
#define TCPCLV4_NODEID_FAILURE (-1) /* NODE-IDs present, none matches. */
#define TCPCLV4_NODEID_ERROR   (-2) /* No usable peer certificate. */

/*
 * Validate nodeId against the NODE-IDs of the peer's end-entity
 * certificate (RFC 9174 4.4.4.3), a NODE-ID being a subjectAltName
 * otherName of form id-on-bundleEID whose value is a node ID
 * (RFC 9174 4.4.1).  Returns one of TCPCLV4_NODEID_*.
 */
int tcpclv4TlsMatchNodeId(Tcpclv4TlsConn *conn, const char *nodeId);

/*
 * Tear down the TLS session.  When graceful is non-zero a close_notify
 * is sent first.  Does not close the underlying socket.
 */
void tcpclv4TlsClose(Tcpclv4TlsConn *conn, int graceful);

#ifdef __cplusplus
}
#endif

#endif /* TCPCLV4TLS_H */
