// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4tls_gnutls.c: GnuTLS backend for the TCPCLv4 convergence
 * layer (see tcpclv4tls.h).
 */

// clang-format off
#include "platform.h" /* First: its feature-test macros. */
// clang-format on

#include <gnutls/gnutls.h>
#include <gnutls/x509.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include "ion.h"
#include "tcpclv4.h"
#include "tcpclv4tls.h"
#include "tcpclv4x509.h"

/*
 * RFC 9174 4.4.3 requires the handshake to be TLS 1.3 ([RFC8446]) and
 * to follow BCP 195, so no earlier version is offered.
 */

#define TCPCLV4_TLS_PRIORITY "SECURE128"

/*
 * RFC 9174 4.4.3 requires TLS 1.3, so the version restriction is
 * appended to whatever the operator asked for rather than left to
 * them: -P chooses the cipher policy, not the protocol version.
 */
#define TCPCLV4_TLS_VERSIONS "-VERS-ALL:+VERS-TLS1.3"

struct Tcpclv4TlsCreds
{
	gnutls_certificate_credentials_t cred;
};

struct Tcpclv4TlsConn
{
	gnutls_session_t session;
	int		 peerAuthenticated;
	int		 isServer; /* We are the passive entity. */
};

const char *tcpclv4TlsBackend(void)
{
	static char name[64];

	isprintf(name, sizeof name, "GnuTLS %s", gnutls_check_version(NULL));
	return name;
}

Tcpclv4TlsCreds *tcpclv4TlsCredsNew(const Tcpclv4Config *cfg, int isServer)
{
	Tcpclv4TlsCreds *creds = MTAKE(sizeof(Tcpclv4TlsCreds));

	if (creds == NULL)
	{
		putErrmsg("tcpclv4: no memory for TLS credentials.", NULL);
		return NULL;
	}

	if (gnutls_certificate_allocate_credentials(&creds->cred) != 0)
	{
		putErrmsg("tcpclv4: can't allocate TLS credentials.", NULL);
		MRELEASE(creds);
		return NULL;
	}

	if (cfg->caFile[0] != '\0')
	{
		int rc = gnutls_certificate_set_x509_trust_file(creds->cred,
				cfg->caFile, GNUTLS_X509_FMT_PEM);

		if (rc < 1) /* Negative on error, 0 if it held no CA. */
		{
			putErrmsg("tcpclv4: can't load CA file.",
					rc < 0 ? gnutls_strerror(rc) :
						 cfg->caFile);
			gnutls_certificate_free_credentials(creds->cred);
			MRELEASE(creds);
			return NULL;
		}
	}
	else
	{
		gnutls_certificate_set_x509_system_trust(creds->cred);
	}

	/*
	 * RFC 9174 4.4.4.1 has the entity perform the certification
	 * path validation of RFC 5280, of which checking whether the
	 * issuer has withdrawn the certificate is a part (RFC 5280
	 * 6.3).  The RFC names OCSP as the way to ask that question
	 * and puts the distribution of revocation lists outside its
	 * scope (1.1), but a list is a file, and a file is something
	 * a disconnected node can be given in advance - or carried
	 * one over the DTN itself - where an OCSP responder is
	 * something it may have no way to reach.
	 *
	 * The lists have to be loaded after the trust anchors, which
	 * GnuTLS requires, and the check is turned on only with -R, so
	 * that a node without it behaves exactly as before.  The flag
	 * goes first: GnuTLS checks each list against the anchors as it
	 * is added, and only with the flag already set.
	 */

	if (cfg->crlFile[0] != '\0')
	{
		int rc;

		gnutls_certificate_set_flags(creds->cred,
				GNUTLS_CERTIFICATE_VERIFY_CRLS);
		rc = gnutls_certificate_set_x509_crl_file(creds->cred,
				cfg->crlFile, GNUTLS_X509_FMT_PEM);

		/*
		 * An operator who asked for revocation checking has
		 * to be told when it is not happening: a file that
		 * cannot be read, or that holds no list, leaves the
		 * node believing it checks revocation when it does
		 * not, and so does a list no trusted CA signed, which
		 * withdraws nothing they issued.  So this is fatal
		 * rather than a warning.
		 */

		if (rc < 1)
		{
			putErrmsg("tcpclv4: can't load CRL file.",
					rc < 0 ? gnutls_strerror(rc) :
						 cfg->crlFile);
			gnutls_certificate_free_credentials(creds->cred);
			MRELEASE(creds);
			return NULL;
		}
	}

	/*
	 * RFC 9174 4.4.3: the passive entity supplies a certificate
	 * and the active entity supplies one in response to the
	 * passive entity's certificate request, so both roles load
	 * the same end-entity credentials.
	 */

	if (cfg->certFile[0] != '\0' && cfg->keyFile[0] != '\0')
	{
		if (gnutls_certificate_set_x509_key_file(creds->cred,
				    cfg->certFile, cfg->keyFile,
				    GNUTLS_X509_FMT_PEM) != 0)
		{
			putErrmsg("tcpclv4: can't load cert/key.", cfg->certFile);
			gnutls_certificate_free_credentials(creds->cred);
			MRELEASE(creds);
			return NULL;
		}
	}
	else if (isServer)
	{
		putErrmsg("tcpclv4: TLS server role needs -c and -k.", NULL);
		gnutls_certificate_free_credentials(creds->cred);
		MRELEASE(creds);
		return NULL;
	}

	return creds;
}

void tcpclv4TlsCredsFree(Tcpclv4TlsCreds *creds)
{
	if (creds == NULL)
	{
		return;
	}

	gnutls_certificate_free_credentials(creds->cred);
	MRELEASE(creds);
}

Tcpclv4TlsConn *tcpclv4TlsHandshake(const Tcpclv4Config *cfg,
		Tcpclv4TlsCreds *creds, int sock, int isServer,
		const char *hostName)
{
	Tcpclv4TlsConn *conn;
	const char     *errPos = NULL;
	char priority[TCPCLV4_MAX_PRIORITY_LEN + sizeof(TCPCLV4_TLS_VERSIONS) + 1];
	int rc;

	isprintf(priority, sizeof(priority), "%s:%s",
			cfg->tlsPriority[0] == '\0' ? TCPCLV4_TLS_PRIORITY :
						      cfg->tlsPriority,
			TCPCLV4_TLS_VERSIONS);

	conn = MTAKE(sizeof(Tcpclv4TlsConn));
	if (conn == NULL)
	{
		putErrmsg("tcpclv4: no memory for TLS session.", NULL);
		return NULL;
	}

	memset(conn, 0, sizeof(*conn));
	conn->isServer = isServer;
	if (gnutls_init(&conn->session,
			    isServer ? GNUTLS_SERVER : GNUTLS_CLIENT) != 0)
	{
		putErrmsg("tcpclv4: can't init TLS session.", NULL);
		MRELEASE(conn);
		return NULL;
	}

	if (gnutls_priority_set_direct(conn->session, priority, &errPos) != 0)
	{
		putErrmsg("tcpclv4: bad TLS priority string.", errPos);
		gnutls_deinit(conn->session);
		MRELEASE(conn);
		return NULL;
	}

	gnutls_credentials_set(conn->session, GNUTLS_CRD_CERTIFICATE,
			creds->cred);

	if (isServer)
	{
		/*
		 * RFC 9174 4.4.3: "the passive entity SHALL request
		 * a client-side certificate".  Without -n the peer
		 * must also present one that validates.
		 */

		gnutls_certificate_server_set_request(conn->session,
				cfg->noVerify ? GNUTLS_CERT_REQUEST :
						GNUTLS_CERT_REQUIRE);
		if (!cfg->noVerify)
		{
			gnutls_session_set_verify_cert(conn->session, NULL, 0);
		}
	}
	else
	{
		/*
		 * RFC 9174 4.4.3: the ClientHello carries the passive
		 * entity's DNS name as server_name (never its node
		 * ID), and that name is what the certificate is
		 * checked against.
		 */

		if (hostName != NULL && *hostName != '\0')
		{
			gnutls_server_name_set(conn->session, GNUTLS_NAME_DNS,
					hostName, strlen(hostName));
		}

		if (!cfg->noVerify)
		{
			gnutls_session_set_verify_cert(conn->session, hostName,
					0);
		}
	}

	gnutls_transport_set_int(conn->session, sock);
	gnutls_handshake_set_timeout(conn->session,
			GNUTLS_DEFAULT_HANDSHAKE_TIMEOUT);

	do
	{
		rc = gnutls_handshake(conn->session);
	} while (rc < 0 && gnutls_error_is_fatal(rc) == 0);

	if (rc < 0)
	{
		/*
		 * "Certificate error" tells an operator nothing about
		 * which of the checks of RFC 9174 4.4.4 said no.  A
		 * withdrawn certificate in particular is a fact about
		 * the peer rather than about this node's
		 * configuration, and worth naming as such.
		 */

		unsigned int status = 0;

		if (!cfg->noVerify)
		{
			status = gnutls_session_get_verify_cert_status(conn->session);
		}

		/*
		 * The status is (unsigned) -1 when no verification
		 * result is available - a handshake that failed
		 * before the peer's certificate was ever weighed.
		 * Every bit is then set, this one included, so
		 * without this guard any handshake failure at all
		 * reports the peer as revoked.
		 */

		if (status != (unsigned int) -1 && (status & GNUTLS_CERT_REVOKED))
		{
			writeMemoNote("[?] tcpclv4: peer's certificate has"
				      " been revoked by its issuer;",
					(char *) (uintptr_t) hostName);
		}

		putErrmsg("tcpclv4: TLS handshake failed.", gnutls_strerror(rc));
		gnutls_deinit(conn->session);
		MRELEASE(conn);
		return NULL;
	}

	/*
	 * With verification enabled the handshake itself fails on an
	 * untrusted peer, so reaching here with a peer certificate
	 * present means the peer is authenticated.
	 */

	conn->peerAuthenticated = 0;
	if (!cfg->noVerify)
	{
		unsigned int	      count = 0;
		const gnutls_datum_t *certs;

		certs = gnutls_certificate_get_peers(conn->session, &count);
		conn->peerAuthenticated = (certs != NULL && count > 0);
	}

	return conn;
}

int tcpclv4TlsSend(Tcpclv4TlsConn *conn, const void *data, int len)
{
	const char *from = (const char *) data;
	int	    sent = 0;

	while (sent < len)
	{
		ssize_t n = gnutls_record_send(conn->session, from + sent,
				len - sent);

		if (n > 0)
		{
			sent += (int) n;
			continue;
		}

		if (n == GNUTLS_E_AGAIN || n == GNUTLS_E_INTERRUPTED)
		{
			continue;
		}

		return -1;
	}

	return len;
}

void tcpclv4TlsCork(Tcpclv4TlsConn *conn)
{
	gnutls_record_cork(conn->session);
}

int tcpclv4TlsUncork(Tcpclv4TlsConn *conn)
{
	for (;;)
	{
		int rc = gnutls_record_uncork(conn->session, GNUTLS_RECORD_WAIT);

		if (rc >= 0)
		{
			return 0;
		}

		if (rc == GNUTLS_E_AGAIN || rc == GNUTLS_E_INTERRUPTED)
		{
			continue;
		}

		return -1;
	}
}

int tcpclv4TlsRecv(Tcpclv4TlsConn *conn, void *into, int len)
{
	for (;;)
	{
		ssize_t n = gnutls_record_recv(conn->session, into, len);

		if (n >= 0)
		{
			return (int) n; /* 0 == orderly shutdown. */
		}

		if (n == GNUTLS_E_AGAIN || n == GNUTLS_E_INTERRUPTED)
		{
			continue;
		}

		if (n == GNUTLS_E_PREMATURE_TERMINATION)
		{
			return 0; /* Peer vanished; treat as EOF. */
		}

		return -1;
	}
}

int tcpclv4TlsPeerAuthenticated(Tcpclv4TlsConn *conn)
{
	return conn == NULL ? 0 : conn->peerAuthenticated;
}

/* Certificate profile */

/*
 * id-kp-bundleSecurity, the PKIX Extended Key Purpose RFC 9174 8.11
 * registers for a certificate usable with TCPCL security, and which
 * 4.4.5 recommends requiring of one that carries an EKU at all.
 */
#define TCPCLV4_OID_BUNDLE_SECURITY "1.3.6.1.5.5.7.3.35"

/*
 * Import the peer's end-entity certificate, which is the one whose
 * extensions govern this handshake.  Returns 0 on success.
 */

static int peerCert(Tcpclv4TlsConn *conn, gnutls_x509_crt_t *crt)
{
	const gnutls_datum_t *certs;
	unsigned int	      count = 0;

	certs = gnutls_certificate_get_peers(conn->session, &count);
	if (certs == NULL || count == 0)
	{
		return -1;
	}

	if (gnutls_x509_crt_init(crt) < 0)
	{
		return -1;
	}

	if (gnutls_x509_crt_import(*crt, &certs[0], GNUTLS_X509_FMT_DER) < 0)
	{
		gnutls_x509_crt_deinit(*crt);
		return -1;
	}

	return 0;
}

int tcpclv4TlsCheckKeyPurpose(Tcpclv4TlsConn *conn)
{
	gnutls_x509_crt_t crt;
	const char	 *tlsPurpose;
	unsigned int	  seq;
	int		  restricted = 0;
	int		  usable = 0;
	int		  forBundles = 0;

	if (conn == NULL || peerCert(conn, &crt) < 0)
	{
		return TCPCLV4_EKU_ERROR;
	}

	/*
	 * RFC 9174 4.4.3 makes the active entity the TLS client and
	 * the passive entity the TLS server, so the purpose wanted of
	 * the peer is the one for the role opposite ours.
	 */

	tlsPurpose = conn->isServer ? GNUTLS_KP_TLS_WWW_CLIENT :
				      GNUTLS_KP_TLS_WWW_SERVER;

	for (seq = 0;; seq++)
	{
		char	     oid[128];
		size_t	     oidLen = sizeof(oid);
		unsigned int critical;
		int	     rc;

		rc = gnutls_x509_crt_get_key_purpose_oid(crt, seq, oid, &oidLen,
				&critical);
		if (rc == GNUTLS_E_REQUESTED_DATA_NOT_AVAILABLE)
		{
			break; /* End of the list, or no extension at all. */
		}

		if (rc == GNUTLS_E_SHORT_MEMORY_BUFFER)
		{
			/*
			 * Too long to be an OID we know, but still a
			 * restriction.
			 */

			restricted = 1;
			continue;
		}

		if (rc < 0)
		{
			gnutls_x509_crt_deinit(crt);
			return TCPCLV4_EKU_ERROR;
		}

		restricted = 1;

		/*
		 * anyExtendedKeyUsage leaves the certificate usable
		 * for every purpose (RFC 5280 4.2.1.12), this one
		 * included.
		 */

		if (strcmp(oid, GNUTLS_KP_ANY) == 0)
		{
			usable = 1;
			forBundles = 1;
			continue;
		}

		if (strcmp(oid, TCPCLV4_OID_BUNDLE_SECURITY) == 0)
		{
			usable = 1;
			forBundles = 1;
			continue;
		}

		if (strcmp(oid, tlsPurpose) == 0)
		{
			usable = 1;
		}
	}

	gnutls_x509_crt_deinit(crt);

	if (!restricted)
	{
		return TCPCLV4_EKU_ABSENT;
	}

	if (!usable)
	{
		return TCPCLV4_EKU_WRONG;
	}

	return forBundles ? TCPCLV4_EKU_PRESENT : TCPCLV4_EKU_NO_BUNDLE;
}

int tcpclv4TlsCheckKeyUsage(Tcpclv4TlsConn *conn)
{
	gnutls_x509_crt_t crt;
	unsigned int	  usage = 0;
	unsigned int	  critical;
	int		  rc;

	if (conn == NULL || peerCert(conn, &crt) < 0)
	{
		return TCPCLV4_KU_ERROR;
	}

	rc = gnutls_x509_crt_get_key_usage(crt, &usage, &critical);
	gnutls_x509_crt_deinit(crt);

	if (rc == GNUTLS_E_REQUESTED_DATA_NOT_AVAILABLE)
	{
		return TCPCLV4_KU_ABSENT;
	}

	if (rc < 0)
	{
		return TCPCLV4_KU_ERROR;
	}

	/*
	 * RFC 9174 4.4.2 asks for digitalSignature, which is the bit
	 * a TLS 1.3 handshake uses: every cipher suite it offers
	 * authenticates the peer by a signature.
	 */

	return (usage & GNUTLS_KEY_DIGITAL_SIGNATURE) ? TCPCLV4_KU_OK :
							TCPCLV4_KU_WRONG;
}

/* NODE-ID authentication */

/*
 * id-on-bundleEID, the PKIX Other Name Form RFC 9174 8.10 registers
 * for a bundle endpoint ID.
 */
#define TCPCLV4_OID_BUNDLE_EID "1.3.6.1.5.5.7.8.11"

int tcpclv4TlsMatchNodeId(Tcpclv4TlsConn *conn, const char *nodeId)
{
	gnutls_x509_crt_t crt;
	unsigned int	  seq;
	int		  found = 0;
	int		  matched = 0;

	if (conn == NULL || nodeId == NULL || *nodeId == '\0')
	{
		return TCPCLV4_NODEID_ERROR;
	}

	/*
	 * Only the end-entity certificate identifies the entity
	 * (RFC 9174 4.4.4.3).
	 */

	if (peerCert(conn, &crt) < 0)
	{
		return TCPCLV4_NODEID_ERROR;
	}

	for (seq = 0; !matched; seq++)
	{
		unsigned char value[512];
		char	      oid[128];
		char	      uri[TCPCLV4_MAX_NODEID_LEN];
		size_t	      valueLen = sizeof value;
		size_t	      oidLen = sizeof oid;
		unsigned int  type = 0;
		int	      rc;

		rc = gnutls_x509_crt_get_subject_alt_name2(crt, seq, value,
				&valueLen, &type, NULL);
		if (rc == GNUTLS_E_REQUESTED_DATA_NOT_AVAILABLE)
		{
			break; /* End of the subjectAltName list. */
		}

		if (rc < 0 || type != GNUTLS_SAN_OTHERNAME)
		{
			/*
			 * Too large to be a node ID, or some other
			 * name form; either way, not a NODE-ID.
			 */

			continue;
		}

		if (gnutls_x509_crt_get_subject_alt_othername_oid(crt, seq, oid,
				    &oidLen) < 0)
		{
			continue;
		}

		if (strcmp(oid, TCPCLV4_OID_BUNDLE_EID) != 0)
		{
			continue;
		}

		if (tcpclv4X509BundleEid(value, valueLen, uri, sizeof uri) < 0)
		{
			continue; /* Malformed; not a NODE-ID we can use. */
		}

		if (!tcpclv4X509IsNodeId(uri))
		{
			continue;
		}

		found = 1;
		if (strcmp(uri, nodeId) == 0)
		{
			matched = 1;
		}
	}

	gnutls_x509_crt_deinit(crt);
	if (matched)
	{
		return TCPCLV4_NODEID_SUCCESS;
	}

	return found ? TCPCLV4_NODEID_FAILURE : TCPCLV4_NODEID_ABSENT;
}

void tcpclv4TlsClose(Tcpclv4TlsConn *conn, int graceful)
{
	if (conn == NULL)
	{
		return;
	}

	if (graceful)
	{
		oK(gnutls_bye(conn->session, GNUTLS_SHUT_WR));
	}

	gnutls_deinit(conn->session);
	MRELEASE(conn);
}
