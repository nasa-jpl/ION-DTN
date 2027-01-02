// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4-unit-msg: round-trip unit tests for the TCPCLv4 codec.
 *                   Built by `make buildcheck` (--enable-tcpclv4).
 */

#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "tcpclv4msg.h"

static uint8_t buf[512];

static void testContact(void)
{
	struct Tcpclv4Contact in;
	struct Tcpclv4Contact out;
	size_t		      n;
	size_t		      consumed;

	memset(&in, 0, sizeof(in));
	in.version = TMSG_VERSION;
	in.flags = TMSG_CONTACT_CAN_TLS;

	assert(tcpclv4MsgEncodeContact(buf, sizeof(buf), &in, &n));
	assert(n == TMSG_CONTACT_LEN);
	assert(memcmp(buf, TMSG_MAGIC, TMSG_MAGIC_LEN) == 0);
	assert(tcpclv4MsgDecodeContact(buf, n, &out, &consumed) ==
			TCPCLV4_DECODE_OK);
	assert(consumed == n);
	assert(out.version == TMSG_VERSION);
	assert(out.flags == TMSG_CONTACT_CAN_TLS);

	/* A truncated header must report "need more". */
	assert(tcpclv4MsgDecodeContact(buf, n - 1, &out, &consumed) ==
			TCPCLV4_DECODE_NEED_MORE);

	/*
	 * ...but a wrong magic string is a hard error, which RFC 9174 4.3
	 * answers by closing the connection.
	 */
	buf[1] = 'X';
	assert(tcpclv4MsgDecodeContact(buf, n, &out, &consumed) ==
			TCPCLV4_DECODE_MALFORMED);
	buf[1] = 't';
}

static void testSessInit(void)
{
	const char	      *nodeId = "ipn:1.0";
	struct Tcpclv4SessInit in;
	struct Tcpclv4SessInit out;
	uint8_t		       type;
	size_t		       n;
	size_t		       consumed;

	memset(&in, 0, sizeof(in));
	in.keepalive = 30;
	in.segmentMru = 65536;
	in.transferMru = 1000000;
	in.nodeId = (const uint8_t *) nodeId;
	in.nodeIdLen = (uint16_t) strlen(nodeId);

	assert(tcpclv4MsgEncodeSessInit(buf, sizeof(buf), &in, &n));
	assert(n > 0);
	assert(tcpclv4MsgType(buf, n, &type) && type == TMSG_SESS_INIT);

	/*
	 * Fixed part is 1 + 2 + 8 + 8 + 2 octets, then the node ID and the
	 * 4-octet extension list length.
	 */
	assert(n == 21 + strlen(nodeId) + 4);

	assert(tcpclv4MsgDecodeSessInit(buf, n, &out, &consumed) ==
			TCPCLV4_DECODE_OK);
	assert(consumed == n);
	assert(out.keepalive == 30);
	assert(out.segmentMru == 65536);
	assert(out.transferMru == 1000000);
	assert(out.nodeIdLen == in.nodeIdLen);
	assert(memcmp(out.nodeId, nodeId, out.nodeIdLen) == 0);
	assert(out.sessExtLen == 0);

	/* A truncated buffer must report "need more". */
	assert(tcpclv4MsgDecodeSessInit(buf, n - 1, &out, &consumed) ==
			TCPCLV4_DECODE_NEED_MORE);
}

static void testSessInitExtensions(void)
{
	/*
	 * One extension item: flags 0x01 (CRITICAL), type 0x0102, length 2,
	 * value {0xAA, 0xBB}.
	 */
	static const uint8_t ext[] = { 0x01, 0x01, 0x02, 0x00, 0x02, 0xAA, 0xBB };
	struct Tcpclv4SessInit in;
	struct Tcpclv4SessInit out;
	struct Tcpclv4ExtItem  item;
	size_t		       off = 0;
	size_t		       n;
	size_t		       consumed;

	memset(&in, 0, sizeof(in));
	in.keepalive = 15;
	in.segmentMru = 1024;
	in.transferMru = 4096;
	in.sessExt = ext;
	in.sessExtLen = sizeof(ext);

	assert(tcpclv4MsgEncodeSessInit(buf, sizeof(buf), &in, &n));
	assert(n > 0);
	assert(tcpclv4MsgDecodeSessInit(buf, n, &out, &consumed) ==
			TCPCLV4_DECODE_OK);
	assert(consumed == n);
	assert(out.nodeIdLen == 0); /* RFC 9174 4.6: no node ID. */
	assert(out.sessExtLen == sizeof(ext));

	assert(tcpclv4MsgNextExtItem(out.sessExt, out.sessExtLen, &off, &item) ==
			1);
	assert(item.flags & TMSG_EXT_CRITICAL);
	assert(item.type == 0x0102);
	assert(item.length == 2);
	assert(item.value[0] == 0xAA && item.value[1] == 0xBB);
	assert(tcpclv4MsgNextExtItem(out.sessExt, out.sessExtLen, &off, &item) ==
			0);

	/*
	 * A list whose last item overruns the declared length is a
	 * reception failure (RFC 9174 4.8).
	 */
	off = 0;
	assert(tcpclv4MsgNextExtItem(ext, sizeof(ext) - 1, &off, &item) == -1);
}

static void testXferSegment(void)
{
	struct Tcpclv4XferSegment in;
	struct Tcpclv4XferSegment out;
	uint8_t			  type;
	size_t			  n;
	size_t			  consumed;

	memset(&in, 0, sizeof(in));
	in.flags = TMSG_FLAG_START | TMSG_FLAG_END;
	in.transferId = 0x1122334455667788ULL;
	in.dataLength = 4096;

	assert(tcpclv4MsgEncodeXferSegmentHdr(buf, sizeof(buf), &in, &n));
	assert(n == 22); /* type+flags+id+extlen+datalen. */
	assert(tcpclv4MsgType(buf, n, &type) && type == TMSG_XFER_SEGMENT);
	assert(tcpclv4MsgDecodeXferSegmentHdr(buf, n, &out, &consumed) ==
			TCPCLV4_DECODE_OK);
	assert(consumed == n);
	assert(out.flags == in.flags);
	assert(out.transferId == in.transferId);
	assert(out.xferExtLen == 0);
	assert(out.dataLength == 4096);

	/*
	 * Without START the 4-octet Transfer Extension Items Length
	 * is absent (RFC 9174 5.2.2), so the header is shorter.
	 */
	in.flags = TMSG_FLAG_END;
	assert(tcpclv4MsgEncodeXferSegmentHdr(buf, sizeof(buf), &in, &n));
	assert(n == 18);
	assert(tcpclv4MsgDecodeXferSegmentHdr(buf, n, &out, &consumed) ==
			TCPCLV4_DECODE_OK);
	assert(consumed == n);
	assert(out.flags == TMSG_FLAG_END);
	assert(out.dataLength == 4096);
	assert(tcpclv4MsgDecodeXferSegmentHdr(buf, n - 1, &out, &consumed) ==
			TCPCLV4_DECODE_NEED_MORE);
}

static void testXferAck(void)
{
	struct Tcpclv4XferAck in;
	struct Tcpclv4XferAck out;
	size_t		      n;
	size_t		      consumed;

	memset(&in, 0, sizeof(in));
	in.flags = TMSG_FLAG_END;
	in.transferId = 7;
	in.ackLength = 1800;

	assert(tcpclv4MsgEncodeXferAck(buf, sizeof(buf), &in, &n));
	assert(n == 18);
	assert(tcpclv4MsgDecodeXferAck(buf, n, &out, &consumed) ==
			TCPCLV4_DECODE_OK);
	assert(consumed == n);
	assert(out.flags == TMSG_FLAG_END);
	assert(out.transferId == 7);
	assert(out.ackLength == 1800);
	assert(tcpclv4MsgDecodeXferAck(buf, n - 1, &out, &consumed) ==
			TCPCLV4_DECODE_NEED_MORE);
}

static void testXferRefuse(void)
{
	struct Tcpclv4XferRefuse in;
	struct Tcpclv4XferRefuse out;
	size_t			 n;
	size_t			 consumed;

	memset(&in, 0, sizeof(in));
	in.reason = TMSG_REFUSE_NO_RESOURCES;
	in.transferId = 42;

	assert(tcpclv4MsgEncodeXferRefuse(buf, sizeof(buf), &in, &n));
	assert(n == 10);
	assert(tcpclv4MsgDecodeXferRefuse(buf, n, &out, &consumed) ==
			TCPCLV4_DECODE_OK);
	assert(consumed == n);
	assert(out.reason == TMSG_REFUSE_NO_RESOURCES);
	assert(out.transferId == 42);
	assert(tcpclv4MsgDecodeXferRefuse(buf, n - 1, &out, &consumed) ==
			TCPCLV4_DECODE_NEED_MORE);
}

static void testKeepalive(void)
{
	uint8_t type;
	size_t	n;

	assert(tcpclv4MsgEncodeKeepalive(buf, sizeof(buf), &n));
	assert(n == 1);
	assert(tcpclv4MsgType(buf, n, &type) && type == TMSG_KEEPALIVE);
	assert(!tcpclv4MsgType(buf, 0, &type));
}

static void testSessTerm(void)
{
	struct Tcpclv4SessTerm in;
	struct Tcpclv4SessTerm out;
	size_t		       n;
	size_t		       consumed;

	memset(&in, 0, sizeof(in));
	in.flags = TMSG_TERM_FLAG_REPLY;
	in.reason = TMSG_TERM_IDLE_TIMEOUT;

	assert(tcpclv4MsgEncodeSessTerm(buf, sizeof(buf), &in, &n));
	assert(n == 3);
	assert(tcpclv4MsgDecodeSessTerm(buf, n, &out, &consumed) ==
			TCPCLV4_DECODE_OK);
	assert(consumed == n);
	assert(out.flags == TMSG_TERM_FLAG_REPLY);
	assert(out.reason == TMSG_TERM_IDLE_TIMEOUT);
	assert(tcpclv4MsgDecodeSessTerm(buf, n - 1, &out, &consumed) ==
			TCPCLV4_DECODE_NEED_MORE);
}

static void testMsgReject(void)
{
	struct Tcpclv4MsgReject in;
	struct Tcpclv4MsgReject out;
	size_t			n;
	size_t			consumed;

	memset(&in, 0, sizeof(in));
	in.reason = TMSG_REJECT_TYPE_UNKNOWN;
	in.rejectedType = 0x7F;

	assert(tcpclv4MsgEncodeMsgReject(buf, sizeof(buf), &in, &n));
	assert(n == 3);

	/*
	 * RFC 9174 5.1.2 puts the Reason Code before the rejected Message
	 * Header, unlike XFER_ACK's flags-first layout.
	 */
	assert(buf[1] == TMSG_REJECT_TYPE_UNKNOWN);
	assert(buf[2] == 0x7F);

	assert(tcpclv4MsgDecodeMsgReject(buf, n, &out, &consumed) ==
			TCPCLV4_DECODE_OK);
	assert(consumed == n);
	assert(out.reason == TMSG_REJECT_TYPE_UNKNOWN);
	assert(out.rejectedType == 0x7F);
	assert(tcpclv4MsgDecodeMsgReject(buf, n - 1, &out, &consumed) ==
			TCPCLV4_DECODE_NEED_MORE);
}

/*
 * The Transfer Length extension item (RFC 9174 5.2.5.1): a round trip through
 * the encoder and the finder, and the cases the finder has to tell apart -
 * absent, malformed, and present behind another item.
 */
static void testXferLengthExt(void)
{
	uint8_t	 ext[64];
	uint8_t	 other[TMSG_EXT_HDR_LEN + 2];
	uint8_t	 list[128];
	uint64_t length = 0;
	size_t	 n;

	assert(tcpclv4MsgEncodeXferLengthExt(ext, sizeof(ext),
			0x0102030405060708ULL, &n));
	assert(n == TMSG_XFEREXT_LENGTH_LEN);
	assert(ext[0] == 0); /* Not CRITICAL. */
	assert(ext[1] == 0 && ext[2] == TMSG_XFEREXT_LENGTH);
	assert(ext[3] == 0 && ext[4] == 8);

	assert(tcpclv4MsgFindXferLength(ext, n, &length) == 1);
	assert(length == 0x0102030405060708ULL);

	/* An empty list simply has no item. */

	assert(tcpclv4MsgFindXferLength(ext, 0, &length) == 0);

	/*
	 * A list whose item runs past its declared length is a reception
	 * failure, not an absent item.
	 */
	assert(tcpclv4MsgFindXferLength(ext, n - 1, &length) == -1);

	/* The item is found behind an item of another type. */

	other[0] = 0;
	other[1] = 0;
	other[2] = 0x42; /* Some other, unknown, type. */
	other[3] = 0;
	other[4] = 2;
	other[5] = 0xAA;
	other[6] = 0xBB;
	memcpy(list, other, sizeof(other));
	memcpy(list + sizeof(other), ext, n);
	length = 0;
	assert(tcpclv4MsgFindXferLength(list, sizeof(other) + n, &length) == 1);
	assert(length == 0x0102030405060708ULL);

	/*
	 * A Transfer Length item of the wrong size is ignored rather than
	 * believed.
	 */
	ext[4] = 4;
	assert(tcpclv4MsgFindXferLength(ext, n, &length) == -1);

	assert(!tcpclv4MsgEncodeXferLengthExt(ext, 4, 1, &n));
}

static void testEncodeOverflow(void)
{
	struct Tcpclv4XferAck ack;
	uint8_t		      tiny[4];
	size_t		      n;

	memset(&ack, 0, sizeof(ack));
	assert(!tcpclv4MsgEncodeXferAck(tiny, sizeof(tiny), &ack, &n));
	assert(!tcpclv4MsgEncodeKeepalive(tiny, 0, &n));
}

int main(void)
{
	testContact();
	testSessInit();
	testSessInitExtensions();
	testXferSegment();
	testXferAck();
	testXferRefuse();
	testKeepalive();
	testSessTerm();
	testMsgReject();
	testXferLengthExt();
	testEncodeOverflow();
	return 0;
}
