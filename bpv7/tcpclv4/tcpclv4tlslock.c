// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4tlslock.c: a lock that serves its waiters in turn; see
 * tcpclv4tlslock.h.
 */

#include "tcpclv4tlslock.h"
#include <pthread.h>
#include <stddef.h>

int tcpclv4TlsLockInit(Tcpclv4TlsLock *lock)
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

void tcpclv4TlsLockDestroy(Tcpclv4TlsLock *lock)
{
	pthread_cond_destroy(&lock->turn);
	pthread_mutex_destroy(&lock->mutex);
}

void tcpclv4TlsLockTake(Tcpclv4TlsLock *lock)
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

void tcpclv4TlsLockGive(Tcpclv4TlsLock *lock)
{
	pthread_mutex_lock(&lock->mutex);
	lock->serving++;
	pthread_cond_broadcast(&lock->turn);
	pthread_mutex_unlock(&lock->mutex);
}
