/* Check the shared STCP receive limit and both BRS sender waits.
 * Use private socket pairs so these checks never touch the loopback node's
 * authenticated connection. */
#include "../../bpv7/brs/brscla.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>
#include "check.h"

static void checkLength(void)
{
	int		   pair[2];
	unsigned long long configured = STCPCLA_MAX_BUNDLE_LEN;
	unsigned int	   limit = configured > INT_MAX ? INT_MAX :
							  (unsigned int) configured;
	unsigned int	   prefix[2];
	char		   marker = 'x';
	char		   received;

	fail_unless(stcpLengthAllowed(limit));
	fail_unless(!stcpLengthAllowed(limit + 1U));
	fail_unless(!stcpLengthAllowed((unsigned int) INT_MAX + 1U));

	/* A keepalive is skipped. Rejection must leave the body unread. */
	fail_unless(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
	prefix[0] = 0;
	prefix[1] = htonl(limit + 1U);
	fail_unless(write(pair[0], prefix, sizeof prefix) == sizeof prefix);
	fail_unless(write(pair[0], &marker, 1) == 1);
	fail_unless(shutdown(pair[0], SHUT_WR) == 0);
	fail_unless(receiveBundleByStcp(&pair[1], NULL, NULL, NULL) == 0);
	fail_unless(read(pair[1], &received, 1) == 1 && received == marker);
	close(pair[0]);
	close(pair[1]);
}

static void *waitForBundle(void *arg)
{
	sm_SemId sem = *(sm_SemId *) arg;
	return sm_SemTake(sem) == 0 && sm_SemEnded(sem) ? NULL : arg;
}

static void checkClientStop(void)
{
	sm_SemId  sem = sm_SemCreate(SM_NO_KEY, SM_SEM_FIFO);
	pthread_t sender;
	void	 *result;

	fail_unless(sem != SM_SEM_NONE);
	fail_unless(sm_SemTake(sem) == 0);
	fail_unless(pthread_create(&sender, NULL, waitForBundle, &sem) == 0);
	stopBrsSender(-1, sem);
	fail_unless(pthread_join(sender, &result) == 0 && result == NULL);
	sm_SemDelete(sem);
}

static void *sendKeepalive(void *arg)
{
	int sock = *(int *) arg;
	return sendBundleByBrs(sock, 0, 0, NULL) == 0 ? NULL : arg;
}

static void checkServerStop(void)
{
	int	  pair[2];
	pthread_t sender;
	void	 *result;
	char	  data[4096] = { 0 };
	int	  flags;

	/* Fill the send queue so a write cannot complete until shutdown.
	 * Keep the peer open throughout the join. */
	fail_unless(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
	flags = fcntl(pair[0], F_GETFL);
	fail_unless(flags >= 0);
	fail_unless(fcntl(pair[0], F_SETFL, flags | O_NONBLOCK) == 0);
	while (write(pair[0], data, sizeof data) > 0)
	{
	}
	int full = errno == EAGAIN || errno == EWOULDBLOCK;
	fail_unless(full);
	fail_unless(fcntl(pair[0], F_SETFL, flags) == 0);
	fail_unless(pthread_create(&sender, NULL, sendKeepalive, pair) == 0);
	stopBrsSender(pair[0], SM_SEM_NONE);
	fail_unless(pthread_join(sender, &result) == 0 && result == NULL);
	fail_unless(fcntl(pair[0], F_GETFD) >= 0);
	close(pair[0]);
	close(pair[1]);
}

/* Stop just the server while the client is idle.  The client must
 * wake its own outduct before the next keepalive or node shutdown. */
static void checkPeerDisconnect(void)
{
	VOutduct  *client;
	PsmAddress elt;
	int	   tries;

	findOutduct("brsc", "localhost:4556_1", &client, &elt);
	fail_unless(elt != 0);
	fail_unless(!sm_SemEnded(client->semaphore));
	bpStopInduct("brss", "0.0.0.0:4556");
	for (tries = 0; tries < 30 && !sm_SemEnded(client->semaphore); tries++)
	{
		microsnooze(100000);
	}

	fail_unless(sm_SemEnded(client->semaphore));
}

void checkBrsTeardown(void)
{
	void (*previous)(int) = signal(SIGPIPE, SIG_IGN);

	alarm(10);
	checkLength();
	checkClientStop();
	checkServerStop();
	alarm(0);
	signal(SIGPIPE, previous);
	checkPeerDisconnect();
}
