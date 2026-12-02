// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen
// SPDX-FileCopyrightText: 2026, California Institute of Technology. ALL RIGHTS RESERVED. U.S. Government sponsorship acknowledged.

/*
 * tcpclv4tls_openssl.c: OpenSSL backend for the TCPCLv4 convergence layer (see
 * tcpclv4tls.h).
 */

// clang-format off
#include "platform.h" /* First: its feature-test macros. */
// clang-format on

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/obj_mac.h>
#include <openssl/objects.h>
#include <openssl/opensslv.h>
#include <openssl/prov_ssl.h>
#include <openssl/safestack.h>
#include <openssl/ssl.h>
#include <openssl/ssl3.h>
#include <openssl/tls1.h>
#include <openssl/types.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include "ion.h"
#include "tcpclv4.h"
#include "tcpclv4tls.h"
#include "tcpclv4tlslock.h"
#include "tcpclv4x509.h"

/*
 * RFC 9174 4.4.3 requires the handshake to be TLS 1.3, which OpenSSL has had
 * since 1.1.1.  That release line is long out of support, and 3.0 is what the
 * distributions ship, so 3.0 is the floor.  LibreSSL shares the header names
 * but not all of the API used here.
 */
#if OPENSSL_VERSION_NUMBER < 0x30000000L || defined(LIBRESSL_VERSION_NUMBER)
#error "The TCPCLv4 OpenSSL backend needs OpenSSL 3.0 or later."
#endif

/*
 * How long a handshake may take before the connection is abandoned. The
 * sockets of this CLA are blocking, so without a deadline a peer that opens a
 * connection and then says nothing would hold a session slot and its threads
 * for as long as it liked (RFC 9174 7.10).
 */
#define TCPCLV4_TLS_HANDSHAKE_SEC 40

/*
 * How long a close_notify may wait for room on the socket.  It is a courtesy
 * to a peer whose session has already ended cleanly, and is not worth holding
 * the session's teardown for any longer.
 */
#define TCPCLV4_TLS_CLOSE_SEC	  5

/*
 * Corked sends are gathered here and written as one record, so that a
 * segment's header and its payload do not go out as two.  One record's worth
 * is the most that gathering can save; past that the library splits the write
 * anyway.
 */
#define TCPCLV4_TLS_CORK_BUFSZ	  SSL3_RT_MAX_PLAIN_LENGTH

#ifdef MSG_NOSIGNAL
#define TCPCLV4_SEND_FLAGS (MSG_DONTWAIT | MSG_NOSIGNAL)
#else
#define TCPCLV4_SEND_FLAGS MSG_DONTWAIT
#endif

/*
 * OpenSSL reads and writes the connection through a BIO of this backend's own,
 * made once per configuration.
 */
struct Tcpclv4TlsCreds
{
	SSL_CTX	   *ctx;
	BIO_METHOD *socketBio;
};

/*
 * An SSL object may not be used by two threads at once, and a session has two:
 * its receiver reads while a sender writes.  So every call into the SSL object
 * is made with lock held, and lock is never held across a wait - the socket is
 * read and written without blocking, and a thread that finds it not ready lets
 * go of the lock and polls. A sender stalled on a full socket thus never keeps
 * the receiver from the acknowledgments that would drain it, and the other way
 * round; and as the lock serves its takers in turn, a receiver reading record
 * after record does not shut the senders out either.
 *
 * One per connection, taken from ION working memory (MTAKE) rather than the
 * process heap, so tcpclv4 allocates no heap after start-up as ION's flight
 * rules require.  It carries a record-sized gathering buffer, so size a node's
 * working memory for that buffer at its session limit (-L).  OpenSSL's own
 * record buffers still come from the C heap beside it.
 */
struct Tcpclv4TlsConn
{
	SSL		     *ssl;
	struct Tcpclv4TlsLock lock;
	int		      sock;
	bool		      isServer;	    /* We are the passive entity. */
	bool		      peerAuthenticated;
	enum Tcpclv4EkuPolicy ekuPolicy;
	long		      verdict;	    /* Why the peer was refused. */
	const char	     *profileFault; /* Or NULL: the profile is met. */
	bool		      eof;	    /* The peer closed the stream. */
	int		      sockErrno;    /* Of the last socket failure. */
	bool		      failed;	    /* No close_notify after this. */
	bool		      corked;
	size_t		      corkLen;
	unsigned char	      corkBuf[TCPCLV4_TLS_CORK_BUFSZ];
};

const char *tcpclv4TlsBackend(void)
{
	return OpenSSL_version(OPENSSL_VERSION);
}

/*
 * Render the first error OpenSSL queued on this thread for putErrmsg, and
 * clear the queue.
 */
static char *tlsErr(const struct Tcpclv4TlsConn *conn, char *into, size_t cap)
{
	unsigned long code = ERR_peek_error();

	if (code != 0)
	{
		ERR_error_string_n(code, into, cap);
	}
	else if (conn != NULL && conn->eof)
	{
		istrcpy(into, "connection closed by peer", cap);
	}
	else
	{
		istrcpy(into, "no error detail", cap);
	}

	ERR_clear_error();
	return into;
}

/* Transport */

/*
 * OpenSSL reads and writes the session engine's socket through these. The
 * socket is blocking, and stays so for the engine's sake; each call here asks
 * for that one call not to block instead.
 */
static int bioWrite(BIO *bio, const char *from, size_t len, size_t *written)
{
	struct Tcpclv4TlsConn *conn = (struct Tcpclv4TlsConn *) BIO_get_data(bio);
	ssize_t n;

	BIO_clear_retry_flags(bio);
	n = send(conn->sock, from, len, TCPCLV4_SEND_FLAGS);
	if (n >= 0)
	{
		*written = (size_t) n;
		return 1;
	}

	if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
	{
		BIO_set_retry_write(bio);
		return 0;
	}

	conn->sockErrno = errno;
	return 0;
}

static int bioRead(BIO *bio, char *into, size_t len, size_t *readbytes)
{
	struct Tcpclv4TlsConn *conn = (struct Tcpclv4TlsConn *) BIO_get_data(bio);
	ssize_t n;

	BIO_clear_retry_flags(bio);
	n = recv(conn->sock, into, len, MSG_DONTWAIT);
	if (n > 0)
	{
		*readbytes = (size_t) n;
		return 1;
	}

	if (n == 0)
	{
		conn->eof = true;
		return 0;
	}

	if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
	{
		BIO_set_retry_read(bio);
		return 0;
	}

	conn->sockErrno = errno;
	return 0;
}

static long bioCtrl(BIO *bio, int cmd, long num, void *ptr)
{
	struct Tcpclv4TlsConn *conn = (struct Tcpclv4TlsConn *) BIO_get_data(bio);

	(void) num;
	(void) ptr;
	switch (cmd)
	{
	case BIO_CTRL_FLUSH: /* Nothing is held back here. */
		return 1;

	case BIO_CTRL_EOF:
		return conn != NULL && conn->eof;

	default:
		return 0;
	}
}

static BIO_METHOD *newSocketBio(void)
{
	BIO_METHOD *method;
	int	    type = BIO_get_new_index();

	if (type == -1)
	{
		return NULL;
	}

	method = BIO_meth_new(type | BIO_TYPE_SOURCE_SINK, "tcpclv4 socket");
	if (method == NULL)
	{
		return NULL;
	}

	if (BIO_meth_set_write_ex(method, bioWrite) != 1 ||
			BIO_meth_set_read_ex(method, bioRead) != 1 ||
			BIO_meth_set_ctrl(method, bioCtrl) != 1)
	{
		BIO_meth_free(method);
		return NULL;
	}

	return method;
}

/*
 * Wait up to timeoutMs (-1: for ever) for the socket to be ready for events.
 * Returns 0 when it is - or has failed, which the next call on it reports -
 * and -1 on timeout.
 */
static int waitFor(int sock, short events, int timeoutMs)
{
	struct pollfd pfd;
	int	      rc;

	pfd.fd = sock;
	pfd.events = events;
	pfd.revents = 0;
	do
	{
		rc = poll(&pfd, 1, timeoutMs);
	} while (rc < 0 && errno == EINTR);

	return rc > 0 ? 0 : -1;
}

static time_t monotonicSec(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec;
}

/* Credentials */

static void credsDestroy(struct Tcpclv4TlsCreds *creds)
{
	SSL_CTX_free(creds->ctx);
	BIO_meth_free(creds->socketBio);
	MRELEASE(creds);
}

/*
 * A key file that wants a passphrase is refused rather than prompted for: a
 * daemon has no terminal to ask on.
 */
static int noPassphrase(char *buf, int size, int rwflag, void *userdata)
{
	(void) buf;
	(void) size;
	(void) rwflag;
	(void) userdata;
	return 0;
}

/*
 * Non-zero when name is a TLS 1.3 ciphersuite this OpenSSL has.  It drops a
 * name it does not know without a word, so a misspelt -P would leave the node
 * offering less than the operator asked for, or nothing at all; each name is
 * therefore tried on its own first.
 */
static bool knownSuite(SSL_CTX *ctx, const char *name)
{
	STACK_OF(SSL_CIPHER) * list;
	int i;

	if (SSL_CTX_set_ciphersuites(ctx, name) != 1)
	{
		return false;
	}

	list = SSL_CTX_get_ciphers(ctx);
	for (i = 0; i < sk_SSL_CIPHER_num(list); i++)
	{
		const SSL_CIPHER *suite = sk_SSL_CIPHER_value(list, i);

		if (strcmp(SSL_CIPHER_get_version(suite), "TLSv1.3") == 0 &&
				strcmp(SSL_CIPHER_get_name(suite), name) == 0)
		{
			return true;
		}
	}

	return false;
}

/*
 * Apply -P, which under this backend names TLS 1.3 ciphersuites in OpenSSL's
 * spelling (the IANA names).  Returns true on success.
 */
static bool setCiphersuites(SSL_CTX *ctx, const char *priority)
{
	char  copy[TCPCLV4_MAX_PRIORITY_LEN];
	char *state = NULL;
	char *cursor;
	int   count = 0;

	istrcpy(copy, priority, sizeof(copy));
	for (cursor = strtok_r(copy, ":", &state); cursor != NULL;
			cursor = strtok_r(NULL, ":", &state))
	{
		if (!knownSuite(ctx, cursor))
		{
			ERR_clear_error();
			putErrmsg("tcpclv4: unknown TLS ciphersuite.", cursor);
			return false;
		}

		count++;
	}

	if (count == 0)
	{
		putErrmsg("tcpclv4: no TLS ciphersuite named.", priority);
		return false;
	}

	if (SSL_CTX_set_ciphersuites(ctx, priority) != 1)
	{
		ERR_clear_error();
		putErrmsg("tcpclv4: bad TLS ciphersuite list.", priority);
		return false;
	}

	return true;
}

/*
 * Whether a trust anchor that may sign revocation lists signed each list in
 * the store.  OpenSSL takes a list in unchecked, and at the handshake looks
 * only for those whose issuer issued the certificate at hand: one no anchor
 * signed would sit there withdrawing nothing they issued, while the node
 * believed it checked revocation.  This routine checks each list against the
 * anchors up front instead.  The lists are gathered first, since
 * looking an anchor up by name may add it to the store being walked.  Returns
 * true when every list was so signed, else false with the reason in why.
 */
static bool checkCrlIssuers(X509_STORE *store, char *why, int cap)
{
	/*
	 * X509_STORE_get1_objects (OpenSSL 3.3 and later) returns a copy the
	 * caller owns and must free; the deprecated get0 form, which OpenSSL 4
	 * no longer offers, returns the store's own list.  The list is only
	 * read here either way.
	 */
#if OPENSSL_VERSION_NUMBER >= 0x30300000L
	STACK_OF(X509_OBJECT) *objects = X509_STORE_get1_objects(store);
#else
	STACK_OF(X509_OBJECT) *objects = X509_STORE_get0_objects(store);
#endif
	STACK_OF(X509_CRL) *crls = sk_X509_CRL_new_null();
	X509_STORE_CTX *ctx = X509_STORE_CTX_new();
	bool		result = true;
	int		i;

	if (objects == NULL || crls == NULL || ctx == NULL ||
			X509_STORE_CTX_init(ctx, store, NULL, NULL) != 1)
	{
		istrcpy(why, "no memory to check the lists", cap);
		result = false;
	}

	for (i = 0; result && i < sk_X509_OBJECT_num(objects); i++)
	{
		X509_OBJECT *object = sk_X509_OBJECT_value(objects, i);
		X509_CRL    *crl = X509_OBJECT_get0_X509_CRL(object);

		if (crl == NULL)
		{
			continue; /* A trust anchor. */
		}

		if (X509_CRL_up_ref(crl) != 1)
		{
			istrcpy(why, "no memory to check the lists", cap);
			result = false;
		}
		else if (sk_X509_CRL_push(crls, crl) < 1)
		{
			X509_CRL_free(crl);
			istrcpy(why, "no memory to check the lists", cap);
			result = false;
		}
	}

	for (i = 0; result && i < sk_X509_CRL_num(crls); i++)
	{
		X509_CRL *crl = sk_X509_CRL_value(crls, i);
		STACK_OF(X509) * anchors;
		bool signedBy = false;
		int  j;

		anchors = X509_STORE_CTX_get1_certs(ctx,
				X509_CRL_get_issuer(crl));
		for (j = 0; !signedBy && j < sk_X509_num(anchors); j++)
		{
			X509	 *anchor = sk_X509_value(anchors, j);
			EVP_PKEY *key = X509_get0_pubkey(anchor);

			signedBy = (X509_get_key_usage(anchor) & KU_CRL_SIGN) &&
					key != NULL &&
					X509_CRL_verify(crl, key) == 1;
		}

		sk_X509_pop_free(anchors, X509_free);
		if (!signedBy)
		{
			char issuer[128];

			X509_NAME_oneline(X509_CRL_get_issuer(crl), issuer,
					sizeof(issuer));
			isprintf(why, cap,
					"no trust anchor signed the list of %s",
					issuer);
			result = false;
		}
	}

	sk_X509_CRL_pop_free(crls, X509_CRL_free);
	X509_STORE_CTX_free(ctx);
#if OPENSSL_VERSION_NUMBER >= 0x30300000L
	sk_X509_OBJECT_pop_free(objects, X509_OBJECT_free);
#endif
	ERR_clear_error();
	return result;
}

struct Tcpclv4TlsCreds *tcpclv4TlsCredsNew(const struct Tcpclv4Config *cfg,
		bool						       isServer)
{
	struct Tcpclv4TlsCreds *creds = MTAKE(sizeof(struct Tcpclv4TlsCreds));
	char			err[256];

	if (creds == NULL)
	{
		putErrmsg("tcpclv4: no memory for TLS credentials.", NULL);
		return NULL;
	}

	memset(creds, 0, sizeof(*creds));
	ERR_clear_error();
	creds->ctx = SSL_CTX_new(isServer ? TLS_server_method() :
					    TLS_client_method());
	creds->socketBio = newSocketBio();
	if (creds->ctx == NULL || creds->socketBio == NULL)
	{
		putErrmsg("tcpclv4: can't set up TLS configuration.",
				tlsErr(NULL, err, sizeof(err)));
		credsDestroy(creds);
		return NULL;
	}

	/*
	 * RFC 9174 4.4.3 requires TLS 1.3, so no earlier version is offered;
	 * -P chooses the ciphersuites within it, not the protocol version.
	 * Without -P, OpenSSL's own list applies, which leaves out
	 * TLS_AES_128_CCM_8_SHA256 - the one TLS 1.3 suite with a truncated
	 * authentication tag, which BCP 195 asks not be negotiated (RFC 9325
	 * 4.2).
	 */
	if (SSL_CTX_set_min_proto_version(creds->ctx, TLS1_3_VERSION) != 1 ||
			SSL_CTX_set_max_proto_version(creds->ctx,
					TLS1_3_VERSION) != 1)
	{
		putErrmsg("tcpclv4: can't restrict TLS to version 1.3.",
				tlsErr(NULL, err, sizeof(err)));
		credsDestroy(creds);
		return NULL;
	}

	if (cfg->tlsPriority[0] != '\0' &&
			!setCiphersuites(creds->ctx, cfg->tlsPriority))
	{
		credsDestroy(creds);
		return NULL;
	}

	/*
	 * A session's sends are resumed record by record after the socket
	 * fills, and may be resumed from a different buffer once corked; reads
	 * take whatever the socket has, rather than a record header and then
	 * its body.  Sessions are not resumed, so no tickets are issued and
	 * none are kept.
	 */
	SSL_CTX_set_mode(creds->ctx,
			SSL_MODE_ENABLE_PARTIAL_WRITE |
					SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
	SSL_CTX_set_read_ahead(creds->ctx, 1);
	SSL_CTX_set_session_cache_mode(creds->ctx, SSL_SESS_CACHE_OFF);
	(void) SSL_CTX_set_num_tickets(creds->ctx, 0);
	SSL_CTX_set_default_passwd_cb(creds->ctx, noPassphrase);

	/*
	 * OpenSSL applies the web PKI's rule to the peer's extended key usage:
	 * id-kp-serverAuth of a server, id-kp-clientAuth of a client, and
	 * nothing else will do.  RFC 9174 4.4.2 asks for something different:
	 * a TCPCL certificate SHOULD carry id-kp-bundleSecurity and MAY carry
	 * the TLS purposes, so the very profile 4.4.5 recommends names no TLS
	 * purpose at all, and that rule would refuse it.  So the chain is
	 * verified for no purpose in particular, and the purpose is weighed by
	 * tcpclv4TlsCheckKeyPurpose below, which the session engine applies
	 * together with the -B policy.  Everything else about the chain -
	 * signatures, validity, CA constraints, the name - the handshake still
	 * checks.
	 */

	if (SSL_CTX_set_purpose(creds->ctx, X509_PURPOSE_ANY) != 1)
	{
		putErrmsg("tcpclv4: can't set certificate purpose.",
				tlsErr(NULL, err, sizeof(err)));
		credsDestroy(creds);
		return NULL;
	}

	if (cfg->caFile[0] != '\0')
	{
		/*
		 * Fails on a file holding no certificate, as well as on one
		 * that cannot be read.
		 */
		if (SSL_CTX_load_verify_file(creds->ctx, cfg->caFile) != 1)
		{
			putErrmsg("tcpclv4: can't load CA file.",
					tlsErr(NULL, err, sizeof(err)));
			credsDestroy(creds);
			return NULL;
		}
	}
	else if (SSL_CTX_set_default_verify_paths(creds->ctx) != 1)
	{
		putErrmsg("tcpclv4: can't load the system trust store.",
				tlsErr(NULL, err, sizeof(err)));
		credsDestroy(creds);
		return NULL;
	}

	/*
	 * RFC 9174 4.4.4.1 has the entity perform the certification path
	 * validation of RFC 5280, of which checking whether the issuer has
	 * withdrawn the certificate is a part (RFC 5280 6.3).  The RFC names
	 * OCSP as the way to ask that question and puts the distribution of
	 * revocation lists outside its scope (1.1), but a list is a file, and
	 * a file is something a disconnected node can be given in advance - or
	 * carried one over the DTN itself - where an OCSP responder is
	 * something it may have no way to reach.
	 *
	 * Every certificate of the chain is checked against the list its
	 * issuer published, where one was loaded; see verifyCert for the
	 * issuer that published none.
	 */
	if (cfg->crlFile[0] != '\0')
	{
		X509_STORE  *store = SSL_CTX_get_cert_store(creds->ctx);
		X509_LOOKUP *lookup =
				X509_STORE_add_lookup(store, X509_LOOKUP_file());

		/*
		 * An operator who asked for revocation checking has to be told
		 * when it is not happening: a file that cannot be read, or
		 * that holds no list, leaves the node believing it checks
		 * revocation when it does not, and so does a list no trusted
		 * CA signed, which withdraws nothing they issued.  So this is
		 * fatal rather than a warning.
		 */

		if (lookup == NULL ||
				X509_load_crl_file(lookup, cfg->crlFile,
						X509_FILETYPE_PEM) < 1)
		{
			putErrmsg("tcpclv4: can't load CRL file.",
					tlsErr(NULL, err, sizeof(err)));
			credsDestroy(creds);
			return NULL;
		}

		if (!checkCrlIssuers(store, err, sizeof(err)))
		{
			putErrmsg("tcpclv4: can't load CRL file.", err);
			credsDestroy(creds);
			return NULL;
		}

		X509_STORE_set_flags(store,
				X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL);
	}

	/*
	 * RFC 9174 4.4.3: the passive entity supplies a certificate and the
	 * active entity supplies one in response to the passive entity's
	 * certificate request, so both roles load the same end-entity
	 * credentials.
	 */
	if (cfg->certFile[0] != '\0' && cfg->keyFile[0] != '\0')
	{
		if (SSL_CTX_use_certificate_chain_file(creds->ctx,
				    cfg->certFile) != 1 ||
				SSL_CTX_use_PrivateKey_file(creds->ctx,
						cfg->keyFile,
						SSL_FILETYPE_PEM) != 1 ||
				SSL_CTX_check_private_key(creds->ctx) != 1)
		{
			putErrmsg("tcpclv4: can't load cert/key.",
					tlsErr(NULL, err, sizeof(err)));
			credsDestroy(creds);
			return NULL;
		}
	}
	else if (isServer)
	{
		putErrmsg("tcpclv4: TLS server role needs -c and -k.", NULL);
		credsDestroy(creds);
		return NULL;
	}

	return creds;
}

void tcpclv4TlsCredsFree(struct Tcpclv4TlsCreds *creds)
{
	if (creds == NULL)
	{
		return;
	}

	credsDestroy(creds);
}

/* Handshake */

static const char *certProfileFault(const struct Tcpclv4TlsConn *conn, X509 *crt);

/*
 * Judge the peer's certificates as RFC 9174 4.4.4.1 requires.
 *
 * With -R, OpenSSL refuses a certificate whose issuer published no list in the
 * file, as though a list it was never given might have named it.  This backend
 * overrides that: -R makes the lists given authoritative, so a certificate no
 * list names still passes.
 *
 * A chain that validates is not enough: the end-entity certificate must also
 * meet the profile of 4.4.2, or one issued for something else entirely would
 * be taken as authenticating the peer.
 *
 * Whatever refuses the peer, 4.4.4.1 has the handshake fail with a
 * "bad_certificate" alert, where OpenSSL would pick an alert by cause.  So the
 * cause is kept for the log and the verdict handed back is the one OpenSSL
 * answers with that alert.
 */
static int verifyCert(int ok, X509_STORE_CTX *store)
{
	SSL *ssl = X509_STORE_CTX_get_ex_data(store,
			SSL_get_ex_data_X509_STORE_CTX_idx());
	struct Tcpclv4TlsConn *conn = ssl == NULL ? NULL : SSL_get_app_data(ssl);
	int verdict = X509_STORE_CTX_get_error(store);

	if (!ok && verdict == X509_V_ERR_UNABLE_TO_GET_CRL)
	{
		X509_STORE_CTX_set_error(store, X509_V_OK);
		return 1;
	}

	if (ok && conn != NULL && X509_STORE_CTX_get_error_depth(store) == 0)
	{
		conn->profileFault = certProfileFault(conn,
				X509_STORE_CTX_get_current_cert(store));
		if (conn->profileFault != NULL)
		{
			verdict = X509_V_ERR_INVALID_PURPOSE;
			ok = 0;
		}
	}

	if (!ok)
	{
		if (conn != NULL)
		{
			conn->verdict = verdict;
		}

		X509_STORE_CTX_set_error(store, X509_V_ERR_CERT_REJECTED);
	}

	return ok;
}

/*
 * -n in the server role: a certificate is still requested, as RFC 9174 4.4.3
 * has the passive entity do, but not judged.
 */
static int acceptAnyCert(int ok, X509_STORE_CTX *store)
{
	(void) ok;
	(void) store;
	return 1;
}

/*
 * RFC 9174 4.4.3: the ClientHello carries the passive entity's DNS name as
 * server_name (never its node ID), and that name is what the certificate is
 * checked against.  A duct that names an address instead is checked against
 * the certificate's iPAddress entries, and sends no server_name, which may not
 * carry an address (RFC 6066 3).  Returns true on success.
 */
static bool setServerName(struct Tcpclv4TlsConn *conn,
		const struct Tcpclv4Config *cfg, const char *hostName)
{
	unsigned char addr[sizeof(struct in6_addr)];
	bool	      isAddress;

	if (hostName == NULL || *hostName == '\0')
	{
		return true;
	}

	isAddress = inet_pton(AF_INET, hostName, addr) == 1 ||
			inet_pton(AF_INET6, hostName, addr) == 1;
	if (!isAddress &&
			SSL_set_tlsext_host_name(conn->ssl,
					(char *) (uintptr_t) hostName) != 1)
	{
		return false;
	}

	if (cfg->noVerify)
	{
		return true;
	}

	if (isAddress)
	{
		return X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(conn->ssl),
				       hostName) == 1;
	}

	SSL_set_hostflags(conn->ssl, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
	return X509_VERIFY_PARAM_set1_host(SSL_get0_param(conn->ssl), hostName,
			       0) == 1;
}

/*
 * Say why a handshake failed, and which of the checks of RFC 9174 4.4.4
 * refused the peer if one did.  "Certificate verify failed" tells an operator
 * nothing about which, and a withdrawn certificate in particular is a fact
 * about the peer rather than about this node's configuration, and worth naming
 * as such.
 */
static void reportFailure(struct Tcpclv4TlsConn *conn,
		const struct Tcpclv4Config *cfg, const char *hostName)
{
	long verdict = conn->verdict;
	char err[256];

	if (!cfg->noVerify && conn->profileFault != NULL)
	{
		writeMemoNote((char *) (uintptr_t) conn->profileFault,
				(char *) (uintptr_t) hostName);
	}
	else if (!cfg->noVerify && verdict != X509_V_OK)
	{
		if (verdict == X509_V_ERR_CERT_REVOKED)
		{
			writeMemoNote("[?] tcpclv4: peer's certificate has"
				      " been revoked by its issuer;",
					(char *) (uintptr_t) hostName);
		}

		writeMemoNote("[?] tcpclv4: peer's certificate was refused;",
				(char *) (uintptr_t)
						X509_verify_cert_error_string(verdict));
	}

	/*
	 * A failure of the socket itself leaves OpenSSL nothing to say about
	 * it.
	 */
	if (ERR_peek_error() == 0 && conn->sockErrno != 0)
	{
		errno = conn->sockErrno;
		putSysErrmsg("tcpclv4: TLS handshake failed", hostName);
		return;
	}

	putErrmsg("tcpclv4: TLS handshake failed.",
			tlsErr(conn, err, sizeof(err)));
}

static void connFree(struct Tcpclv4TlsConn *conn)
{
	SSL_free(conn->ssl); /* And the BIO with it. */
	tcpclv4TlsLockDestroy(&conn->lock);
	MRELEASE(conn);
}

struct Tcpclv4TlsConn *tcpclv4TlsHandshake(const struct Tcpclv4Config *cfg,
		struct Tcpclv4TlsCreds *creds, int sock, bool isServer,
		const char *hostName)
{
	struct Tcpclv4TlsConn *conn;
	BIO		      *bio = NULL;
	char		       err[256];
	time_t		       deadline;

	conn = MTAKE(sizeof(struct Tcpclv4TlsConn));
	if (conn == NULL)
	{
		putErrmsg("tcpclv4: no memory for TLS session.", NULL);
		return NULL;
	}

	memset(conn, 0, sizeof(*conn));
	conn->sock = sock;
	conn->isServer = isServer;
	conn->ekuPolicy = cfg->ekuPolicy;
	conn->verdict = X509_V_OK;
	if (!tcpclv4TlsLockInit(&conn->lock))
	{
		putErrmsg("tcpclv4: can't init TLS session lock.", NULL);
		MRELEASE(conn);
		return NULL;
	}

	ERR_clear_error();
	conn->ssl = SSL_new(creds->ctx);
	if (conn->ssl != NULL)
	{
		bio = BIO_new(creds->socketBio);
	}

	if (bio == NULL)
	{
		putErrmsg("tcpclv4: can't init TLS session.",
				tlsErr(conn, err, sizeof(err)));
		connFree(conn);
		return NULL;
	}

	BIO_set_data(bio, conn);
	BIO_set_init(bio, 1);
	SSL_set_bio(conn->ssl, bio, bio);
	SSL_set_app_data(conn->ssl, conn);

	if (isServer)
	{
		/*
		 * RFC 9174 4.4.3: "the passive entity SHALL request a
		 * client-side certificate".  Without -n the peer must also
		 * present one that validates.
		 */
		if (cfg->noVerify)
		{
			SSL_set_verify(conn->ssl, SSL_VERIFY_PEER, acceptAnyCert);
		}
		else
		{
			SSL_set_verify(conn->ssl,
					SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
					verifyCert);
		}

		SSL_set_accept_state(conn->ssl);
	}
	else
	{
		if (!setServerName(conn, cfg, hostName))
		{
			putErrmsg("tcpclv4: can't set TLS server name.",
					tlsErr(conn, err, sizeof(err)));
			connFree(conn);
			return NULL;
		}

		SSL_set_verify(conn->ssl,
				cfg->noVerify ? SSL_VERIFY_NONE : SSL_VERIFY_PEER,
				cfg->noVerify ? NULL : verifyCert);
		SSL_set_connect_state(conn->ssl);
	}

	/*
	 * No other thread knows of this session yet, so the lock is not needed
	 * until the handshake is over.
	 */
	deadline = monotonicSec() + TCPCLV4_TLS_HANDSHAKE_SEC;
	for (;;)
	{
		int    rc;
		int    sslErr;
		time_t left;

		ERR_clear_error();
		rc = SSL_do_handshake(conn->ssl);
		if (rc == 1)
		{
			break;
		}

		sslErr = SSL_get_error(conn->ssl, rc);
		if (sslErr != SSL_ERROR_WANT_READ &&
				sslErr != SSL_ERROR_WANT_WRITE)
		{
			reportFailure(conn, cfg, hostName);
			connFree(conn);
			return NULL;
		}

		left = deadline - monotonicSec();
		if (left <= 0 ||
				waitFor(sock,
						sslErr == SSL_ERROR_WANT_READ ?
								POLLIN :
								POLLOUT,
						(int) left * 1000) < 0)
		{
			putErrmsg("tcpclv4: TLS handshake timed out.", hostName);
			connFree(conn);
			return NULL;
		}
	}

	/*
	 * With verification enabled the handshake itself fails on an untrusted
	 * peer, and the passive entity insists on a certificate, so reaching
	 * here with one means the peer is authenticated.
	 */
	conn->peerAuthenticated = false;
	if (!cfg->noVerify)
	{
		conn->peerAuthenticated =
				SSL_get0_peer_certificate(conn->ssl) != NULL &&
				SSL_get_verify_result(conn->ssl) == X509_V_OK;
	}

	return conn;
}

/* Records */

static bool isFatal(int sslErr)
{
	return sslErr == SSL_ERROR_SSL || sslErr == SSL_ERROR_SYSCALL;
}

static bool writeAll(struct Tcpclv4TlsConn *conn, const unsigned char *from,
		size_t len)
{
	size_t sent = 0;

	while (sent < len)
	{
		size_t n = 0;
		int    sslErr = SSL_ERROR_NONE;

		tcpclv4TlsLockTake(&conn->lock);
		ERR_clear_error();
		if (SSL_write_ex(conn->ssl, from + sent, len - sent, &n) != 1)
		{
			sslErr = SSL_get_error(conn->ssl, 0);
			if (isFatal(sslErr))
			{
				conn->failed = true;
			}
		}

		tcpclv4TlsLockGive(&conn->lock);
		switch (sslErr)
		{
		case SSL_ERROR_NONE:
			sent += n;
			continue;

		case SSL_ERROR_WANT_WRITE:
			if (waitFor(conn->sock, POLLOUT, -1) < 0)
			{
				return false;
			}

			continue;

		case SSL_ERROR_WANT_READ:
			/*
			 * Not something a TLS 1.3 write after the handshake
			 * asks for.  Whatever arrives is the receiver's to
			 * read, so this only gives it the chance to.
			 */
			(void) waitFor(conn->sock, POLLIN, 50);
			continue;

		default:
			ERR_clear_error();
			return false;
		}
	}

	return true;
}

static bool flushCork(struct Tcpclv4TlsConn *conn)
{
	size_t len = conn->corkLen;

	conn->corkLen = 0;
	if (len == 0)
	{
		return true;
	}

	return writeAll(conn, conn->corkBuf, len);
}

/*
 * The cork state needs no lock of its own: every sender holds the session's
 * sendMutex.
 */
bool tcpclv4TlsSend(struct Tcpclv4TlsConn *conn, const void *data, size_t len)
{
	const unsigned char *from = (const unsigned char *) data;
	size_t		     sent = 0;

	if (conn == NULL)
	{
		return false;
	}

	if (!conn->corked)
	{
		return writeAll(conn, from, len);
	}

	while (sent < len)
	{
		size_t room = TCPCLV4_TLS_CORK_BUFSZ - conn->corkLen;
		size_t take;

		if (room == 0)
		{
			if (!flushCork(conn))
			{
				return false;
			}

			room = TCPCLV4_TLS_CORK_BUFSZ;
		}

		take = (len - sent < room) ? len - sent : room;
		memcpy(conn->corkBuf + conn->corkLen, from + sent, take);
		conn->corkLen += take;
		sent += take;
	}

	return true;
}

/*
 * OpenSSL has no record corking of its own, so the pieces are gathered here
 * and written as one.
 */
void tcpclv4TlsCork(struct Tcpclv4TlsConn *conn)
{
	if (conn != NULL)
	{
		conn->corked = true;
	}
}

bool tcpclv4TlsUncork(struct Tcpclv4TlsConn *conn)
{
	if (conn == NULL)
	{
		return false;
	}

	conn->corked = false;
	return flushCork(conn);
}

int tcpclv4TlsRecv(struct Tcpclv4TlsConn *conn, void *into, size_t len)
{
	if (conn == NULL || len == 0)
	{
		return -1;
	}

	for (;;)
	{
		size_t got = 0;
		int    sslErr = SSL_ERROR_NONE;
		bool   eof;

		tcpclv4TlsLockTake(&conn->lock);
		ERR_clear_error();
		if (SSL_read_ex(conn->ssl, into, len, &got) != 1)
		{
			sslErr = SSL_get_error(conn->ssl, 0);
			if (isFatal(sslErr))
			{
				conn->failed = true;
			}
		}

		eof = conn->eof;
		tcpclv4TlsLockGive(&conn->lock);
		switch (sslErr)
		{
		case SSL_ERROR_NONE:
			return (int) got;

		case SSL_ERROR_ZERO_RETURN:
			return 0; /* Orderly shutdown. */

		case SSL_ERROR_WANT_READ:
			if (waitFor(conn->sock, POLLIN, -1) < 0)
			{
				return -1;
			}

			continue;

		case SSL_ERROR_WANT_WRITE:
			if (waitFor(conn->sock, POLLOUT, -1) < 0)
			{
				return -1;
			}

			continue;

		default:
			ERR_clear_error();

			/*
			 * The stream ended without a close_notify: the peer
			 * vanished, or the session engine shut the socket
			 * down.  Treat as EOF.
			 */

			return eof ? 0 : -1;
		}
	}
}

bool tcpclv4TlsPeerAuthenticated(struct Tcpclv4TlsConn *conn)
{
	return conn == NULL ? false : conn->peerAuthenticated;
}

/* Certificate profile */

/*
 * id-kp-bundleSecurity, the PKIX Extended Key Purpose RFC 9174 8.11 registers
 * for a certificate usable with TCPCL security, and which 4.4.5 recommends
 * requiring of one that carries an EKU at all: the content octets of
 * 1.3.6.1.5.5.7.3.35.
 */
static const unsigned char bundleSecurityOid[] = { 0x2b, 0x06, 0x01, 0x05, 0x05,
	0x07, 0x03, 0x23 };

/*
 * id-on-bundleEID, the PKIX Other Name Form RFC 9174 8.10 registers for a
 * bundle endpoint ID: the content octets of 1.3.6.1.5.5.7.8.11.  OpenSSL knows
 * neither OID by name.
 */
static const unsigned char bundleEidOid[] = { 0x2b, 0x06, 0x01, 0x05, 0x05,
	0x07, 0x08, 0x0b };

static bool oidIs(const ASN1_OBJECT *oid, const unsigned char *content, size_t len)
{
	return oid != NULL && OBJ_length(oid) == len &&
			memcmp(OBJ_get0_data(oid), content, len) == 0;
}

/*
 * The peer's end-entity certificate, which is the one whose extensions govern
 * this handshake, or NULL when there is none.  The caller frees it.  A
 * reference of its own, taken under the lock, because a TLS 1.3 server may
 * send a session ticket at any time, and reading one replaces the session
 * object that holds the certificate.
 */
static X509 *peerCert(struct Tcpclv4TlsConn *conn)
{
	X509 *crt;

	if (conn == NULL)
	{
		return NULL;
	}

	tcpclv4TlsLockTake(&conn->lock);
	crt = SSL_get1_peer_certificate(conn->ssl);
	tcpclv4TlsLockGive(&conn->lock);
	return crt;
}

/* What the extended key usage of crt allows of a peer in the role opposite. */
static enum Tcpclv4EkuResult keyPurposeOf(X509 *crt, bool isServer)
{
	EXTENDED_KEY_USAGE *eku;
	int		    tlsPurpose;
	int		    critical = -1;
	bool		    usable = false;
	bool		    forBundles = false;
	int		    i;

	eku = X509_get_ext_d2i(crt, NID_ext_key_usage, &critical, NULL);
	if (eku == NULL)
	{
		/*
		 * -1: no extension, so no restriction (RFC 5280 4.2.1.12).
		 * Otherwise it is there twice, or does not decode.
		 */
		return critical == -1 ? TCPCLV4_EKU_ABSENT : TCPCLV4_EKU_ERROR;
	}

	/*
	 * RFC 9174 4.4.3 makes the active entity the TLS client and the
	 * passive entity the TLS server, so the purpose wanted of the peer is
	 * the one for the role opposite ours.
	 */
	tlsPurpose = isServer ? NID_client_auth : NID_server_auth;
	for (i = 0; i < sk_ASN1_OBJECT_num(eku); i++)
	{
		const ASN1_OBJECT *oid = sk_ASN1_OBJECT_value(eku, i);
		int		   nid = OBJ_obj2nid(oid);

		/*
		 * anyExtendedKeyUsage leaves the certificate usable for every
		 * purpose (RFC 5280 4.2.1.12), this one included.
		 */
		if (nid == NID_anyExtendedKeyUsage ||
				oidIs(oid, bundleSecurityOid,
						sizeof(bundleSecurityOid)))
		{
			usable = true;
			forBundles = true;
			continue;
		}

		if (nid == tlsPurpose)
		{
			usable = true;
		}
	}

	EXTENDED_KEY_USAGE_free(eku);
	if (!usable)
	{
		return TCPCLV4_EKU_WRONG;
	}

	return forBundles ? TCPCLV4_EKU_PRESENT : TCPCLV4_EKU_NO_BUNDLE;
}

enum Tcpclv4EkuResult tcpclv4TlsCheckKeyPurpose(struct Tcpclv4TlsConn *conn)
{
	X509		     *crt = peerCert(conn);
	enum Tcpclv4EkuResult result;

	if (crt == NULL)
	{
		return TCPCLV4_EKU_ERROR;
	}

	result = keyPurposeOf(crt, conn->isServer);
	X509_free(crt);
	return result;
}

/* Whether the key usage of crt allows the signature a handshake needs. */
static enum Tcpclv4KuResult keyUsageOf(X509 *crt)
{
	enum Tcpclv4KuResult result;

	/*
	 * X509_get_key_usage answers "which uses are permitted", and an absent
	 * extension permits everything (RFC 5280 4.2.1.3), so the two are told
	 * apart by asking whether the certificate carries the extension at
	 * all.
	 */
	if (X509_get_ext_by_NID(crt, NID_key_usage, -1) < 0)
	{
		result = TCPCLV4_KU_ABSENT;
	}
	else
	{
		/*
		 * RFC 9174 4.4.2 asks for digitalSignature, which is the bit a
		 * TLS 1.3 handshake uses: every cipher suite it offers
		 * authenticates the peer by a signature.
		 */
		result = (X509_get_key_usage(crt) & KU_DIGITAL_SIGNATURE) ?
				TCPCLV4_KU_OK :
				TCPCLV4_KU_WRONG;
	}

	return result;
}

enum Tcpclv4KuResult tcpclv4TlsCheckKeyUsage(struct Tcpclv4TlsConn *conn)
{
	X509		    *crt = peerCert(conn);
	enum Tcpclv4KuResult result;

	if (crt == NULL)
	{
		return TCPCLV4_KU_ERROR;
	}

	result = keyUsageOf(crt);
	X509_free(crt);
	return result;
}

/*
 * Apply the certificate profile of RFC 9174 4.4.2 to the peer's end-entity
 * certificate.  Returns NULL when the certificate may be used for this
 * session, or else what to tell the operator is wrong with it.
 */
static const char *certProfileFault(const struct Tcpclv4TlsConn *conn, X509 *crt)
{
	/*
	 * RFC 5280 4.2.1.3: a key usage extension that withholds
	 * digitalSignature says the key is not for signing, and a TLS 1.3
	 * handshake authenticates the peer by a signature.
	 */
	if (keyUsageOf(crt) == TCPCLV4_KU_WRONG)
	{
		return "[?] tcpclv4: peer's certificate key usage does not"
		       " allow the signature that authenticated it (RFC 9174"
		       " 4.4.4.1);";
	}

	switch (keyPurposeOf(crt, conn->isServer))
	{
	case TCPCLV4_EKU_WRONG:
		return "[?] tcpclv4: peer's certificate is not valid for this"
		       " role (RFC 9174 4.4.2);";

	case TCPCLV4_EKU_NO_BUNDLE:
		if (conn->ekuPolicy == TCPCLV4_EKUPOL_REQUIRE)
		{
			return "[?] tcpclv4: peer's certificate carries no"
			       " id-kp-bundleSecurity and policy requires one;";
		}

		break;

	default:
		break;
	}

	return NULL;
}

/* NODE-ID authentication */

enum Tcpclv4NodeIdResult tcpclv4TlsMatchNodeId(struct Tcpclv4TlsConn *conn,
		const char					     *nodeId)
{
	X509	      *crt;
	GENERAL_NAMES *names;
	bool	       found = false;
	bool	       matched = false;
	int	       i;

	if (conn == NULL || nodeId == NULL || *nodeId == '\0')
	{
		return TCPCLV4_NODEID_ERROR;
	}

	/*
	 * Only the end-entity certificate identifies the entity
	 * (RFC 9174 4.4.4.3).
	 */
	crt = peerCert(conn);
	if (crt == NULL)
	{
		return TCPCLV4_NODEID_ERROR;
	}

	names = X509_get_ext_d2i(crt, NID_subject_alt_name, NULL, NULL);
	X509_free(crt);
	for (i = 0; !matched && i < sk_GENERAL_NAME_num(names); i++)
	{
		const GENERAL_NAME *name = sk_GENERAL_NAME_value(names, i);
		unsigned char	    der[512];
		unsigned char	   *cursor = der;
		char		    uri[TCPCLV4_MAX_NODEID_LEN];
		int		    len;

		if (name->type != GEN_OTHERNAME ||
				!oidIs(name->d.otherName->type_id, bundleEidOid,
						sizeof(bundleEidOid)))
		{
			continue;
		}

		/*
		 * OpenSSL keeps the value of an otherName it does not know as
		 * the content of its [0] EXPLICIT wrapper; its DER is what
		 * tcpclv4X509BundleEid reads.
		 */

		len = i2d_ASN1_TYPE(name->d.otherName->value, NULL);
		if (len <= 0 || (size_t) len > sizeof(der))
		{
			continue; /* Too large to be a node ID. */
		}

		len = i2d_ASN1_TYPE(name->d.otherName->value, &cursor);
		if (len <= 0 ||
				!tcpclv4X509BundleEid(der, (size_t) len, uri,
						sizeof(uri)))
		{
			continue; /* Malformed; not a NODE-ID we can use. */
		}

		if (!tcpclv4X509IsNodeId(uri))
		{
			continue;
		}

		found = true;
		if (strcmp(uri, nodeId) == 0)
		{
			matched = true;
		}
	}

	GENERAL_NAMES_free(names);
	if (matched)
	{
		return TCPCLV4_NODEID_SUCCESS;
	}

	return found ? TCPCLV4_NODEID_FAILURE : TCPCLV4_NODEID_ABSENT;
}

/*
 * The session's threads have been joined by the time it is closed, so the lock
 * is not taken here.
 */
void tcpclv4TlsClose(struct Tcpclv4TlsConn *conn, bool graceful)
{
	if (conn == NULL)
	{
		return;
	}

	/*
	 * OpenSSL is not to be asked for a close_notify after a fatal error on
	 * the connection.
	 */
	if (graceful && !conn->failed)
	{
		time_t deadline = monotonicSec() + TCPCLV4_TLS_CLOSE_SEC;

		for (;;)
		{
			int    rc;
			time_t left;

			ERR_clear_error();
			rc = SSL_shutdown(conn->ssl);
			if (rc >= 0)
			{
				/* Sent; the peer's is not awaited. */
				break;
			}

			left = deadline - monotonicSec();
			if (SSL_get_error(conn->ssl, rc) != SSL_ERROR_WANT_WRITE ||
					left <= 0 ||
					waitFor(conn->sock, POLLOUT,
							(int) left * 1000) < 0)
			{
				break;
			}
		}

		ERR_clear_error();
	}

	connFree(conn);
}
