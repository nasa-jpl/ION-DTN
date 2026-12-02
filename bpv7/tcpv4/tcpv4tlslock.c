// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
	tcpv4tlslock.c:	a lock that serves its waiters in turn; see
			tcpv4tlslock.h.
								*/

#include "tcpv4tlslock.h"

int tcpv4TlsLockInit(Tcpv4TlsLock *lock)
{
	lock->next = 0;
	lock->serving = 0;
	if (pthread_mutex_init(&lock->mutex, NULL) != 0)
	{
		return -1;
	}

	if (pthread_cond_init(&lock->turn, NULL) != 0)
	{
		pthread_mutex_destroy(&lock->mutex);
		return -1;
	}

	return 0;
}

void tcpv4TlsLockDestroy(Tcpv4TlsLock *lock)
{
	pthread_cond_destroy(&lock->turn);
	pthread_mutex_destroy(&lock->mutex);
}

void tcpv4TlsLockTake(Tcpv4TlsLock *lock)
{
	unsigned long ticket;

	pthread_mutex_lock(&lock->mutex);
	ticket = lock->next++;
	while (ticket != lock->serving)
	{
		pthread_cond_wait(&lock->turn, &lock->mutex);
	}

	pthread_mutex_unlock(&lock->mutex);
}

void tcpv4TlsLockGive(Tcpv4TlsLock *lock)
{
	pthread_mutex_lock(&lock->mutex);
	lock->serving++;
	pthread_cond_broadcast(&lock->turn);
	pthread_mutex_unlock(&lock->mutex);
}
