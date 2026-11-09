/*
	bibeclo.c:	BP BIBE-based convergence-layer output
			daemon, for use with BPv7.

	Author:		Scott Burleigh, JPL

	Copyright (c) 2020, California Institute of Technology.
	ALL RIGHTS RESERVED.  U.S. Government Sponsorship
	acknowledged.

									*/
#include "bpP.h"
#include "bibeP.h"
#include "cbr.h"

#ifndef	BIBE_SIGNAL_TIME_MARGIN
#define	BIBE_SIGNAL_TIME_MARGIN	10
#endif

typedef struct
{
	char		sourceEid[SDRSTRING_BUFSZ];
	char		peerEid[SDRSTRING_BUFSZ];
	SdrObject	bclaAddr;
	BpSAP		sap;
	ReqAttendant	attendant;
	int		running;
} SignalThreadParms;

static sm_SemId		bibecloSemaphore(sm_SemId *semid)
{
	static sm_SemId	semaphore = SM_SEM_NONE;

	if (semid)
	{
		semaphore = *semid;
	}

	return semaphore;
}

static BpSAP	_bpduSap(BpSAP *newSap)
{
	void	*value;
	BpSAP	sap;

	if (newSap)			/*	Add task variable.	*/
	{
		value = (void *) (*newSap);
		sap = (BpSAP) sm_TaskVar(&value);
	}
	else				/*	Retrieve task variable.	*/
	{
		sap = (BpSAP) sm_TaskVar(NULL);
	}

	return sap;
}

static BpSAP	_signalSap(BpSAP *newSap)
{
	void	*value;
	BpSAP	sap;

	if (newSap)			/*	Add task variable.	*/
	{
		value = (void *) (*newSap);
		sap = (BpSAP) sm_TaskVar(&value);
	}
	else				/*	Retrieve task variable.	*/
	{
		sap = (BpSAP) sm_TaskVar(NULL);
	}

	return sap;
}

static ReqAttendant	*_bpduAttendant(ReqAttendant *newAttendant)
{
	static ReqAttendant	*attendant = NULL;

	if (newAttendant)
	{
		attendant = newAttendant;
	}

	return attendant;
}

static ReqAttendant	*_signalAttendant(ReqAttendant *newAttendant)
{
	static ReqAttendant	*attendant = NULL;

	if (newAttendant)
	{
		attendant = newAttendant;
	}

	return attendant;
}

static void	shutDownClo(void)
{
	sm_SemEnd(bibecloSemaphore(NULL));
}

static void	handleQuit(int signum)
{
	/* Tell the compiler that we are not using 'signum' */
	(void)signum;

	isignal(SIGTERM, handleQuit);
	bp_interrupt(_bpduSap(NULL));
	bp_interrupt(_signalSap(NULL));
	ionPauseAttendant(_bpduAttendant(NULL));
	ionPauseAttendant(_signalAttendant(NULL));
	shutDownClo();
}

/*	*	Bundle retransmission thread functions	*	*	*/

static void	*retransmitBundles(void *parm)
{
	/*	Main loop for retransmission of bpdus per CT.		*/

	Sdr			sdr = getIonsdr();
	SignalThreadParms	*stp = (SignalThreadParms *) parm;
	time_t			currentTime;	/*	In seconds.	*/
	Bcla			bcla;
	SdrObject		elt;
	SdrObject		nextElt;
	SdrObject		bpduObj;
	Bpdu			bpdu;

	snooze(1);	/*	Let main thread become interruptible.	*/

	/*	Can now start bpdu retransmission cycle.		*/

	while (stp->running)
	{
		currentTime = getCtime();
		sdr_read(sdr, (char *) &bcla, stp->bclaAddr, sizeof(Bcla));
		oK(sdr_begin_xn(sdr));
		for (elt = sdr_list_first(sdr, bcla.bpdus); elt; elt = nextElt)
		{
			nextElt = sdr_list_next(sdr, elt);
			bpduObj = sdr_list_data(sdr, elt);
			sdr_stage(sdr, (char *) &bpdu, bpduObj, sizeof(Bpdu));
			if (bpdu.deadline > currentTime)
			{
				break;	/*	No more to retransmit.	*/
			}

			/*	No timely custody acknowledgment, so
			 *	custodial BIBE has failed.		*/

			if ((getBpVdb())->watching & WATCH_timeout)
			{
				iwatch('$');
			}

			sdr_list_delete(sdr, elt, NULL, NULL);
			sdr_free(sdr, bpduObj);
			if (bpHandleXmitFailure(bpdu.bundleZco) < 0)
			{
				putErrmsg("Can't handle xmit failure.", NULL);
				sdr_cancel_xn(sdr);
				shutDownClo();
				stp->running = 0;
				return NULL;
			}
		}

		if (sdr_end_xn(sdr) < 0)
		{
			putErrmsg("Failed reviewing bundles in bcla.", NULL);
			shutDownClo();
			stp->running = 0;
			return NULL;
		}

		snooze(1);
	}

	writeErrmsgMemos();
	writeMemo("[i] bibeclo bpdu retransmission thread has ended.");
	return NULL;
}

/*	*	Signal transmission thread functions	*	*	*/

static int	sendSignal(SignalThreadParms *stp, int disposition)
{
	Sdr		sdr = getIonsdr();
	BpAncillaryData	ancillaryData;
	Bcla		bcla;
	CtSignal	*signal;
	int		sequenceCount;
	int		buflen;
	unsigned char	*buffer;
	unsigned char	*cursor;
	uvast		uvtemp;
	SdrObject	elt;
	SdrObject	sequenceAddr;
	CtSequence	sequence;
	int		msglen;
	SdrObject	msg;
	SdrObject	payloadZco;
	uvast		ttl;	/*	In milliseconds.		*/

	memset((char *) &ancillaryData, 0, sizeof(BpAncillaryData));
	ancillaryData.flags = BP_PROTOCOL_ANY;
	oK(sdr_begin_xn(sdr));
	sdr_stage(sdr, (char *) &bcla, stp->bclaAddr, sizeof(Bcla));
	signal = bcla.signals + disposition;
	sequenceCount = sdr_list_length(sdr, signal->sequences);
	if (sequenceCount == 0)
	{
		sdr_exit_xn(sdr);
		return 0;
	}

	buflen = 1		/*	Admin record array open		*/
		+ 1		/*	Admin record type code		*/
		+ 1		/*	Signal array open		*/
		+ 1		/*	Disposition code		*/
		+ 9		/*	Scope report array open		*/
		+ (19 * sequenceCount);	/*	Sequences		*/
	buffer = MTAKE(buflen);
	if (buffer == NULL)
	{
		sdr_exit_xn(sdr);
		putErrmsg("Can't allocate memory for custody signal.", NULL);
		return -1;
	}

	cursor = buffer;

	/*	Serialize admin record.					*/

	uvtemp = 2;
	oK(cbor_encode_array_open(uvtemp, &cursor));
	uvtemp = BP_BIBE_SIGNAL;
	oK(cbor_encode_integer(uvtemp, &cursor));

	/*	Serialize BIBE custody signal.				*/

	uvtemp = 2;
	oK(cbor_encode_array_open(uvtemp, &cursor));
	uvtemp = disposition;
	oK(cbor_encode_integer(uvtemp, &cursor));

	/*	Serialize disposition scope report.			*/

	uvtemp = sdr_list_length(sdr, signal->sequences);
	oK(cbor_encode_array_open(uvtemp, &cursor));
	while ((elt = sdr_list_first(sdr, signal->sequences)))
	{
		sequenceAddr = sdr_list_data(sdr, elt);
		sdr_read(sdr, (char *) &sequence, sequenceAddr,
				sizeof(CtSequence));
		uvtemp = 2;
		oK(cbor_encode_array_open(uvtemp, &cursor));
		uvtemp = sequence.firstXmitId;
		oK(cbor_encode_integer(uvtemp, &cursor));
		uvtemp = (sequence.lastXmitId - sequence.firstXmitId) + 1;
		oK(cbor_encode_integer(uvtemp, &cursor));
		sdr_free(sdr, sequenceAddr);
		sdr_list_delete(sdr, elt, NULL, NULL);
	}

	/*	Record the custody signal as an application data unit.	*/

	msglen = cursor - buffer;
	msg = sdr_malloc(sdr, msglen);
	if (msg == 0)
	{
		putErrmsg("Can't allocate heap for custody signal.", NULL);
		MRELEASE(buffer);
		return -1;
	}

	sdr_write(sdr, msg, (char *) buffer, msglen);
	MRELEASE(buffer);

	/*	Reset the signal for future BPDU reception.		*/

	signal->deadline = (time_t) MAX_TIME;
	sdr_write(sdr, stp->bclaAddr, (char *) &bcla, sizeof(Bcla));
	if (sdr_end_xn(sdr) < 0)
	{
		putErrmsg("Can't write custody signal to heap.", NULL);
		return -1;
	}

	/*	Send the custody signal in a bundle.			*/

	payloadZco = ionCreateZco(ZcoSdrSource, msg, 0, msglen,
			bcla.classOfService, 0, ZcoOutbound,
			&(stp->attendant));
	if (payloadZco == 0 || payloadZco == (SdrObject) ERROR)
	{
		putErrmsg("Can't create ZCO for custody signal.", NULL);
		return -1;
	}

	/*	Note that ttl must be converted to milliseconds for
	 *	BP processing.						*/

	ttl = (bcla.fwdLatency + BIBE_SIGNAL_TIME_MARGIN) * 1000;
	if (bpSend(&(stp->sap->endpointMetaEid), stp->peerEid, NULL,
			ttl, bcla.classOfService, NoCustodyRequested,
			0, 0, &ancillaryData, payloadZco, NULL,
			BP_BIBE_SIGNAL) < 1)
	{
		putErrmsg("Can't send custody signal.", NULL);
		return -1;
	}

	return 0;
}

static void	*sendSignals(void *parm)
{
	/*	Main loop for transmission of BIBE CT signals.		*/

	Sdr			sdr = getIonsdr();
	SignalThreadParms	*stp = (SignalThreadParms *) parm;
	Bcla			bcla;
	int			i;
	time_t			arrivalTime;

	snooze(1);	/*	Let main thread become interruptible.	*/

	/*	Can now start sending custody signals.			*/

	if (bp_open_source(stp->sourceEid, &(stp->sap), 0) < 0)
	{
		putErrmsg("Can't open source SAP.", NULL);
		shutDownClo();
		stp->running = 0;
		return NULL;
	}

	_signalSap(&(stp->sap));
	if (ionStartAttendant(&(stp->attendant)))
	{
		bp_close(stp->sap);
		putErrmsg("Can't start attendant.", NULL);
		shutDownClo();
		stp->running = 0;
		return NULL;
	}

	_signalAttendant(&(stp->attendant));
	while (stp->running)
	{
		arrivalTime = getCtime();
		sdr_read(sdr, (char *) &bcla, stp->bclaAddr, sizeof(Bcla));
		arrivalTime += (bcla.fwdLatency + BIBE_SIGNAL_TIME_MARGIN);
		for (i = 0; i < CT_DISPOSITIONS; i++)
		{
			if (bcla.signals[i].sequences == 0)
			{
				continue;
			}

			if (bcla.signals[i].deadline <= arrivalTime)
			{
				if (sendSignal(stp, i) < 0)
				{
					bp_close(stp->sap);
					ionStopAttendant(&(stp->attendant));
					shutDownClo();
					stp->running = 0;
					return NULL;
				}
			}
		}

		microsnooze(1000000);
	}

	bp_close(stp->sap);
	ionStopAttendant (&(stp->attendant));
	writeErrmsgMemos();
	writeMemo("[i] bibeclo signal xmit thread has ended.");
	return NULL;
}

/*	*	*	Main thread functions	*	*	*	*/

#if defined (VXWORKS) || defined (RTEMS) || defined (bionic)
int	bibeclo(saddr a1, saddr a2, saddr a3, saddr a4, saddr a5,
		saddr a6, saddr a7, saddr a8, saddr a9, saddr a10)
{
	char			*peerEid = (char *) a1;
#else
int	main(int argc, char *argv[])
{
	char			*peerEid = argc > 1 ? argv[1] : NULL;
#endif
	VOutduct		*vduct;
	PsmAddress		vductElt;
	Outduct			outduct;
	SdrObject		bclaAddr;
	SdrObject		bclaElt;
	Bcla			bcla;
	char			reportToBuffer[SDRSTRING_BUFSZ];
	char			*reportToEid;
	SignalThreadParms	stp;
	Sdr			sdr;
	int			ttl;
	BpSAP			sap;
	ReqAttendant		bpduAttendant;
	unsigned char		*buffer;
	pthread_t		retransmissionThread;
	pthread_t		signalThread;
	SdrObject		bundleZco;
	vast			bundleZcoLength;
	SdrObject		bpduZco;
	BpAncillaryData		ancillaryData;
	int			ctRequested;
	unsigned char		*cursor;
	uvast			uvtemp;
	time_t			deadline = 0;
	int			hdrlen;
	SdrObject		bpduObj;
	Bpdu			bpdu;
	SdrObject		elt;

	if (peerEid == NULL)
	{
		PUTS("Usage: bibeclo <peer node's ID>");
		return 0;
	}

	istrcpy(stp.peerEid, peerEid, SDRSTRING_BUFSZ);
	if (bpAttach() < 0)
	{
		putErrmsg("bibeclo can't attach to BP.", NULL);
		return -1;
	}

	findOutduct("bibe", peerEid, &vduct, &vductElt);
	if (vductElt == 0)
	{
		writeMemoNote("[?] No such bibe outduct", peerEid);
		return -1;
	}

	if (vduct->cloPid != ERROR && vduct->cloPid != sm_TaskIdSelf())
	{
		writeMemoNote("[?] CLO task is already started for this duct",
				itoa(vduct->cloPid));
		return -1;
	}

	/*	Wait for the bcla, which bibeadmin may still be adding,
	 *	until the outduct is stopped.				*/

	bibeFind(peerEid, &bclaAddr, &bclaElt);
	if (bclaElt == 0)
	{
		writeMemoNote("[i] bibeclo is waiting for bcla", peerEid);
		do
		{
			if (sm_SemEnded(vduct->semaphore))
			{
				writeMemoNote("[i] bibeclo stopped with no bcla",
						peerEid);
				ionDetach();
				return 0;
			}

			snooze(1);
			bibeFind(peerEid, &bclaAddr, &bclaElt);
		} while (bclaElt == 0);
	}

	stp.bclaAddr = bclaAddr;

	/*	Command-line argument is now validated.			*/

	sdr = getIonsdr();
	CHKZERO(sdr_begin_xn(sdr));
	sdr_read(sdr, (char *) &bcla, bclaAddr, sizeof(Bcla));
	sdr_string_read(sdr, stp.sourceEid, bcla.source);
	reportToEid = NULL;
	if (bcla.reportTo)
	{
		sdr_string_read(sdr, reportToBuffer, bcla.reportTo);
		if (strlen(reportToBuffer) > 0)
		{
			reportToEid = reportToBuffer;
		}
	}

	sdr_read(sdr, (char *) &outduct, sdr_list_data(sdr, vduct->outductElt),
			sizeof(Outduct));
	sdr_exit_xn(sdr);

	/*	The properties of the encapsulating bundle are taken
	 *	from the bcla as configured by bibeadmin.  The
	 *	BP_CT_REQUESTED flag controls the construction of the
	 *	BPDU header, and it is switched off in the ancillary
	 *	data that is to be inserted into the BPDU after it
	 *	has been interrogated for this purpose.
	 *
	 *	BIBE custody is only active when custody mode is set
	 *	to BP_CUSTODY_BIBE; if Orange Book custody is active,
	 *	BIBE should not use custody signaling (CTEB handles it).*/

	if (cbr_getCustodyMode(sdr) == BP_CUSTODY_BIBE)
	{
		ctRequested = ((bcla.ancillaryData.flags & BP_CT_REQUESTED) > 0);
	}
	else
	{
		ctRequested = 0;	/*	BIBE custody disabled.	*/
	}
	bcla.ancillaryData.flags &= (BP_MINIMUM_LATENCY | BP_PROTOCOL_ANY);
	ttl = bcla.fwdLatency + bcla.rtnLatency;	/*	seconds	*/
	if (bcla.lifespan > ttl)
	{
		ttl = bcla.lifespan;
	}

	if (bp_open_source(stp.sourceEid, &sap, 0) < 0)
	{
		putErrmsg("Can't open source SAP.", stp.sourceEid);
		shutDownClo();
		return -1;
	}

	_bpduSap(&sap);
	if (ionStartAttendant(&bpduAttendant))
	{
		bp_close(sap);
		putErrmsg("Can't start bpdu attendant.", NULL);
		shutDownClo();
		return -1;
	}

	_bpduAttendant(&bpduAttendant);

	/*	Set up signal handling.  SIGTERM is shutdown signal.	*/

	oK(bibecloSemaphore(&(vduct->semaphore)));
	isignal(SIGTERM, handleQuit);

	/*	Allocate buffer for admin record header.		*/

	buffer = (unsigned char *) MTAKE(1	/*	Array (2) open	*/
					+ 9	/*	Admin rec type	*/
					+ 1	/*	Array (3) open	*/
					+ 9	/*	Xmit ID		*/
					+ 9);	/*	Deadline	*/
	if (buffer == NULL)
	{
		bp_close(sap);
		ionStopAttendant(&bpduAttendant);
		putErrmsg("Can't create buffer for CLO; stopping.", NULL);
		return -1;
	}

	stp.running = 1;

	/*	Start bundle retransmission thread.			*/

	if (pthread_begin(&retransmissionThread, NULL, retransmitBundles, &stp))
	{
		bp_close(sap);
		ionStopAttendant(&bpduAttendant);
		putSysErrmsg("Can't start bundle retransmission thread.", NULL);
		MRELEASE(buffer);
		return -1;
	}

	/*	Start custody signal transmission thread.		*/

	if (pthread_begin(&signalThread, NULL, sendSignals, &stp))
	{
		stp.running = 0;
		snooze(1);
		pthread_join(retransmissionThread, NULL);
		bp_close(sap);
		ionStopAttendant(&bpduAttendant);
		putSysErrmsg("Can't start signal transmission thread.", NULL);
		MRELEASE(buffer);
		return -1;
	}

	/*	Can now begin transmitting to remote duct.		*/

	writeMemoNote("[i] bibeclo is now transmitting to", peerEid);
	while (!(sm_SemEnded(vduct->semaphore)))
	{
		if (bpDequeue(vduct, &bundleZco, &ancillaryData, -1) < 0)
		{
			putErrmsg("Can't dequeue bundle.", NULL);
			shutDownClo();
			break;
		}

		if (bundleZco == 0)	 /*	Outduct closed.		*/
		{
			writeMemo("[i] bibeclo outduct closed.");
			sm_SemEnd(bibecloSemaphore(NULL));/*	Stop.	*/
			continue;
		}

		if (bundleZco == 1)	/*	Got a corrupt bundle.	*/
		{
			continue;	/*	Get next bundle.	*/
		}

		/*	The BPDU (an administrative record whose
		 *	content is a BPDU message, comprising a header
		 *	followed by the serialized outbound bundle;
		 *	the payload of the encapsulating bundle) will
		 *	be formed by prepending an administrative
		 *	record header and BPDU message header to a
		 *	copy of the outbound bundle.			*/

		bundleZcoLength = zco_length(sdr, bundleZco);
		CHKZERO(sdr_begin_xn(sdr));
		zco_bond(sdr, bundleZco);
		bpduZco = zco_clone(sdr, bundleZco, 0, bundleZcoLength);
		if (sdr_end_xn(sdr))
		{
			putErrmsg("Can't clone source bundle; CLO stopping.",
					NULL);
			shutDownClo();
			continue;
		}

		/*	Serialize the admin record, an array of 2
		 *	elements.					*/

		cursor = buffer;
		uvtemp = 2;
		oK(cbor_encode_array_open(uvtemp, &cursor));

		/*	First element of array is admin record type.	*/

		uvtemp = BP_BIBE_PDU;
		oK(cbor_encode_integer(uvtemp, &cursor));

		/*	Next element of array is admin record content.
		 *	For a BPDU, admin record content is an array
		 *	of 3 elements.					*/

		uvtemp = 3;
		oK(cbor_encode_array_open(uvtemp, &cursor));

		/*	First two elements of content array are xmit
		 *	count and deadline.				*/

		if (ctRequested)
		{
			bcla.count += 1;
			uvtemp = bcla.count;
			oK(cbor_encode_integer(uvtemp, &cursor));
			deadline = getCtime();
			deadline += (bcla.fwdLatency + bcla.rtnLatency + 2);
			uvtemp = deadline;
			oK(cbor_encode_integer(uvtemp, &cursor));
		}
		else
		{
			uvtemp = 0;
			oK(cbor_encode_integer(uvtemp, &cursor));
			uvtemp = 0;
			oK(cbor_encode_integer(uvtemp, &cursor));
		}

		/*	Last element of content array is the
		 *	encapsulated bundle, represented as a byte
		 *	string.						*/

		uvtemp = bundleZcoLength;
		oK(cbor_encode_byte_string(NULL, uvtemp, &cursor));
		hdrlen = cursor - buffer;
		CHKZERO(sdr_begin_xn(sdr));
		zco_prepend_header(sdr, bpduZco, (char *) buffer, hdrlen);
		if (sdr_end_xn(sdr))
		{
			putErrmsg("Can't prepend header; CLO stopping.", NULL);
			shutDownClo();
			continue;
		}

		/*	Send bundle whose payload is the ZCO
		 *	comprising the admin record header, the BPDU
		 *	message header, and the encapsulated bundle.
		 *
		 *	Note that ttl must be converted from seconds
		 *	to milliseconds for BP processing.		*/

		switch (bpSend(&(sap->endpointMetaEid),
				peerEid, reportToEid, ttl * 1000,
				bcla.classOfService, NoCustodyRequested,
				bcla.bsrFlags, 0, &bcla.ancillaryData,
				bpduZco, NULL, BP_BIBE_PDU))
		{
		case -1:	/*	System error.			*/
			putErrmsg("Can't send encapsulating bundle.", NULL);
			shutDownClo();
			continue;

		case 0:		/*	Malformed request.		*/
			writeMemo("[?] Encapsulating bundle not sent.");
			CHKZERO(sdr_begin_xn(sdr));
			zco_destroy(sdr, bpduZco);
			if (sdr_end_xn(sdr))
			{
				putErrmsg("Can't recover; CLO stopping.", NULL);
				shutDownClo();
				continue;
			}

			if (bpHandleXmitFailure(bundleZco) < 0)
			{
				putErrmsg("Can't handle xmit failure.", NULL);
				shutDownClo();
				continue;
			}

			break;

		default:
			CHKZERO(sdr_begin_xn(sdr));
			if (ctRequested)
			{
				/*	Must record bundle's xmitId &
				 *	deadline to enable custodial
				 *	re-forwarding.
				 *
				 *	First update xmit ID count.	*/

				sdr_stage(sdr, (char *) &bcla, bclaAddr, 0);
				sdr_write(sdr, bclaAddr, (char *) &bcla,
						sizeof(Bcla));

				/*	Now record CT stuff in Bpdu.	*/

				bpduObj = sdr_malloc(sdr, sizeof(Bpdu));
				if (bpduObj == 0
				|| (elt = sdr_list_insert_last(sdr,
						bcla.bpdus, bpduObj)) == 0)
				{
					putErrmsg("Can't track BPDU.", NULL);
					sdr_cancel_xn(sdr);
					shutDownClo();
					continue;
				}

				bpdu.xmitId = bcla.count;
				bpdu.deadline = deadline;
				bpdu.bundleZco = bundleZco;
				sdr_write(sdr, bpduObj, (char *) &bpdu,
						sizeof(Bpdu));
			}
			else	/*	Best effort, no CT.		*/
			{
				if (bpHandleXmitSuccess(bundleZco) < 0)
				{
					putErrmsg("Can't handle xmit success.",
							NULL);
					shutDownClo();
					continue;
				}
			}

			if (sdr_end_xn(sdr))
			{
				putErrmsg("Can't release ZCO; CLO stopping.",
						NULL);
				shutDownClo();
				continue;
			}
		}

		/*	Make sure other tasks have a chance to run.	*/

		sm_TaskYield();
	}

	writeErrmsgMemos();
	writeMemo("[i] bibeclo duct has ended.");
	MRELEASE(buffer);
	stp.running = 0;
	snooze(1);	/*	Wait for retransmission thread to stop.	*/
	pthread_join(retransmissionThread, NULL);
	bp_close(sap);
	ionStopAttendant(&bpduAttendant);
	bp_interrupt(_signalSap(NULL));
	ionPauseAttendant(_signalAttendant(NULL));
	pthread_join(signalThread, NULL);
	ionDetach();
	return 0;
}
