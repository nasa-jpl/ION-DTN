// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
	tcpclv4tlslock.h:	a lock that serves its waiters in turn, for the TLS
			backends of the TCPCLv4 convergence layer whose
			library allows one thread at a time on a
			connection.

			A session's receiver reads while its senders write
			(see tcpclv4io.c).  Where the TLS library will not
			have two threads on one connection at once, every
			call on it is made under a lock that is never held
			across a wait.  A plain mutex is not enough for
			that: the receiver, reading a segment a record at a
			time, takes it again the moment it lets go, before
			a sender woken to take it has run - so it can keep
			it for as long as the peer keeps sending, while
			this node's own transfers, acknowledgements and
			keepalives wait.  Taking turns in the order they
			were asked for keeps both directions moving.
								*/

#ifndef TCPCLV4TLSLOCK_H
#define TCPCLV4TLSLOCK_H

#include <pthread.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct
{
	pthread_mutex_t	mutex;
	pthread_cond_t	turn;
	unsigned long	next;	 /* The ticket the next taker draws.	*/
	unsigned long	serving; /* The ticket whose holder may go on.	*/
} Tcpclv4TlsLock;

/*	Returns 0 on success, -1 on failure.				*/
int tcpclv4TlsLockInit(Tcpclv4TlsLock *lock);
void tcpclv4TlsLockDestroy(Tcpclv4TlsLock *lock);

/*	Wait for this caller's turn, behind every caller that asked
 *	before it.							*/
void tcpclv4TlsLockTake(Tcpclv4TlsLock *lock);

/*	End this caller's turn and start the next one's.		*/
void tcpclv4TlsLockGive(Tcpclv4TlsLock *lock);

#ifdef __cplusplus
}
#endif

#endif /* TCPCLV4TLSLOCK_H */
