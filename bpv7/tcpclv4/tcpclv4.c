// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4.c: BP TCPCLv4 convergence-layer daemon (RFC 9174).
 *
 * Accepts inbound TCPCL sessions and injects the bundles
 * they carry into ION, and opens sessions for the egress
 * plans that cite tcpclv4 outducts and drains those
 * outducts, transmitting over the session to that node
 * (reusing an existing session to the node when one
 * exists).
 */
// clang-format off
#include "platform.h" /* First: its feature-test macros. */
// clang-format on

#include "tcpclv4.h"
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "bp.h"
#include "bpP.h"
#include "ion.h"
#include "platform_sm.h"
#include "psm.h"
#include "sdrlist.h"
#include "sdrxn.h"
#include "smlist.h"
#include "tcpclv4nodeid.h"
#include "tcpclv4session.h"
#include "tcpclv4tls.h"
#include "zco.h"

/*
 * Per-session receive state.  Every session's receiver thread gets its
 * own acquisition work area and attendant, so that one session
 * stalling on ZCO space cannot corrupt another's acquisition.
 */

typedef struct Tcpclv4Rx
{
	struct Tcpclv4Rx *next;
	AcqWorkArea	 *work;
	ReqAttendant	  attendant;
	int		  hasAttendant;
	int		  acquiring; /* A transfer is part way in. */
} Tcpclv4Rx;

/*
 * One egress neighbour: a node reachable via a tcpclv4 outduct.  A
 * sender thread drains the outduct and transmits over the session to
 * nodeId, opening one to the outduct's host:port if none exists.
 *
 * The neighbour is named by the plan's neighbour EID rather than by a
 * node number, so a peer named in any EID scheme is reachable: it is
 * that EID which the peer's own SESS_INIT node ID is matched against
 * (RFC 9174 4.6) and which its certificate has to authenticate
 * (4.4.4.3), and neither of those is an ipn-only question.
 */

typedef struct Tcpclv4Neighbor
{
	struct Tcpclv4Neighbor *next;
	char			nodeId[MAX_EID_LEN];
	char			outductName[MAX_CL_DUCT_NAME_LEN + 1];
	VOutduct	       *vduct;
	pthread_t		sender;
	int			hasSender;
} Tcpclv4Neighbor;

static Tcpclv4Engine   *Engine;
static VInduct	       *RxInduct;
static Tcpclv4Rx       *Receivers;
static pthread_mutex_t	ReceiversMutex = PTHREAD_MUTEX_INITIALIZER;
static Tcpclv4Neighbor *Neighbors;
static pthread_mutex_t	NeighborsMutex = PTHREAD_MUTEX_INITIALIZER;
static volatile int	Running;

static void interruptThread(int signum)
{
	(void) signum;

	isignal(SIGTERM, interruptThread);
	Running = 0;
	ionKillMainThread("tcpclv4");
}

/* Reception */

static void *rxOpen(void *user)
{
	Tcpclv4Rx *rx = MTAKE(sizeof(Tcpclv4Rx));

	(void) user;

	if (rx == NULL)
	{
		putErrmsg("tcpclv4: no memory for reception context.", NULL);
		return NULL;
	}

	memset(rx, 0, sizeof(*rx));
	rx->work = bpGetAcqArea(RxInduct);
	if (rx->work == NULL)
	{
		putErrmsg("tcpclv4 can't get acquisition work area.", NULL);
		MRELEASE(rx);
		return NULL;
	}

	if (ionStartAttendant(&rx->attendant) < 0)
	{
		putErrmsg("tcpclv4 can't initialize blocking acquisition.", NULL);
		bpReleaseAcqArea(rx->work);
		MRELEASE(rx);
		return NULL;
	}

	rx->hasAttendant = 1;
	pthread_mutex_lock(&ReceiversMutex);
	rx->next = Receivers;
	Receivers = rx;
	pthread_mutex_unlock(&ReceiversMutex);
	return rx;
}

/*
 * Inject a received bundle into ION a window at a time, so that a
 * bundle of any size is acquired in bounded memory.  Each of these
 * is called on the session's delivery thread, and only there, so the
 * acquisition work area is never touched by two threads at once.
 *
 * bpContinueAcq is given the attendant so that, when ZCO reception
 * space is exhausted, it blocks until space frees rather than
 * dropping the bundle; that stalls the delivery thread, then the
 * receiver thread behind it, and so backpressures the peer.
 */

static int rxBegin(void *parm)
{
	Tcpclv4Rx *rx = parm;

	if (bpBeginAcq(rx->work, 0, NULL) < 0)
	{
		putErrmsg("tcpclv4: can't begin acquisition.", NULL);
		return -1;
	}

	rx->acquiring = 1;
	return 0;
}

static int rxAppend(void *parm, unsigned char *data, int len)
{
	Tcpclv4Rx *rx = parm;

	if (len == 0)
	{
		return 0;
	}

	if (bpContinueAcq(rx->work, (char *) data, len, &rx->attendant, 0) < 0)
	{
		/*
		 * Give back whatever ZCO space the acquisition has
		 * taken so far, which the next bpBeginAcq would not.
		 */

		rx->acquiring = 0;
		bpCancelAcq(rx->work);
		putErrmsg("tcpclv4: can't acquire bundle.", NULL);
		return -1;
	}

	return 0;
}

static int rxEnd(void *parm)
{
	Tcpclv4Rx *rx = parm;

	rx->acquiring = 0;
	if (bpEndAcq(rx->work) < 0)
	{
		putErrmsg("tcpclv4: can't acquire bundle.", NULL);
		return -1;
	}

	return 0;
}

/*
 * Abandon a transfer that was begun but will not be completed - one
 * refused part way through, or one the session died under - so that
 * the ZCO space it has taken so far is released rather than held
 * until the daemon exits.
 */

static void rxCancel(void *parm)
{
	Tcpclv4Rx *rx = parm;

	if (rx->acquiring)
	{
		rx->acquiring = 0;
		bpCancelAcq(rx->work);
	}
}

static void rxClose(void *parm)
{
	Tcpclv4Rx  *rx = parm;
	Tcpclv4Rx **pp;

	pthread_mutex_lock(&ReceiversMutex);
	for (pp = &Receivers; *pp != NULL; pp = &(*pp)->next)
	{
		if (*pp == rx)
		{
			*pp = rx->next;
			break;
		}
	}

	pthread_mutex_unlock(&ReceiversMutex);

	rxCancel(rx);
	if (rx->hasAttendant)
	{
		ionStopAttendant(&rx->attendant);
	}

	bpReleaseAcqArea(rx->work);
	MRELEASE(rx);
}

/*
 * Unblock every acquisition that is waiting for ZCO space, so that
 * the receiver threads can notice the shutdown.
 */

static void pauseReceivers(void)
{
	Tcpclv4Rx *rx;

	pthread_mutex_lock(&ReceiversMutex);
	for (rx = Receivers; rx != NULL; rx = rx->next)
	{
		if (rx->hasAttendant)
		{
			ionPauseAttendant(&rx->attendant);
		}
	}

	pthread_mutex_unlock(&ReceiversMutex);
}

/*
 * What this node will actually accept: the reception ZCO budget the
 * operator gave ION.  RFC 9174 4.7 asks that the Transfer MRU be "a
 * firm limitation of what the entity will accept", and this is that
 * limitation - a bundle beyond it could not be acquired however much
 * memory this adapter were willing to spend on it.  Returns 0 when
 * the budget cannot be read.
 */

static uvast ionReceptionBudget(void)
{
	Sdr    sdr = getIonsdr();
	double heap;
	double file;
	double bulk;

	CHKZERO(sdr_begin_xn(sdr)); /* Just to lock memory. */
	heap = zco_get_max_heap_occupancy(sdr, ZcoInbound);
	file = zco_get_max_file_occupancy(sdr, ZcoInbound);
	bulk = zco_get_max_bulk_occupancy(sdr, ZcoInbound);
	sdr_exit_xn(sdr);

	if (heap + file + bulk <= 0.0)
	{
		return 0;
	}

	return (uvast) (heap + file + bulk);
}

/*
 * Fill in the Transfer MRU the operator left to us, and say what it
 * came to: an operator reading the log should not have to work out
 * what this induct told its peers it would accept.
 */

static void resolveTransferMru(Tcpclv4Config *cfg)
{
	char txt[256];

	if (cfg->transferMru == 0)
	{
		cfg->transferMru = ionReceptionBudget();
		if (cfg->transferMru == 0)
		{
			cfg->transferMru = TCPCLV4_DEFAULT_TRANSFER_MRU;
		}
	}

	isprintf(txt, sizeof(txt),
			"[i] tcpclv4: Transfer MRU " UVAST_FIELDSPEC
			", acquisition window %d bytes, transmit buffer %d"
			" bytes.",
			cfg->transferMru, cfg->acqWindow, cfg->txBufSize);
	writeMemo(txt);
}

/*
 * ION acquires a bundle into the SDR heap only while the whole of it
 * fits maxAcqInHeap - bpadmin's "m heapmax" - and writes the rest to
 * a file, one open/write/close/unlink per bundle.  That costs far
 * more than this convergence layer does, and the default is 560
 * bytes, so a node that has not raised it spools very nearly every
 * bundle through the file system.  The cliff is silent, so say so
 * when it lies below a bundle that fits one acquisition window.
 */

static void checkAcqHeapMax(int acqWindow)
{
	Sdr sdr = getIonsdr();
	OBJ_POINTER(BpDB, bpdb);
	unsigned int maxAcqInHeap;
	char	     txt[512];

	CHKVOID(sdr_begin_xn(sdr));
	GET_OBJ_POINTER(sdr, BpDB, bpdb, getBpDbObject());
	maxAcqInHeap = bpdb->maxAcqInHeap;
	sdr_exit_xn(sdr);

	if (maxAcqInHeap >= (unsigned int) acqWindow)
	{
		return;
	}

	isprintf(txt, sizeof(txt),
			"[?] tcpclv4: ION acquires at most %u bytes into the"
			" heap, below this induct's acquisition window of %d;"
			" every larger bundle is spooled through a file on"
			" reception.  Consider 'm heapmax %d' in bpadmin.",
			maxAcqInHeap, acqWindow, acqWindow);
	writeMemo(txt);
}

/*
 * ION's working memory is one partition shared by every ION task on
 * the node, and each session of this induct takes its buffers from
 * it.  A partition too small for the sessions -L admits fails only as
 * they come up: a session that cannot have its acquisition windows is
 * turned down with "Resource exhaustion" and redialled into the same
 * shortage.  So compare the two at start-up and say so.
 */

static void checkWorkingMemory(const Tcpclv4Config *cfg)
{
	PsmUsageSummary usage;
	uvast		perSession = tcpclv4SessionFootprint(cfg);
	uvast		total = perSession * (uvast) cfg->maxSessions;
	char		txt[512];

	psm_usage(getIonwm(), &usage);
	if (total <= (uvast) usage.partitionSize)
	{
		return;
	}

	isprintf(txt, sizeof(txt),
			"[?] tcpclv4: a session takes " UVAST_FIELDSPEC
			" bytes of ION working memory, so the %d sessions -L"
			" admits could take " UVAST_FIELDSPEC
			", more than the " UVAST_FIELDSPEC
			" there is.  Lower -L, -X or the -M"
			" window, or raise wmSize.",
			perSession, cfg->maxSessions, total,
			(uvast) usage.partitionSize);
	writeMemo(txt);
}

/* Transmission */

/*
 * The engine reads a bundle's octets through these, so that it needs
 * to know nothing of ZCOs or of BP.  A bundle is streamed out a
 * bufferful at a time rather than copied whole into memory, which
 * keeps each SDR transaction short - the SDR lock is held against
 * every other ION task for its duration - and takes the ceiling off
 * how large a bundle this CLA can send.
 */

typedef struct
{
	SdrObject bundle;
	ZcoReader reader;
} Tcpclv4TxCursor;

static int txOpen(void *user, SdrObject bundle, void **cursor)
{
	Tcpclv4TxCursor *c;

	(void) user;

	c = MTAKE(sizeof(Tcpclv4TxCursor));
	if (c == NULL)
	{
		putErrmsg("tcpclv4: no memory for a transmission cursor.", NULL);
		return -1;
	}

	c->bundle = bundle;
	zco_start_transmitting(bundle, &c->reader);
	zco_track_file_offset(&c->reader);
	*cursor = c;
	return 0;
}

static int txRead(void *user, void *cursor, char *into, int len)
{
	Sdr		 sdr = getIonsdr();
	Tcpclv4TxCursor *c = cursor;
	int		 got;

	(void) user;

	CHKERR(sdr_begin_xn(sdr));
	got = zco_transmit(sdr, &c->reader, len, into);
	if (sdr_end_xn(sdr) < 0)
	{
		putErrmsg("tcpclv4: can't issue from ZCO.", NULL);
		return -1;
	}

	return got;
}

static void txClose(void *user, void *cursor)
{
	(void) user;

	MRELEASE(cursor);
}

/*
 * Report one transfer's outcome to BP.  This runs on whichever engine
 * thread established it - the receiver thread when an XFER_ACK
 * completes the transfer, the clock thread when a failed session is
 * reaped - and every bundle handed to the engine reaches it once.
 */

static void txDone(void *user, SdrObject bundle, int succeeded)
{
	(void) user;

	if (succeeded)
	{
		if (bpHandleXmitSuccess(bundle) < 0)
		{
			putErrmsg("tcpclv4 can't handle xmit success.", NULL);
			ionKillMainThread("tcpclv4");
		}

		return;
	}

	if (bpHandleXmitFailure(bundle) < 0)
	{
		putErrmsg("tcpclv4 can't handle xmit failure.", NULL);
		ionKillMainThread("tcpclv4");
	}
}

/*
 * Wait seconds before the next bundle, or less if the outduct is
 * stopped meanwhile: a stop joins the sender, and bpStop kills a CLA
 * that has not ended 5 s after it was asked to.
 */

static void pauseSender(Tcpclv4Neighbor *nb, int seconds)
{
	int tenths;

	for (tenths = 10 * seconds;
			tenths > 0 && !sm_SemEnded(nb->vduct->semaphore);
			tenths--)
	{
		microsnooze(100000);
	}
}

/*
 * Drain one tcpclv4 outduct, handing each bundle to the session to the
 * neighbour (opening one on demand, or reusing an accepted one).
 * The hand-off does not wait for the bundle to be written, let alone
 * acknowledged, so this thread goes straight back to the outduct and
 * several transfers are in flight at once.
 */

static void *senderThread(void *parm)
{
	Tcpclv4Neighbor *nb = parm;
	Sdr		 sdr = getIonsdr();
	SdrObject	 bundleZco;
	BpAncillaryData	 ancillaryData;
	vast		 bundleLength;
	int		 refusals = 0;

	/*
	 * Adopt the outduct: mark it serviced by this thread and make
	 * sure its semaphore is live so bpDequeue can be woken.
	 */

	nb->vduct->hasThread = 1;
	nb->vduct->cloThread = pthread_self();
	sm_SemUnend(nb->vduct->semaphore);

	while (!(sm_SemEnded(nb->vduct->semaphore)))
	{
		if (bpDequeue(nb->vduct, &bundleZco, &ancillaryData, -1) < 0)
		{
			putErrmsg("Can't dequeue bundle.", nb->outductName);
			break;
		}

		if (bundleZco == 0) /* Outduct closed. */
		{
			break;
		}

		if (bundleZco == 1) /* Corrupt bundle. */
		{
			continue;
		}

		CHKNULL(sdr_begin_xn(sdr));
		bundleLength = zco_length(sdr, bundleZco);
		sdr_exit_xn(sdr);

		/*
		 * From here the engine owns the bundle and reports its
		 * outcome through txDone - unless it declines it, in
		 * which case it is still ours to requeue.
		 */

		if (tcpclv4EngineSendTo(Engine, nb->nodeId, nb->outductName,
				    bundleZco, bundleLength) == 0)
		{
			refusals = 0;
			continue;
		}

		/*
		 * No session took the bundle, so it goes back to BP to
		 * be offered again.  BP offers it again at once, and
		 * the reason the engine declined is usually one that
		 * has not gone away a microsecond later - a
		 * reconnection backoff that has seconds to run, a peer
		 * that is down, a bundle larger than the peer's
		 * Transfer MRU, which will be refused for as long as
		 * the bundle lives.  Without a pause here the two of
		 * us spin: dequeue, decline, requeue, dequeue.  So
		 * wait, a little longer for each successive refusal,
		 * and say so once rather than once per turn round the
		 * loop.
		 */

		if (refusals == 0)
		{
			writeMemoNote("[?] tcpclv4: no session took the"
				      " bundle, will retry;",
					nb->outductName);
		}

		if (bpHandleXmitFailure(bundleZco) < 0)
		{
			break;
		}

		refusals++;
		pauseSender(nb,
				refusals < TCPCLV4_RETRY_MAX_SEC ?
						refusals :
						TCPCLV4_RETRY_MAX_SEC);
	}

	nb->vduct->hasThread = 0;
	return NULL;
}

/*
 * Add a sender for a tcpclv4 outduct if one is not already running.
 * Called on the (single) rescan thread, so no lock is needed to
 * insert; the NeighborsMutex only guards traversal from the shutdown
 * path.
 */

static int ensureNeighbor(const char *nodeId, const char *outductName,
		VOutduct *vduct)
{
	Tcpclv4Neighbor *nb;
	char		 host[TCPCLV4_MAX_HOST_LEN];
	int		 port = TCPCLV4_DEFAULT_PORT;

	for (nb = Neighbors; nb != NULL; nb = nb->next)
	{
		if (strcmp(nb->outductName, outductName) == 0)
		{
			return 0; /* Already have a sender. */
		}
	}

	if (parseTcpclv4DuctName(outductName, host, &port) < 0)
	{
		writeMemoNote("[?] tcpclv4: bad tcpclv4 outduct name",
				(char *) (uintptr_t) outductName);
		return 0;
	}

	nb = MTAKE(sizeof(Tcpclv4Neighbor));
	if (nb == NULL)
	{
		putErrmsg("tcpclv4 can't allocate neighbour.", outductName);
		return -1;
	}

	memset(nb, 0, sizeof(*nb));
	istrcpy(nb->nodeId, nodeId, sizeof(nb->nodeId));
	istrcpy(nb->outductName, outductName, sizeof(nb->outductName));
	nb->vduct = vduct;

	pthread_mutex_lock(&NeighborsMutex);
	nb->next = Neighbors;
	Neighbors = nb;
	pthread_mutex_unlock(&NeighborsMutex);

	if (pthread_begin(&nb->sender, NULL, senderThread, nb))
	{
		putSysErrmsg("tcpclv4 can't start sender thread", outductName);
		return -1;
	}

	nb->hasSender = 1;
	return 0;
}

/*
 * Scan egress plans for tcpclv4 outducts and make sure each has a
 * sender.
 */

static int scanPlans(void)
{
	Sdr	     sdr = getIonsdr();
	PsmPartition wm = getIonwm();
	BpVdb	    *vdb = getBpVdb();
	ClProtocol   clp;
	SdrObject    protocolElt;
	SdrObject    protocolObj;
	PsmAddress   vplanElt;
	VPlan	    *vplan;
	SdrObject    planObj;
	OBJ_POINTER(BpPlan, plan);
	SdrObject ductElt;
	SdrObject outductElt;
	OBJ_POINTER(Outduct, outduct);
	char	   outductName[MAX_CL_DUCT_NAME_LEN + 1];
	VOutduct  *vduct;
	PsmAddress vductElt;
	int	   result = 0;

	CHKERR(sdr_begin_xn(sdr));
	fetchProtocol("tcpclv4", &clp, &protocolElt);
	if (protocolElt == 0)
	{
		sdr_exit_xn(sdr);
		return 0; /* No tcpclv4 protocol configured yet. */
	}

	protocolObj = sdr_list_data(sdr, protocolElt);
	for (vplanElt = sm_list_first(wm, vdb->plans); vplanElt;
			vplanElt = sm_list_next(wm, vplanElt))
	{
		vplan = (VPlan *) psp(wm, sm_list_data(wm, vplanElt));
		if (!tcpclv4NodeIdIsSet(vplan->neighborEid))
		{
			continue; /* A plan with no neighbour to name. */
		}

		planObj = sdr_list_data(sdr, vplan->planElt);
		GET_OBJ_POINTER(sdr, BpPlan, plan, planObj);
		for (ductElt = sdr_list_first(sdr, plan->ducts); ductElt;
				ductElt = sdr_list_next(sdr, ductElt))
		{
			outductElt = sdr_list_data(sdr, ductElt);
			GET_OBJ_POINTER(sdr, Outduct, outduct,
					sdr_list_data(sdr, outductElt));
			if (outduct->protocol != protocolObj ||
					outduct->name[0] == '#')
			{
				continue; /* Not a plannable tcpclv4 duct. */
			}

			istrcpy(outductName, outduct->name, sizeof(outductName));
			findOutduct("tcpclv4", outductName, &vduct, &vductElt);
			if (vductElt == 0)
			{
				continue;
			}

			if (ensureNeighbor(vplan->neighborEid, outductName,
					    vduct) < 0)
			{
				result = -1;
				break;
			}
		}

		if (result < 0)
		{
			break;
		}
	}

	sdr_exit_xn(sdr);
	return result;
}

#if defined(ION_LWT)
int tcpclv4(saddr a1, saddr a2, saddr a3, saddr a4, saddr a5, saddr a6,
		saddr a7, saddr a8, saddr a9, saddr a10)
{
	char *ductName = (char *) a1;
	int   largc = 2;
	char *largv[2];

	largv[0] = "tcpclv4";
	largv[1] = ductName;
#else
int main(int argc, char *argv[])
{
	char  *ductName = (argc > 1 ? argv[argc - 1] : NULL);
	int    largc = argc;
	char **largv = argv;
#endif
	VInduct		  *vduct;
	PsmAddress	   vductElt;
	Tcpclv4Config	   cfg;
	Tcpclv4Receiver	   rx;
	Tcpclv4Transmitter tx;
	char		   hostName[TCPCLV4_MAX_HOST_LEN];
	Tcpclv4Neighbor	  *nb;

	if (ductName == NULL)
	{
		PUTS("Usage: tcpclv4 -c cert -k key [-n | -R crlfile] "
		     "[-B policy] [-C cafile] [-E policy] [-G name] "
		     "[-K keepalive] [-L sessions] [-M transfermru[:window]] "
		     "[-P priority] [-S segmentmru] [-T policy] "
		     "[-W count[:bytes]] [-X bytes] [-r bytes] [-t idlesec] "
		     "[-w bytes] host[:port]");
		return 0;
	}

	if (parseTcpclv4Args(largc, largv, &cfg) < 0)
	{
		putErrmsg("tcpclv4: invalid arguments.", NULL);
		return -1;
	}

	if (parseTcpclv4DuctName(ductName, hostName, &cfg.port) < 0)
	{
		putErrmsg("tcpclv4: invalid duct name.", ductName);
		return -1;
	}

	istrcpy(cfg.host, hostName, sizeof(cfg.host));

	if (bpAttach() < 0)
	{
		putErrmsg("tcpclv4 can't attach to BP.", NULL);
		return -1;
	}

	findInduct("tcpclv4", ductName, &vduct, &vductElt);
	if (vductElt == 0)
	{
		putErrmsg("No such tcpclv4 duct.", ductName);
		return -1;
	}

	if (vduct->cliPid != ERROR && vduct->cliPid != sm_TaskIdSelf())
	{
		putErrmsg("CLI task is already started for this duct.",
				itoa(vduct->cliPid));
		return -1;
	}

	resolveTransferMru(&cfg);
	checkAcqHeapMax(cfg.acqWindow);
	checkWorkingMemory(&cfg);

	RxInduct = vduct;
	rx.open = rxOpen;
	rx.begin = rxBegin;
	rx.append = rxAppend;
	rx.end = rxEnd;
	rx.cancel = rxCancel;
	rx.close = rxClose;
	rx.user = vduct;

	tx.open = txOpen;
	tx.read = txRead;
	tx.close = txClose;
	tx.done = txDone;
	tx.user = NULL;

	Engine = tcpclv4EngineStart(&cfg, &rx, &tx);
	if (Engine == NULL)
	{
		putErrmsg("tcpclv4: can't start TCPCLv4 engine.", NULL);
		return -1;
	}

	ionNoteMainThread("tcpclv4");
	isignal(SIGTERM, interruptThread);
	isignal(SIGPIPE, itcp_handleConnectionLoss);
	Running = 1;

	{
		char txt[1024];
		char cc[TCPCLV4_CC_NAME_LEN + 32] = "";

		if (cfg.congestion[0] != '\0')
		{
			isprintf(cc, sizeof(cc), "; congestion control: %s",
					cfg.congestion);
		}

		isprintf(txt, sizeof(txt),
				"[i] tcpclv4 is running, duct '%s' (TLS "
				"backend: %s%s).",
				ductName, tcpclv4TlsBackend(), cc);
		writeMemo(txt);
	}

	/*
	 * Discover tcpclv4 outducts and keep discovering them (plans may
	 * be added after start-up), spawning a sender per neighbour.
	 */

	while (Running)
	{
		if (scanPlans() < 0)
		{
			ionKillMainThread("tcpclv4");
			break;
		}

		snooze(2);
	}

	/* Shut down: stop the senders, then the engine. */

	Running = 0;
	pthread_mutex_lock(&NeighborsMutex);
	for (nb = Neighbors; nb != NULL; nb = nb->next)
	{
		if (nb->vduct->semaphore != SM_SEM_NONE)
		{
			sm_SemEnd(nb->vduct->semaphore);
		}
	}

	pthread_mutex_unlock(&NeighborsMutex);

	/*
	 * A sender may be dialling a peer that does not answer, or
	 * waiting for a session that is coming up.  SIGTERM's handler
	 * only notes the stop, which is under way.
	 */

	tcpclv4EngineReleaseSenders(Engine, SIGTERM);
	for (nb = Neighbors; nb != NULL; nb = nb->next)
	{
		if (nb->hasSender)
		{
			pthread_join(nb->sender, NULL);
			nb->hasSender = 0;
		}
	}

	pauseReceivers(); /* Unblock any stalled acquisition. */
	tcpclv4EngineStop(Engine);

	while (Neighbors != NULL)
	{
		nb = Neighbors;
		Neighbors = nb->next;
		MRELEASE(nb);
	}

	writeErrmsgMemos();
	writeMemo("[i] tcpclv4 duct has ended.");
	ionDetach();
	return 0;
}
