// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4cfg.c: configuration parsing for the TCPCLv4 convergence
 * layer adapter.
 *
 * The duct name ION hands the adapter and the optional
 * command-line arguments that carry the TLS credentials
 * and the local policies.  Both the daemon and the
 * session engine parse duct names, so this lives in its
 * own translation unit rather than in tcpclv4.h.
 */

// clang-format off
#include "platform.h" /* First: its feature-test macros. */
// clang-format on

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tcpclv4.h"

/*
 * Parse a duct name of the form "host[:port]" into components, where host
 * is a DNS name, an IPv4 address, or a bracketed IPv6 address ("[::1]").
 * The brackets are stripped, so host is what getaddrinfo() wants.
 * Returns 0 on success, -1 on error.  Leaves *port at the caller's
 * default when no ":port" is present.
 */
int parseTcpclv4DuctName(const char *ductName, char *host, int *port)
{
	const char *hostStart;
	const char *colon;
	int	    hostLen;

	if (ductName == NULL || host == NULL || port == NULL)
	{
		return -1;
	}

	if (*ductName == '[') /* Bracketed IPv6 literal. */
	{
		hostStart = ductName + 1;
		colon = strchr(hostStart, ']');
		if (colon == NULL)
		{
			return -1;
		}

		hostLen = colon - hostStart;
		colon = (colon[1] == ':' ? colon + 1 : NULL);
	}
	else
	{
		hostStart = ductName;

		/*
		 * An unbracketed name has at most one colon; more
		 * than one means a bare IPv6 literal, which has no
		 * port at all.
		 */

		colon = strchr(hostStart, ':');
		if (colon != NULL && strchr(colon + 1, ':') != NULL)
		{
			colon = NULL;
		}

		hostLen = (colon == NULL ? (int) strlen(hostStart) :
					   (int) (colon - hostStart));
	}

	if (hostLen <= 0 || hostLen >= TCPCLV4_MAX_HOST_LEN)
	{
		return -1;
	}

	memcpy(host, hostStart, hostLen);
	host[hostLen] = '\0';

	if (colon != NULL &&
			(sscanf(colon + 1, "%d", port) != 1 || *port <= 0 ||
					*port > 65535))
	{
		return -1;
	}

	return 0;
}

/*
 * Parse a transmission window argument, "count[:bytes]": how many transfers,
 * and how many octets of them, may await acknowledgment on one session at
 * once.  Either bound may be 0, which leaves that dimension unbounded and
 * the other one to bound the window on its own; both at once would let a
 * session pin unbounded outbound ZCO space, so it is refused.  Omitting
 * ":bytes" leaves the octet bound at its default.  Returns 0, or -1.
 */
static int parseTxWindow(const char *arg, Tcpclv4Config *cfg)
{
	char	 *end;
	long long count;
	long long bytes = cfg->txWindowBytes;

	errno = 0;
	count = strtoll(arg, &end, 10);
	if (errno != 0 || end == arg || count < 0 || count > TCPCLV4_MAX_TX_WINDOW)
	{
		return -1;
	}

	if (*end == ':')
	{
		arg = end + 1;
		errno = 0;
		bytes = strtoll(arg, &end, 10);
		if (errno != 0 || end == arg || bytes < 0)
		{
			return -1;
		}
	}

	if (*end != '\0' || (count == 0 && bytes == 0))
	{
		return -1;
	}

	cfg->txWindow = (int) count;
	cfg->txWindowBytes = (vast) bytes;
	return 0;
}

/*
 * Parse a Transfer MRU argument, "mru[:window]": what this node will accept
 * of one transfer, 0 meaning no limit, and how many octets of it are held in
 * memory at once.  The window is bounded below so that a transfer always
 * makes progress, and above by nothing, since a window larger than a bundle
 * simply holds it whole.  Omitting ":window" leaves the window at its
 * default.  strtoull would take a sign and wrap "-1" to its largest value,
 * so the MRU has to start with a digit.  Returns 0, or -1.
 */
static int parseTransferMru(const char *arg, Tcpclv4Config *cfg)
{
	char		  *end;
	unsigned long long mru;
	long long	   window = cfg->acqWindow;

	if (*arg < '0' || *arg > '9')
	{
		return -1;
	}

	errno = 0;
	mru = strtoull(arg, &end, 10);
	if (errno != 0)
	{
		return -1;
	}

	if (*end == ':')
	{
		arg = end + 1;
		errno = 0;
		window = strtoll(arg, &end, 10);
		if (errno != 0 || end == arg || window < TCPCLV4_MIN_ACQ_WINDOW ||
				window > INT_MAX)
		{
			return -1;
		}
	}

	if (*end != '\0')
	{
		return -1;
	}

	cfg->transferMru = (mru == 0 ? TCPCLV4_UNLIMITED_TRANSFER_MRU :
				       (uvast) mru);
	cfg->acqWindow = (int) window;
	return 0;
}

/*
 * Take the congestion control name of -G.  Whether this system has
 * that algorithm, and lets this user select it, is the kernel's to say
 * and is found out at start-up; here it only has to be a name: letters,
 * digits, '_' and '-', short enough for the kernel's buffer.  Returns
 * 0, or -1.
 */
static int parseCongestion(const char *arg, char *name)
{
	size_t len = strlen(arg);
	size_t i;

	if (len == 0 || len >= TCPCLV4_CC_NAME_LEN)
	{
		return -1;
	}

	for (i = 0; i < len; i++)
	{
		if (!isalnum((unsigned char) arg[i]) && arg[i] != '_' &&
				arg[i] != '-')
		{
			return -1;
		}
	}

	memcpy(name, arg, len + 1);
	return 0;
}

/*
 * Parse optional command-line arguments.
 *
 *   -c <certfile>  end-entity certificate (PEM)  [required unless -T none]
 *   -k <keyfile>   private key (PEM)             [required unless -T none]
 *   -C <cafile>    CA trust anchors (PEM)
 *   -R <crlfile>   certificate revocation lists (PEM)
 *   -n             do not verify the peer certificate
 *   -T <policy>    TLS policy: require (default), prefer, none
 *   -E <policy>    NODE-ID authentication: require (default), prefer, none
 *   -B <policy>    id-kp-bundleSecurity: require, prefer (default), none
 *   -K <seconds>   Keepalive Interval to propose (default 30, 0 disables)
 *   -t <seconds>   idle session termination timeout (default 0 = never)
 *   -S <bytes>     advertised Segment MRU (default 65536)
 *   -M <bytes>[:<window>]  advertised Transfer MRU (default: this
 *                  node's ZCO reception budget; 0 = no limit), and the
 *                  octets of a transfer held in memory at once
 *                  (default 262144)
 *   -r <bytes>     socket receive buffer (SO_RCVBUF; 0 = OS default)
 *   -w <bytes>     socket send buffer (SO_SNDBUF; 0 = OS default)
 *   -G <name>      TCP congestion control (TCP_CONGESTION), such as
 *                  bbr (default: the OS's)
 *   -L <count>     concurrently open sessions (default 64)
 *   -W <count>[:<bytes>]  transfers, and octets of them, that may await
 *                  acknowledgment on one session at once (default
 *                  100:4194304); either bound may be 0 for "unbounded"
 *   -X <bytes>     transmit buffer: octets of a bundle read at a time,
 *                  and the largest segment sent (default 262144)
 *   -P <string>    cipher policy, in the TLS backend's own syntax
 *
 * Scans the options in argv[1..argc-2]; ION appends the duct name as
 * the final argument (the host), which the caller consumes.
 * Returns 0 on success, -1 on error.
 */
int parseTcpclv4Args(int argc, char *argv[], Tcpclv4Config *cfg)
{
	int i;
	int eidGiven = 0;

	memset(cfg, 0, sizeof(Tcpclv4Config));
	cfg->port = TCPCLV4_DEFAULT_PORT;
	cfg->tlsPolicy = TCPCLV4_TLS_REQUIRE;
	cfg->eidPolicy = TCPCLV4_EIDPOL_REQUIRE;
	cfg->ekuPolicy = TCPCLV4_EKUPOL_PREFER;
	cfg->keepalive = TCPCLV4_DEFAULT_KEEPALIVE;
	cfg->segmentMru = TCPCLV4_DEFAULT_SEGMENT_MRU;
	cfg->transferMru = 0; /* Derived at start-up; see tcpclv4.c. */
	cfg->acqWindow = TCPCLV4_DEFAULT_ACQ_WINDOW;
	cfg->txBufSize = TCPCLV4_DEFAULT_TXBUF_SIZE;
	cfg->maxSessions = TCPCLV4_DEFAULT_MAX_SESSIONS;
	cfg->txWindow = TCPCLV4_DEFAULT_TX_WINDOW;
	cfg->txWindowBytes = TCPCLV4_DEFAULT_TX_WINDOW_BYTES;

	for (i = 1; i < argc - 1; i++)
	{
		if (strcmp(argv[i], "-c") == 0 && i + 1 < argc)
		{
			istrcpy(cfg->certFile, argv[++i], TCPCLV4_MAX_PATH_LEN);
		}
		else if (strcmp(argv[i], "-k") == 0 && i + 1 < argc)
		{
			istrcpy(cfg->keyFile, argv[++i], TCPCLV4_MAX_PATH_LEN);
		}
		else if (strcmp(argv[i], "-C") == 0 && i + 1 < argc)
		{
			istrcpy(cfg->caFile, argv[++i], TCPCLV4_MAX_PATH_LEN);
		}
		else if (strcmp(argv[i], "-R") == 0 && i + 1 < argc)
		{
			istrcpy(cfg->crlFile, argv[++i], TCPCLV4_MAX_PATH_LEN);
		}
		else if (strcmp(argv[i], "-n") == 0)
		{
			cfg->noVerify = 1;
		}
		else if (strcmp(argv[i], "-T") == 0 && i + 1 < argc)
		{
			i++;
			if (strcmp(argv[i], "require") == 0)
			{
				cfg->tlsPolicy = TCPCLV4_TLS_REQUIRE;
			}
			else if (strcmp(argv[i], "prefer") == 0)
			{
				cfg->tlsPolicy = TCPCLV4_TLS_PREFER;
			}
			else if (strcmp(argv[i], "none") == 0)
			{
				cfg->tlsPolicy = TCPCLV4_TLS_DISABLE;
			}
			else
			{
				putErrmsg("tcpclv4: bad -T policy.", argv[i]);
				return -1;
			}
		}
		else if (strcmp(argv[i], "-E") == 0 && i + 1 < argc)
		{
			i++;
			if (strcmp(argv[i], "require") == 0)
			{
				cfg->eidPolicy = TCPCLV4_EIDPOL_REQUIRE;
			}
			else if (strcmp(argv[i], "prefer") == 0)
			{
				cfg->eidPolicy = TCPCLV4_EIDPOL_PREFER;
			}
			else if (strcmp(argv[i], "none") == 0)
			{
				cfg->eidPolicy = TCPCLV4_EIDPOL_NONE;
			}
			else
			{
				putErrmsg("tcpclv4: bad -E policy.", argv[i]);
				return -1;
			}

			eidGiven = 1;
		}
		else if (strcmp(argv[i], "-B") == 0 && i + 1 < argc)
		{
			i++;
			if (strcmp(argv[i], "require") == 0)
			{
				cfg->ekuPolicy = TCPCLV4_EKUPOL_REQUIRE;
			}
			else if (strcmp(argv[i], "prefer") == 0)
			{
				cfg->ekuPolicy = TCPCLV4_EKUPOL_PREFER;
			}
			else if (strcmp(argv[i], "none") == 0)
			{
				cfg->ekuPolicy = TCPCLV4_EKUPOL_NONE;
			}
			else
			{
				putErrmsg("tcpclv4: bad -B policy.", argv[i]);
				return -1;
			}
		}
		else if (strcmp(argv[i], "-K") == 0 && i + 1 < argc)
		{
			cfg->keepalive = atoi(argv[++i]);
			if (cfg->keepalive < 0 ||
					cfg->keepalive > TCPCLV4_MAX_KEEPALIVE)
			{
				putErrmsg("tcpclv4: bad -K interval.", argv[i]);
				return -1;
			}
		}
		else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc)
		{
			cfg->idleSec = atoi(argv[++i]);
			if (cfg->idleSec < 0)
			{
				cfg->idleSec = 0;
			}
		}
		else if (strcmp(argv[i], "-S") == 0 && i + 1 < argc)
		{
			cfg->segmentMru = atoi(argv[++i]);
			if (cfg->segmentMru < 1)
			{
				putErrmsg("tcpclv4: bad -S segment MRU.",
						argv[i]);
				return -1;
			}
		}
		else if (strcmp(argv[i], "-M") == 0 && i + 1 < argc)
		{
			if (parseTransferMru(argv[++i], cfg) < 0)
			{
				putErrmsg("tcpclv4: bad -M transfer MRU.",
						argv[i]);
				return -1;
			}
		}
		else if (strcmp(argv[i], "-r") == 0 && i + 1 < argc)
		{
			cfg->rcvBufSize = atoi(argv[++i]);
		}
		else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc)
		{
			cfg->sndBufSize = atoi(argv[++i]);
		}
		else if (strcmp(argv[i], "-G") == 0 && i + 1 < argc)
		{
			if (parseCongestion(argv[++i], cfg->congestion) < 0)
			{
				putErrmsg("tcpclv4: bad -G congestion control.",
						argv[i]);
				return -1;
			}
		}
		else if (strcmp(argv[i], "-L") == 0 && i + 1 < argc)
		{
			cfg->maxSessions = atoi(argv[++i]);
			if (cfg->maxSessions < 1 ||
					cfg->maxSessions > TCPCLV4_MAX_SESSIONS_LIMIT)
			{
				putErrmsg("tcpclv4: bad -L session limit.",
						argv[i]);
				return -1;
			}
		}
		else if (strcmp(argv[i], "-W") == 0 && i + 1 < argc)
		{
			if (parseTxWindow(argv[++i], cfg) < 0)
			{
				putErrmsg("tcpclv4: bad -W window.", argv[i]);
				return -1;
			}
		}
		else if (strcmp(argv[i], "-X") == 0 && i + 1 < argc)
		{
			cfg->txBufSize = atoi(argv[++i]);
			if (cfg->txBufSize < TCPCLV4_MIN_TXBUF_SIZE)
			{
				putErrmsg("tcpclv4: bad -X transmit buffer.",
						argv[i]);
				return -1;
			}
		}
		else if (strcmp(argv[i], "-P") == 0 && i + 1 < argc)
		{
			istrcpy(cfg->tlsPriority, argv[++i],
					TCPCLV4_MAX_PRIORITY_LEN);
		}
		else
		{
			putErrmsg("tcpclv4: unknown argument.", argv[i]);
			return -1;
		}
	}

	if (cfg->tlsPolicy != TCPCLV4_TLS_DISABLE &&
			(cfg->certFile[0] == '\0' || cfg->keyFile[0] == '\0'))
	{
		putErrmsg("tcpclv4: -c and -k are required unless -T none.",
				NULL);
		return -1;
	}

	/*
	 * Revocation lists say which certificates a CA has withdrawn,
	 * which is only a question one can ask of a certificate one
	 * is checking at all.
	 */

	if (cfg->crlFile[0] != '\0' && cfg->noVerify)
	{
		putErrmsg("tcpclv4: -R is meaningless with -n.", NULL);
		return -1;
	}

	/*
	 * A NODE-ID is only as good as the certificate that carries
	 * it, so -n - which is a decision not to authenticate the peer
	 * at all - also gives up on authenticating its node ID, unless
	 * the operator asked for a policy explicitly.
	 */

	if (cfg->noVerify && !eidGiven)
	{
		cfg->eidPolicy = TCPCLV4_EIDPOL_NONE;
	}

	return 0;
}
