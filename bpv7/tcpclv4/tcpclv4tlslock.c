// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4tlslock.c: a lock that serves its waiters in turn; see
 * tcpclv4tlslock.h.
 */

#include "tcpclv4tlslock.h"
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>

bool tcpclv4TlsLockInit(struct Tcpclv4TlsLock *lock)
{
	lock->next = 0;
	lock->serving = 0;
	if (pthread_mutex_init(&lock->mutex, NULL) != 0)
	{
		return false;
	}

	if (pthread_cond_init(&lock->turn, NULL) != 0)
	{
		pthread_mutex_destroy(&lock->mutex);
		return false;
	}

	return true;
}

void tcpclv4TlsLockDestroy(struct Tcpclv4TlsLock *lock)
{
	pthread_cond_destroy(&lock->turn);
	pthread_mutex_destroy(&lock->mutex);
}

void tcpclv4TlsLockTake(struct Tcpclv4TlsLock *lock)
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

void tcpclv4TlsLockGive(struct Tcpclv4TlsLock *lock)
{
	pthread_mutex_lock(&lock->mutex);
	lock->serving++;
	pthread_cond_broadcast(&lock->turn);
	pthread_mutex_unlock(&lock->mutex);
}
