// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen
// SPDX-FileCopyrightText: 2026, California Institute of Technology. ALL RIGHTS RESERVED. U.S. Government sponsorship acknowledged.

/*
 * tcpclv4cfg.c: configuration parsing for the TCPCLv4 convergence layer
 * adapter.
 *
 * The duct name ION hands the adapter and the optional command-line arguments
 * that carry the TLS credentials and the local policies.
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

/* An options file line: the longest path, its option and some slack. */
#define TCPCLV4_OPTFILE_LINE_LEN    (TCPCLV4_MAX_PATH_LEN + 64)
#define TCPCLV4_OPTFILE_LINE_TOKENS 16

/*
 * Parse a duct name of the form "host[:port]" into components, where host is a
 * DNS name, an IPv4 address, or a bracketed IPv6 address ("[::1]"). The
 * brackets are stripped, so host is what getaddrinfo() wants. Returns true on
 * success, false on error.  Leaves *port at the caller's default when no
 * ":port" is present.
 */
bool parseTcpclv4DuctName(const char *ductName, char *host, uint16_t *port)
{
	const char *hostStart;
	const char *colon;
	size_t	    hostLen;

	if (ductName == NULL || host == NULL || port == NULL)
	{
		return false;
	}

	if (*ductName == '[') /* Bracketed IPv6 literal. */
	{
		hostStart = ductName + 1;
		colon = strchr(hostStart, ']');
		if (colon == NULL)
		{
			return false;
		}

		hostLen = (size_t) (colon - hostStart);
		colon = (colon[1] == ':' ? colon + 1 : NULL);
	}
	else
	{
		hostStart = ductName;

		/*
		 * An unbracketed name has at most one colon; more than one
		 * means a bare IPv6 literal, which has no port at all.
		 */

		colon = strchr(hostStart, ':');
		if (colon != NULL && strchr(colon + 1, ':') != NULL)
		{
			colon = NULL;
		}

		hostLen = (colon == NULL ? strlen(hostStart) :
					   (size_t) (colon - hostStart));
	}

	if (hostLen == 0 || hostLen >= TCPCLV4_MAX_HOST_LEN)
	{
		return false;
	}

	memcpy(host, hostStart, hostLen);
	host[hostLen] = '\0';

	if (colon != NULL)
	{
		int parsed;

		if (sscanf(colon + 1, "%d", &parsed) != 1 || parsed <= 0 ||
				parsed > 65535)
		{
			return false;
		}

		*port = (uint16_t) parsed;
	}

	return true;
}

/*
 * Parse a transmission window argument, "count[:bytes]": how many transfers,
 * and how many octets of them, may await acknowledgment on one session at
 * once.  Either bound may be 0, which leaves that dimension unbounded and the
 * other one to bound the window on its own; both at once would let a session
 * pin unbounded outbound ZCO space, so it is refused.  Omitting ":bytes"
 * leaves the octet bound at its default.  A leading '-' would wrap through the
 * unsigned parse, so it is refused.  Returns true, or false.
 */
static bool parseTxWindow(const char *arg, struct Tcpclv4Config *cfg)
{
	char		  *end;
	unsigned long long count;
	unsigned long long bytes = cfg->txWindowBytes;

	if (*arg == '-')
	{
		return false;
	}

	errno = 0;
	count = strtoull(arg, &end, 10);
	if (errno != 0 || end == arg || count > TCPCLV4_MAX_TX_WINDOW)
	{
		return false;
	}

	if (*end == ':')
	{
		arg = end + 1;
		if (*arg == '-')
		{
			return false;
		}

		errno = 0;
		bytes = strtoull(arg, &end, 10);
		if (errno != 0 || end == arg)
		{
			return false;
		}
	}

	if (*end != '\0' || (count == 0 && bytes == 0))
	{
		return false;
	}

	cfg->txWindow = (unsigned) count;
	cfg->txWindowBytes = (uvast) bytes;
	return true;
}

/*
 * Parse a Transfer MRU argument, "mru[:window]": what this node will accept of
 * one transfer, 0 meaning no limit, and how many octets of it are held in
 * memory at once.  The window is bounded below so that a transfer always makes
 * progress, and above by nothing, since a window larger than a bundle simply
 * holds it whole.  Omitting ":window" leaves the window at its default.
 * strtoull would take a sign and wrap "-1" to its largest value, so each field
 * has to start with a digit.  The window is held at or below INT_MAX so it
 * stays representable as the unsigned int heapmax that checkAcqHeapMax
 * measures it against.  Returns true, or false.
 */
static bool parseTransferMru(const char *arg, struct Tcpclv4Config *cfg)
{
	char		  *end;
	unsigned long long mru;
	unsigned long long window = cfg->acqWindow;

	if (*arg < '0' || *arg > '9')
	{
		return false;
	}

	errno = 0;
	mru = strtoull(arg, &end, 10);
	if (errno != 0)
	{
		return false;
	}

	if (*end == ':')
	{
		arg = end + 1;
		if (*arg < '0' || *arg > '9')
		{
			return false;
		}

		errno = 0;
		window = strtoull(arg, &end, 10);
		if (errno != 0 || end == arg || window < TCPCLV4_MIN_ACQ_WINDOW ||
				window > INT_MAX)
		{
			return false;
		}
	}

	if (*end != '\0')
	{
		return false;
	}

	cfg->transferMru = (mru == 0 ? TCPCLV4_UNLIMITED_TRANSFER_MRU :
				       (uvast) mru);
	cfg->acqWindow = (size_t) window;
	return true;
}

/*
 * Take the congestion control name of -G.  Whether this system has that
 * algorithm, and lets this user select it, is the kernel's to say and is found
 * out at start-up; here it only has to be a name: letters, digits, '_' and
 * '-', short enough for the kernel's buffer.  Returns true, or false.
 */
static bool parseCongestion(const char *arg, char *name)
{
	size_t len = strlen(arg);
	size_t i;

	if (len == 0 || len >= TCPCLV4_CC_NAME_LEN)
	{
		return false;
	}

	for (i = 0; i < len; i++)
	{
		if (!isalnum((unsigned char) arg[i]) && arg[i] != '_' &&
				arg[i] != '-')
		{
			return false;
		}
	}

	memcpy(name, arg, len + 1);
	return true;
}

static bool parseOptionsFile(const char *path, struct Tcpclv4Config *cfg,
		bool *eidGiven);

/*
 * Parse optional command-line arguments.
 *
 *   -c <cert>      end-entity certificate (PEM)  [required unless -T none]
 *   -k <key>       private key (PEM)             [required unless -T none]
 *   -B <policy>    id-kp-bundleSecurity: require, prefer (default), none
 *   -C <cafile>    CA trust anchors (PEM)
 *   -E <policy>    NODE-ID authentication: require (default), prefer, none
 *   -f <file>      read further options from this file
 *   -G <name>      TCP congestion control (TCP_CONGESTION), such as
 *                  bbr (default: the OS's)
 *   -K <keepalive> Keepalive Interval to propose (default 30, 0 disables)
 *   -L <sessions>  concurrently open sessions (default 64)
 *   -M <transfermru>[:<window>]  advertised Transfer MRU (default: this node's
 *                  ZCO reception budget; 0 = no limit), and the octets of a
 *                  transfer held in memory at once (default 262144)
 *   -n             do not verify the peer certificate
 *   -P <priority>  cipher policy, in the TLS backend's own syntax
 *   -R <crlfile>   certificate revocation lists (PEM)
 *   -r <bytes>     socket receive buffer (SO_RCVBUF; 0 = OS default)
 *   -S <segmentmru>  advertised Segment MRU (default 65536)
 *   -T <policy>    TLS policy: require (default), prefer, none
 *   -t <idlesec>   idle session termination timeout (default 0 = never)
 *   -W <count>[:<bytes>]  transfers, and octets of them, that may await
 *                  acknowledgment on one session at once (default 100:4194304);
 *                  either bound may be 0 for "unbounded"
 *   -w <bytes>     socket send buffer (SO_SNDBUF; 0 = OS default)
 *   -X <bytes>     transmit buffer: octets of a bundle read at a time,
 *                  and the largest segment sent (default 262144)
 *
 * Applies the argc options in argv to cfg, in order. inFile says they came from
 * an options file, where -f is not allowed. Returns true on success, false on
 * error.
 */
static bool parseOptions(int argc, char *argv[], struct Tcpclv4Config *cfg,
		bool *eidGiven, bool inFile)
{
	int i;

	for (i = 0; i < argc; i++)
	{
		if (strcmp(argv[i], "-B") == 0 && i + 1 < argc)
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
				return false;
			}
		}
		else if (strcmp(argv[i], "-C") == 0 && i + 1 < argc)
		{
			istrcpy(cfg->caFile, argv[++i], TCPCLV4_MAX_PATH_LEN);
		}
		else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc)
		{
			istrcpy(cfg->certFile, argv[++i], TCPCLV4_MAX_PATH_LEN);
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
				return false;
			}

			*eidGiven = true;
		}
		else if (strcmp(argv[i], "-f") == 0 && i + 1 < argc)
		{
			i++;
			if (inFile)
			{
				putErrmsg("tcpclv4: -f is not allowed in an "
					  "options file.",
						argv[i]);
				return false;
			}

			if (!parseOptionsFile(argv[i], cfg, eidGiven))
			{
				return false;
			}
		}
		else if (strcmp(argv[i], "-G") == 0 && i + 1 < argc)
		{
			if (!parseCongestion(argv[++i], cfg->congestion))
			{
				putErrmsg("tcpclv4: bad -G congestion control.",
						argv[i]);
				return false;
			}
		}
		else if (strcmp(argv[i], "-K") == 0 && i + 1 < argc)
		{
			int seconds;

			if (platform_parse_int(argv[++i], &seconds) < 0 ||
					seconds < 0 ||
					seconds > TCPCLV4_MAX_KEEPALIVE)
			{
				putErrmsg("tcpclv4: bad -K interval.", argv[i]);
				return false;
			}

			cfg->keepalive = (uint16_t) seconds;
		}
		else if (strcmp(argv[i], "-k") == 0 && i + 1 < argc)
		{
			istrcpy(cfg->keyFile, argv[++i], TCPCLV4_MAX_PATH_LEN);
		}
		else if (strcmp(argv[i], "-L") == 0 && i + 1 < argc)
		{
			if (platform_parse_int(argv[++i], &cfg->maxSessions) < 0 ||
					cfg->maxSessions < 1 ||
					cfg->maxSessions > TCPCLV4_MAX_SESSIONS_LIMIT)
			{
				putErrmsg("tcpclv4: bad -L session limit.",
						argv[i]);
				return false;
			}
		}
		else if (strcmp(argv[i], "-M") == 0 && i + 1 < argc)
		{
			if (!parseTransferMru(argv[++i], cfg))
			{
				putErrmsg("tcpclv4: bad -M transfer MRU.",
						argv[i]);
				return false;
			}
		}
		else if (strcmp(argv[i], "-n") == 0)
		{
			cfg->noVerify = true;
		}
		else if (strcmp(argv[i], "-P") == 0 && i + 1 < argc)
		{
			istrcpy(cfg->tlsPriority, argv[++i],
					TCPCLV4_MAX_PRIORITY_LEN);
		}
		else if (strcmp(argv[i], "-R") == 0 && i + 1 < argc)
		{
			istrcpy(cfg->crlFile, argv[++i], TCPCLV4_MAX_PATH_LEN);
		}
		else if (strcmp(argv[i], "-r") == 0 && i + 1 < argc)
		{
			if (platform_parse_int(argv[++i], &cfg->rcvBufSize) < 0)
			{
				putErrmsg("tcpclv4: bad -r receive buffer.",
						argv[i]);
				return false;
			}
		}
		else if (strcmp(argv[i], "-S") == 0 && i + 1 < argc)
		{
			uvast mru;

			if (platform_parse_uvast(argv[++i], &mru) < 0 || mru < 1)
			{
				putErrmsg("tcpclv4: bad -S segment MRU.",
						argv[i]);
				return false;
			}

			cfg->segmentMru = mru;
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
				return false;
			}
		}
		else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc)
		{
			if (platform_parse_int(argv[++i], &cfg->idleSec) < 0)
			{
				putErrmsg("tcpclv4: bad -t idle timeout.",
						argv[i]);
				return false;
			}

			if (cfg->idleSec < 0)
			{
				cfg->idleSec = 0;
			}
		}
		else if (strcmp(argv[i], "-W") == 0 && i + 1 < argc)
		{
			if (!parseTxWindow(argv[++i], cfg))
			{
				putErrmsg("tcpclv4: bad -W window.", argv[i]);
				return false;
			}
		}
		else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc)
		{
			if (platform_parse_int(argv[++i], &cfg->sndBufSize) < 0)
			{
				putErrmsg("tcpclv4: bad -w send buffer.",
						argv[i]);
				return false;
			}
		}
		else if (strcmp(argv[i], "-X") == 0 && i + 1 < argc)
		{
			uvast size;

			if (platform_parse_uvast(argv[++i], &size) < 0 ||
					size < TCPCLV4_MIN_TXBUF_SIZE ||
					size > INT_MAX)
			{
				putErrmsg("tcpclv4: bad -X transmit buffer.",
						argv[i]);
				return false;
			}

			cfg->txBufSize = (size_t) size;
		}
		else
		{
			putErrmsg("tcpclv4: unknown argument.", argv[i]);
			return false;
		}
	}

	return true;
}

/*
 * Apply the options in the file at path to cfg. Each line holds whole options,
 * written as on the command line; a line whose first character that is not
 * white space is '#' is a comment. Returns true on success, false on error.
 */
static bool parseOptionsFile(const char *path, struct Tcpclv4Config *cfg,
		bool *eidGiven)
{
	char  line[TCPCLV4_OPTFILE_LINE_LEN];
	char *tokens[TCPCLV4_OPTFILE_LINE_TOKENS];
	char *cursor;
	char *token;
	int   lineLen;
	int   tokenCount;
	int   fd;
	bool  result = true;

	fd = ifopen(path, O_RDONLY, 0);
	if (fd < 0)
	{
		putErrmsg("tcpclv4: can't open options file.", path);
		return false;
	}

	while (result)
	{
		if (igets(fd, line, sizeof(line), &lineLen) == NULL)
		{
			if (lineLen < 0)
			{
				putErrmsg("tcpclv4: can't read options file.",
						path);
				result = false;
			}

			break; /* End of file. */
		}

		/* igets cuts a line that fills the buffer, without saying. */
		if (lineLen >= (int) sizeof(line) - 1)
		{
			putErrmsg("tcpclv4: line too long in options file.",
					path);
			result = false;
			break;
		}

		cursor = line;
		while (isspace((unsigned char) *cursor))
		{
			cursor++;
		}

		if (*cursor == '#')
		{
			continue;
		}

		tokenCount = 0;
		while (1)
		{
			findToken(&cursor, &token);
			if (token == NULL)
			{
				break;
			}

			if (tokenCount == TCPCLV4_OPTFILE_LINE_TOKENS)
			{
				putErrmsg("tcpclv4: too many options on a line "
					  "of options file.",
						path);
				result = false;
				break;
			}

			tokens[tokenCount] = token;
			tokenCount++;
		}

		if (result)
		{
			result = parseOptions(tokenCount, tokens, cfg, eidGiven,
					true);
		}
	}

	close(fd);
	return result;
}

/*
 * Parse the command line: argv[1..argc-2] are the options, and argv[argc-1]
 * is the duct name ION appends (the host), which the caller consumes. Returns
 * true on success, false on error.
 */
bool parseTcpclv4Args(int argc, char *argv[], struct Tcpclv4Config *cfg)
{
	bool eidGiven = false;

	memset(cfg, 0, sizeof(struct Tcpclv4Config));
	cfg->port = TCPCLV4_DEFAULT_PORT;
	cfg->tlsPolicy = TCPCLV4_TLS_REQUIRE;
	cfg->eidPolicy = TCPCLV4_EIDPOL_REQUIRE;
	cfg->ekuPolicy = TCPCLV4_EKUPOL_PREFER;
	cfg->keepalive = TCPCLV4_DEFAULT_KEEPALIVE;
	cfg->segmentMru = TCPCLV4_DEFAULT_SEGMENT_MRU;
	cfg->transferMru = 0; /* Derived at start-up. */
	cfg->acqWindow = TCPCLV4_DEFAULT_ACQ_WINDOW;
	cfg->txBufSize = TCPCLV4_DEFAULT_TXBUF_SIZE;
	cfg->maxSessions = TCPCLV4_DEFAULT_MAX_SESSIONS;
	cfg->txWindow = TCPCLV4_DEFAULT_TX_WINDOW;
	cfg->txWindowBytes = TCPCLV4_DEFAULT_TX_WINDOW_BYTES;

	if (argc > 2 && !parseOptions(argc - 2, argv + 1, cfg, &eidGiven, false))
	{
		return false;
	}

	if (cfg->tlsPolicy != TCPCLV4_TLS_DISABLE &&
			(cfg->certFile[0] == '\0' || cfg->keyFile[0] == '\0'))
	{
		putErrmsg("tcpclv4: -c and -k are required unless -T none.",
				NULL);
		return false;
	}

	/*
	 * Revocation lists say which certificates a CA has withdrawn, which is
	 * only a question one can ask of a certificate one is checking at all.
	 */
	if (cfg->crlFile[0] != '\0' && cfg->noVerify)
	{
		putErrmsg("tcpclv4: -R is meaningless with -n.", NULL);
		return false;
	}

	/*
	 * A NODE-ID is only as good as the certificate that carries it, so -n,
	 * which is a decision not to authenticate the peer at all, also gives
	 * up on authenticating its node ID, unless the operator asked for a
	 * policy explicitly.
	 */
	if (cfg->noVerify && !eidGiven)
	{
		cfg->eidPolicy = TCPCLV4_EIDPOL_NONE;
	}

	return true;
}
