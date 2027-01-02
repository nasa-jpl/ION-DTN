/*
	epp_loopback_provider.c:	Loopback EPP provider library for testing.

	Author: Gregory Miles

	Copyright (c) 2025, California Institute of Technology.
	ALL RIGHTS RESERVED.  U.S. Government Sponsorship
	acknowledged.

	This provider library implements loopback functionality for testing
	the EPP CLA without real SDLP hardware.  A bundle handed to
	encapsulation_request is returned by encapsulation_indication.

	Two transports are provided.  On a multi-process host (Linux) the
	output and input daemons are separate processes, so the loopback goes
	through a named pipe (FIFO).  On RTEMS the daemons are threads in one
	address space and there is no networking stack, so the loopback is an
	in-process ring buffer: one lock and one copy per bundle, with no
	kernel pipe (whose RTEMS buffer is a fixed 512 bytes, forcing a
	round trip per 512 bytes and throttling throughput).

	The provider also offers a bit-bucket (sink) mode, enabled at run time
	with epp_provider_sink_enable.  In sink mode encapsulation_request
	counts the bundle and discards it instead of looping it back, modeling
	a one-way transmit link where the data leaves the node.  This lets a
	throughput test measure ION's egress rate alone, with no local receiver
	competing for the CPU (which otherwise dominates a self-addressed
	loopback on a single core).  The sink is transport-independent: it short-
	circuits before the ring or the FIFO, so it works on any platform.

									*/
/* Enable POSIX.1-2001 for sigaction() */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200112L
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <stdatomic.h>
#if !defined(__rtems__)
#include <poll.h>
#endif

#define MAX_PACKET_SIZE (1048576)  /* 1 MB */

/* Flag to signal shutdown */
static volatile sig_atomic_t shutdown_requested = 0;

/*	12-byte EPP frame header: sdlp_channel (4), epi (4), length (4),
 *	all big-endian.							*/
static void	build_header(unsigned char *h, size_t length,
			int sdlp_channel, int epi)
{
	h[0] = (sdlp_channel >> 24) & 0xFF;
	h[1] = (sdlp_channel >> 16) & 0xFF;
	h[2] = (sdlp_channel >> 8) & 0xFF;
	h[3] = sdlp_channel & 0xFF;
	h[4] = (epi >> 24) & 0xFF;
	h[5] = (epi >> 16) & 0xFF;
	h[6] = (epi >> 8) & 0xFF;
	h[7] = epi & 0xFF;
	h[8] = (length >> 24) & 0xFF;
	h[9] = (length >> 16) & 0xFF;
	h[10] = (length >> 8) & 0xFF;
	h[11] = length & 0xFF;
}

static void	parse_header(const unsigned char *h, size_t *length,
			int *sdlp_channel, int *epi)
{
	*sdlp_channel = (h[0] << 24) | (h[1] << 16) | (h[2] << 8) | h[3];
	*epi = (h[4] << 24) | (h[5] << 16) | (h[6] << 8) | h[7];
	*length = ((size_t) h[8] << 24) | ((size_t) h[9] << 16)
			| ((size_t) h[10] << 8) | (size_t) h[11];
}

/*	*	*	Bit-bucket (sink) mode		*	*	*	*/

/*	Shared by both transports.  encapsulation_request discards the bundle
 *	and tallies it; the elapsed interval from the last reset is measured
 *	here so a reader is free of poll-granularity error.  One writer (the
 *	CLO thread) and one reader (the test), so the tallies are atomics and
 *	sink_start is set only at reset, before any send.		*/
static _Atomic int		sink_mode;
static _Atomic unsigned long	sink_packets;
static _Atomic unsigned long	sink_bytes;
static _Atomic unsigned long	sink_elapsed_us;
static struct timespec		sink_start;

static unsigned long	sink_delta_us(const struct timespec *now)
{
	return (unsigned long) ((now->tv_sec - sink_start.tv_sec) * 1000000L
			+ (now->tv_nsec - sink_start.tv_nsec) / 1000L);
}

void	epp_provider_sink_enable(void)
{
	sink_mode = 1;
}

void	epp_provider_sink_reset(void)
{
	atomic_store(&sink_packets, 0);
	atomic_store(&sink_bytes, 0);
	atomic_store(&sink_elapsed_us, 0);
	clock_gettime(CLOCK_MONOTONIC, &sink_start);
}

unsigned long	epp_provider_sink_packets(void)
{
	return atomic_load(&sink_packets);
}

unsigned long	epp_provider_sink_bytes(void)
{
	return atomic_load(&sink_bytes);
}

unsigned long	epp_provider_sink_elapsed_us(void)
{
	return atomic_load(&sink_elapsed_us);
}

/*	Tally one discarded bundle; return its length as "sent".	*/
static int	sink_consume(size_t length)
{
	struct timespec	now;

	clock_gettime(CLOCK_MONOTONIC, &now);
	atomic_fetch_add(&sink_packets, 1);
	atomic_fetch_add(&sink_bytes, (unsigned long) length);
	atomic_store(&sink_elapsed_us, sink_delta_us(&now));
	return (int) length;
}

#if defined(__rtems__)

/*	*	*	In-process ring-buffer transport	*	*	*/

#define RING_SIZE	(2 * 1024 * 1024)	/* > one max frame + slack */

static unsigned char	ring[RING_SIZE];
static size_t		ring_head;		/* next write offset	*/
static size_t		ring_tail;		/* next read offset	*/
static size_t		ring_len;		/* bytes buffered	*/
static pthread_mutex_t	ring_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t	ring_readable = PTHREAD_COND_INITIALIZER;
static pthread_cond_t	ring_writable = PTHREAD_COND_INITIALIZER;

static void	ring_put(const unsigned char *src, size_t n)
{
	size_t	first = RING_SIZE - ring_head;

	if (first > n)
	{
		first = n;
	}

	memcpy(ring + ring_head, src, first);
	if (n > first)
	{
		memcpy(ring, src + first, n - first);
	}

	ring_head = (ring_head + n) % RING_SIZE;
	ring_len += n;
}

static void	ring_get(unsigned char *dst, size_t n)
{
	size_t	first = RING_SIZE - ring_tail;

	if (first > n)
	{
		first = n;
	}

	memcpy(dst, ring + ring_tail, first);
	if (n > first)
	{
		memcpy(dst + first, ring, n - first);
	}

	ring_tail = (ring_tail + n) % RING_SIZE;
	ring_len -= n;
}

void	init_epp_sender(void)
{
	fprintf(stderr, "[i] epp_loopback: Sender initialized (ring).\n");
}

void	finalize_epp_sender(void)
{
	fprintf(stderr, "[i] epp_loopback: Sender finalized.\n");
}

/*
 * encapsulation_request - ENCAPSULATION.request: enqueue one bundle.
 *
 * The whole frame (header + data) is committed under the ring lock, so the
 * reader never observes a partial frame.  Returns bytes sent, or -1.
 */
int	encapsulation_request(unsigned char *data, size_t length,
		int sdlp_channel, int epi)
{
	unsigned char	header[12];
	size_t		total = 12 + length;

	if (length > MAX_PACKET_SIZE)
	{
		fprintf(stderr, "epp_loopback: Packet too large: %zu\n", length);
		return -1;
	}

	if (length == 0)
	{
		fprintf(stderr, "epp_loopback: refusing zero-length frame.\n");
		return -1;
	}

	if (sink_mode)
	{
		return sink_consume(length);
	}

	build_header(header, length, sdlp_channel, epi);

	pthread_mutex_lock(&ring_mutex);
	while ((RING_SIZE - ring_len) < total && !shutdown_requested)
	{
		pthread_cond_wait(&ring_writable, &ring_mutex);
	}

	if (shutdown_requested)
	{
		pthread_mutex_unlock(&ring_mutex);
		return -1;
	}

	ring_put(header, 12);
	ring_put(data, length);
	pthread_cond_signal(&ring_readable);
	pthread_mutex_unlock(&ring_mutex);

	return (int) length;
}

/*
 * encapsulation_indication - ENCAPSULATION.indication: dequeue one bundle.
 *
 * Returns bytes received, 0 on a framing error, 1 for a normal stop.
 */
size_t	encapsulation_indication(char *buffer, int *sdlp_channel, int *epi)
{
	unsigned char	header[12];
	size_t		length;

	pthread_mutex_lock(&ring_mutex);
	while (ring_len < 12 && !shutdown_requested)
	{
		pthread_cond_wait(&ring_readable, &ring_mutex);
	}

	if (shutdown_requested)
	{
		pthread_mutex_unlock(&ring_mutex);
		return 1;			/* Normal stop		*/
	}

	ring_get(header, 12);
	parse_header(header, &length, sdlp_channel, epi);
	if (length > MAX_PACKET_SIZE)
	{
		pthread_mutex_unlock(&ring_mutex);
		fprintf(stderr, "epp_loopback: Invalid packet length: %zu\n",
				length);
		return 0;
	}

	ring_get((unsigned char *) buffer, length);
	pthread_cond_signal(&ring_writable);
	pthread_mutex_unlock(&ring_mutex);

	return length;
}

/*
 * Interrupt a receiver parked in encapsulation_indication so shutdown can
 * proceed.  Called before the receiver thread is joined.
 */
void	epp_provider_interrupt(void)
{
	pthread_mutex_lock(&ring_mutex);
	shutdown_requested = 1;
	pthread_cond_broadcast(&ring_readable);
	pthread_cond_broadcast(&ring_writable);
	pthread_mutex_unlock(&ring_mutex);
}

void	epp_provider_cleanup(void)
{
	/*	Mirror epp_provider_interrupt: set the flag and wake any
	 *	waiters under the lock so a parked receiver cannot miss it.	*/
	pthread_mutex_lock(&ring_mutex);
	shutdown_requested = 1;
	pthread_cond_broadcast(&ring_readable);
	pthread_cond_broadcast(&ring_writable);
	pthread_mutex_unlock(&ring_mutex);
}

#else	/* !__rtems__ */

/*	*	*	Named-pipe (FIFO) transport		*	*	*/

#define LOOPBACK_FIFO_PATH "/tmp/epp_loopback_fifo"
#define POLL_TIMEOUT_MS (1000)  /* 1 second timeout for poll */

/* File descriptors for FIFO */
static int write_fd = -1;
static int read_fd = -1;
static pthread_mutex_t write_mutex = PTHREAD_MUTEX_INITIALIZER;

/*
 * init_epp_sender - Initialize the EPP sender.
 *
 * Opens the FIFO O_RDWR so the open does not block waiting for the other
 * end; this lets the sender and receiver processes start independently.
 */
void init_epp_sender(void)
{
	/* Create FIFO if it doesn't exist */
	if (mkfifo(LOOPBACK_FIFO_PATH, 0666) < 0 && errno != EEXIST)
	{
		fprintf(stderr, "epp_loopback: Failed to create FIFO: %s\n",
				strerror(errno));
		return;
	}

	write_fd = open(LOOPBACK_FIFO_PATH, O_RDWR);
	if (write_fd >= 0)
	{
		fprintf(stderr, "[i] epp_loopback: Sender initialized.\n");
	}
	else
	{
		fprintf(stderr, "epp_loopback: Failed to open FIFO for writing: %s\n",
				strerror(errno));
	}
}

/*
 * finalize_epp_sender - Clean up the EPP sender.
 */
void finalize_epp_sender(void)
{
	if (write_fd >= 0)
	{
		close(write_fd);
		write_fd = -1;
		fprintf(stderr, "[i] epp_loopback: Sender finalized.\n");
	}
}

/*
 * encapsulation_request - Send a bundle via EPP (ENCAPSULATION.request).
 *
 * Returns: Number of bytes sent, or -1 on error.
 */
int encapsulation_request(unsigned char *data, size_t length,
		int sdlp_channel, int epi)
{
	unsigned char header[12];
	ssize_t written;

	if (length > MAX_PACKET_SIZE)
	{
		fprintf(stderr, "epp_loopback: Packet too large: %zu\n", length);
		return -1;
	}

	if (length == 0)
	{
		fprintf(stderr, "epp_loopback: refusing zero-length frame.\n");
		return -1;
	}

	if (sink_mode)
	{
		return sink_consume(length);
	}

	if (write_fd < 0)
	{
		fprintf(stderr, "epp_loopback: FIFO not open for writing.\n");
		return -1;
	}

	build_header(header, length, sdlp_channel, epi);

	pthread_mutex_lock(&write_mutex);

	written = write(write_fd, header, 12);
	if (written != 12)
	{
		pthread_mutex_unlock(&write_mutex);
		fprintf(stderr, "epp_loopback: Failed to write header.\n");
		return -1;
	}

	written = write(write_fd, data, length);
	if (written != (ssize_t)length)
	{
		pthread_mutex_unlock(&write_mutex);
		fprintf(stderr, "epp_loopback: Failed to write packet data.\n");
		return -1;
	}

	pthread_mutex_unlock(&write_mutex);

	return (int)length;
}

/*
 * init_receiver - Initialize the EPP receiver.  Opens the FIFO O_RDWR so the
 * open does not block waiting for a writer.
 */
static void init_receiver(void)
{
	if (read_fd >= 0)
	{
		return; /* Already initialized */
	}

	/* Create FIFO if it doesn't exist */
	if (mkfifo(LOOPBACK_FIFO_PATH, 0666) < 0 && errno != EEXIST)
	{
		fprintf(stderr, "epp_loopback: Failed to create FIFO: %s\n",
				strerror(errno));
		return;
	}

	read_fd = open(LOOPBACK_FIFO_PATH, O_RDWR);
	if (read_fd >= 0)
	{
		fprintf(stderr, "[i] epp_loopback: Receiver initialized.\n");
	}
	else
	{
		fprintf(stderr, "epp_loopback: Failed to open FIFO for reading: %s\n",
				strerror(errno));
	}
}

/*
 * Helper function to read with poll timeout.
 * Returns bytes read, 0 for timeout/shutdown, -1 for error.
 */
static ssize_t read_with_timeout(int fd, void *buf, size_t count)
{
	struct pollfd pfd;
	int poll_result;

	pfd.fd = fd;
	pfd.events = POLLIN;

	while (!shutdown_requested)
	{
		poll_result = poll(&pfd, 1, POLL_TIMEOUT_MS);
		if (poll_result < 0)
		{
			if (errno == EINTR)
			{
				continue;  /* Interrupted, retry */
			}
			return -1;  /* Error */
		}
		if (poll_result == 0)
		{
			continue;  /* Timeout, check shutdown and retry */
		}
		if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
		{
			return 0;  /* Error or hangup */
		}
		if (pfd.revents & POLLIN)
		{
			return read(fd, buf, count);
		}
	}

	return 0;  /* Shutdown requested */
}

/*
 * encapsulation_indication - Receive a bundle via EPP (ENCAPSULATION.indication).
 *
 * Returns: Number of bytes received, 0 for error, 1 for normal stop.
 */
size_t encapsulation_indication(char *buffer, int *sdlp_channel, int *epi)
{
	unsigned char header[12];
	ssize_t bytes_read;
	size_t length;
	size_t total_read;

	/* Initialize receiver on first call */
	if (read_fd < 0)
	{
		init_receiver();
		if (read_fd < 0)
		{
			return 1; /* Signal normal stop */
		}
	}

	/* Read header with timeout */
	bytes_read = read_with_timeout(read_fd, header, 12);
	if (bytes_read == 0)
	{
		/* Timeout/shutdown or EOF - signal normal stop */
		return 1;
	}
	if (bytes_read < 0 || bytes_read != 12)
	{
		if (!shutdown_requested)
		{
			fprintf(stderr, "epp_loopback: Failed to read header.\n");
		}
		return 1; /* Signal normal stop on error */
	}

	parse_header(header, &length, sdlp_channel, epi);

	if (length > MAX_PACKET_SIZE)
	{
		fprintf(stderr, "epp_loopback: Invalid packet length: %zu\n", length);
		return 0;
	}

	/* Read packet data */
	total_read = 0;
	while (total_read < length && !shutdown_requested)
	{
		bytes_read = read_with_timeout(read_fd, buffer + total_read,
					       length - total_read);
		if (bytes_read <= 0)
		{
			if (!shutdown_requested)
			{
				fprintf(stderr, "epp_loopback: Failed to read packet data.\n");
			}
			return 1; /* Signal normal stop */
		}
		total_read += bytes_read;
	}

	if (shutdown_requested)
	{
		return 1; /* Signal normal stop */
	}

	return length;
}

/*
 * Interrupt a receiver parked in a blocking encapsulation_indication read:
 * set the shutdown flag and write a short sentinel so the read returns.
 */
void epp_provider_interrupt(void)
{
	unsigned char	wake[12];

	shutdown_requested = 1;
	if (read_fd >= 0)
	{
		memset(wake, 0, sizeof wake);
		(void) write(read_fd, wake, sizeof wake);
	}
}

/*
 * Cleanup function - closes file descriptors and removes the FIFO.
 */
void epp_provider_cleanup(void)
{
	shutdown_requested = 1;
	if (write_fd >= 0)
	{
		close(write_fd);
		write_fd = -1;
	}
	if (read_fd >= 0)
	{
		close(read_fd);
		read_fd = -1;
	}
	/* Remove FIFO */
	unlink(LOOPBACK_FIFO_PATH);
}

#endif	/* __rtems__ */

/*
 * Signal handler to request graceful shutdown
 */
static void handle_shutdown_signal(int signum)
{
	(void)signum;
	shutdown_requested = 1;
}

/*
 * Initialization function - called by eppcli/eppclo after dlopen.
 * Sets up signal handlers for graceful shutdown.
 */
void epp_provider_init(void)
{
	struct sigaction sa;
	sa.sa_handler = handle_shutdown_signal;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
}
