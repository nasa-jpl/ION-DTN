/*
	stcpcla.h:	common definitions for simple TCP
			convergence layer adapter modules.

	Author: Scott Burleigh, JPL

	Modification History:
	Date  Who What

	Copyright (c) 2003, California Institute of Technology.
	ALL RIGHTS RESERVED.  U.S. Government Sponsorship
	acknowledged.
									*/

#ifndef STCPCLA_H
#define STCPCLA_H

#include "bpP.h"

#include <limits.h>
#include <pthread.h>
#include "dtn2fw.h"
#include "ipnfw.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef ENABLE_HIGH_SPEED
#define STCPCLA_BUFSZ		(64 * 1024)
#else
#define STCPCLA_BUFSZ		(512 * 1024)
#endif

/* Limit the serialized bundle (headers included) on STCP and BRS.
 * The signed acquisition counters impose a separate upper bound. */
#ifndef STCPCLA_MAX_BUNDLE_LEN
#define STCPCLA_MAX_BUNDLE_LEN (50U * 1024 * 1024)
#endif

static inline int stcpLengthAllowed(unsigned int length)
{
	const unsigned long long configured = STCPCLA_MAX_BUNDLE_LEN;

	return length <= INT_MAX && length <= configured;
}

#define BpStcpDefaultPortNbr	4456

#ifndef STCP_KEEPALIVE_PERIOD
#define STCP_KEEPALIVE_PERIOD	(15)
#endif

/*	Note that libstcpcla functionality is invoked not only by
 *	the stcp CLA but also by the brss and brsc (Bundle Relay
 *	Service) CLAs.  Because outduct management is different for
 *	these different CL protocols, the invoking CLA's protocol
 *	name must be provided as an argument to some of the functions.	*/

extern int	openStcpOutductSocket(char *protocolName, char *ductName,
			int *bundleSocket);
/* BRS borrows an authenticated socket and never reconnects it. */
extern int	sendBundleByBrs(int sock, unsigned int bundleLength,
		     SdrObject bundleZco, char *buffer);
extern int	sendBundleByStcp(char *protocolName, char *ductName,
			int *bundleSocket, unsigned int bundleLength,
			SdrObject bundleZco, char *buffer);
extern int	receiveBundleByStcp(int *bundleSocket, AcqWorkArea *work,
			char *buffer, ReqAttendant *attendant);
extern void	closeStcpOutductSocket(int *bundleSocket);

#ifdef __cplusplus
}
#endif

#endif /* STCPCLA_H */
