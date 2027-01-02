// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/* tcpclv4msg.c: TCPCLv4 wire-message codec (see tcpclv4msg.h). */

#include "tcpclv4msg.h"
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* Big-endian writer */

struct Writer
{
	uint8_t *buf;
	size_t	 cap;
	size_t	 len;
	bool	 ok;
};

static void wInit(struct Writer *w, uint8_t *buf, size_t cap)
{
	w->buf = buf;
	w->cap = cap;
	w->len = 0;
	w->ok = true;
}

static void wU8(struct Writer *w, uint8_t v)
{
	if (!w->ok || w->len + 1 > w->cap)
	{
		w->ok = false;
		return;
	}

	w->buf[w->len++] = v;
}

static void wU16(struct Writer *w, uint16_t v)
{
	wU8(w, (uint8_t) (v >> 8));
	wU8(w, (uint8_t) v);
}

static void wU32(struct Writer *w, uint32_t v)
{
	wU16(w, (uint16_t) (v >> 16));
	wU16(w, (uint16_t) v);
}

static void wU64(struct Writer *w, uint64_t v)
{
	wU32(w, (uint32_t) (v >> 32));
	wU32(w, (uint32_t) v);
}

static void wBytes(struct Writer *w, const uint8_t *p, size_t n)
{
	if (!w->ok || w->len + n > w->cap)
	{
		w->ok = false;
		return;
	}

	if (n > 0)
	{
		memcpy(w->buf + w->len, p, n);
		w->len += n;
	}
}

/* Big-endian reader */

struct Reader
{
	const uint8_t *buf;
	size_t	       len;
	size_t	       off;
	bool	       ok; /* false once an underflow occurs (need more). */
};

static void rInit(struct Reader *r, const uint8_t *buf, size_t len)
{
	r->buf = buf;
	r->len = len;
	r->off = 0;
	r->ok = true;
}

static uint8_t rU8(struct Reader *r)
{
	if (!r->ok || r->off + 1 > r->len)
	{
		r->ok = false;
		return 0;
	}

	return r->buf[r->off++];
}

static uint16_t rU16(struct Reader *r)
{
	uint16_t hi = rU8(r);

	return (uint16_t) ((hi << 8) | rU8(r));
}

static uint32_t rU32(struct Reader *r)
{
	uint32_t hi = rU16(r);

	return (hi << 16) | rU16(r);
}

static uint64_t rU64(struct Reader *r)
{
	uint64_t hi = rU32(r);

	return (hi << 32) | rU32(r);
}

/*
 * Reference len octets at the current offset without copying.
 * Returns NULL (and marks underflow) if fewer than len remain.
 */
static const uint8_t *rBytes(struct Reader *r, size_t len)
{
	const uint8_t *p;

	if (!r->ok || len > r->len - r->off)
	{
		r->ok = false;
		return NULL;
	}

	p = r->buf + r->off;
	r->off += len;
	return p;
}

/* Common */

bool tcpclv4MsgType(const uint8_t *buf, size_t len, uint8_t *type)
{
	if (len == 0)
	{
		return false;
	}

	*type = buf[0];
	return true;
}

/* Contact header */

bool tcpclv4MsgEncodeContact(uint8_t *buf, size_t cap,
		const struct Tcpclv4Contact *m, size_t *written)
{
	struct Writer w;

	wInit(&w, buf, cap);
	wBytes(&w, (const uint8_t *) TMSG_MAGIC, TMSG_MAGIC_LEN);
	wU8(&w, m->version);
	wU8(&w, m->flags);
	if (!w.ok)
	{
		return false;
	}

	*written = w.len;
	return true;
}

enum Tcpclv4Decode tcpclv4MsgDecodeContact(const uint8_t *buf, size_t len,
		struct Tcpclv4Contact *m, size_t *consumed)
{
	struct Reader  r;
	const uint8_t *magic;

	rInit(&r, buf, len);
	magic = rBytes(&r, TMSG_MAGIC_LEN);
	if (magic != NULL && memcmp(magic, TMSG_MAGIC, TMSG_MAGIC_LEN) != 0)
	{
		return TCPCLV4_DECODE_MALFORMED; /* Not TCPCL at all. */
	}

	memset(m, 0, sizeof(*m));
	m->version = rU8(&r);
	m->flags = rU8(&r);
	if (!r.ok)
	{
		return TCPCLV4_DECODE_NEED_MORE;
	}

	*consumed = r.off;
	return TCPCLV4_DECODE_OK;
}

/* SESS_INIT */

bool tcpclv4MsgEncodeSessInit(uint8_t *buf, size_t cap,
		const struct Tcpclv4SessInit *m, size_t *written)
{
	struct Writer w;

	wInit(&w, buf, cap);
	wU8(&w, TMSG_SESS_INIT);
	wU16(&w, m->keepalive);
	wU64(&w, m->segmentMru);
	wU64(&w, m->transferMru);
	wU16(&w, m->nodeIdLen);
	wBytes(&w, m->nodeId, m->nodeIdLen);
	wU32(&w, m->sessExtLen);
	wBytes(&w, m->sessExt, m->sessExtLen);
	if (!w.ok)
	{
		return false;
	}

	*written = w.len;
	return true;
}

enum Tcpclv4Decode tcpclv4MsgDecodeSessInit(const uint8_t *buf, size_t len,
		struct Tcpclv4SessInit *m, size_t *consumed)
{
	struct Reader r;

	rInit(&r, buf, len);
	if (rU8(&r) != TMSG_SESS_INIT)
	{
		return r.ok ? TCPCLV4_DECODE_MALFORMED : TCPCLV4_DECODE_NEED_MORE;
	}

	memset(m, 0, sizeof(*m));
	m->keepalive = rU16(&r);
	m->segmentMru = rU64(&r);
	m->transferMru = rU64(&r);
	m->nodeIdLen = rU16(&r);
	m->nodeId = rBytes(&r, m->nodeIdLen);
	m->sessExtLen = rU32(&r);
	m->sessExt = rBytes(&r, m->sessExtLen);
	if (!r.ok)
	{
		return TCPCLV4_DECODE_NEED_MORE;
	}

	*consumed = r.off;
	return TCPCLV4_DECODE_OK;
}

/* XFER_SEGMENT (header only) */

bool tcpclv4MsgEncodeXferSegmentHdr(uint8_t *buf, size_t cap,
		const struct Tcpclv4XferSegment *m, size_t *written)
{
	struct Writer w;

	wInit(&w, buf, cap);
	wU8(&w, TMSG_XFER_SEGMENT);
	wU8(&w, m->flags);
	wU64(&w, m->transferId);
	if (m->flags & TMSG_FLAG_START)
	{
		wU32(&w, m->xferExtLen);
		wBytes(&w, m->xferExt, m->xferExtLen);
	}

	wU64(&w, m->dataLength);
	if (!w.ok)
	{
		return false;
	}

	*written = w.len;
	return true;
}

enum Tcpclv4Decode tcpclv4MsgDecodeXferSegmentHdr(const uint8_t *buf,
		size_t len, struct Tcpclv4XferSegment *m, size_t *consumed)
{
	struct Reader r;

	rInit(&r, buf, len);
	if (rU8(&r) != TMSG_XFER_SEGMENT)
	{
		return r.ok ? TCPCLV4_DECODE_MALFORMED : TCPCLV4_DECODE_NEED_MORE;
	}

	memset(m, 0, sizeof(*m));
	m->flags = rU8(&r);
	m->transferId = rU64(&r);
	if (m->flags & TMSG_FLAG_START)
	{
		m->xferExtLen = rU32(&r);
		m->xferExt = rBytes(&r, m->xferExtLen);
	}

	m->dataLength = rU64(&r);
	if (!r.ok)
	{
		return TCPCLV4_DECODE_NEED_MORE;
	}

	*consumed = r.off;
	return TCPCLV4_DECODE_OK;
}

/* XFER_ACK */

bool tcpclv4MsgEncodeXferAck(uint8_t *buf, size_t cap,
		const struct Tcpclv4XferAck *m, size_t *written)
{
	struct Writer w;

	wInit(&w, buf, cap);
	wU8(&w, TMSG_XFER_ACK);
	wU8(&w, m->flags);
	wU64(&w, m->transferId);
	wU64(&w, m->ackLength);
	if (!w.ok)
	{
		return false;
	}

	*written = w.len;
	return true;
}

enum Tcpclv4Decode tcpclv4MsgDecodeXferAck(const uint8_t *buf, size_t len,
		struct Tcpclv4XferAck *m, size_t *consumed)
{
	struct Reader r;

	rInit(&r, buf, len);
	if (rU8(&r) != TMSG_XFER_ACK)
	{
		return r.ok ? TCPCLV4_DECODE_MALFORMED : TCPCLV4_DECODE_NEED_MORE;
	}

	memset(m, 0, sizeof(*m));
	m->flags = rU8(&r);
	m->transferId = rU64(&r);
	m->ackLength = rU64(&r);
	if (!r.ok)
	{
		return TCPCLV4_DECODE_NEED_MORE;
	}

	*consumed = r.off;
	return TCPCLV4_DECODE_OK;
}

/* XFER_REFUSE */

bool tcpclv4MsgEncodeXferRefuse(uint8_t *buf, size_t cap,
		const struct Tcpclv4XferRefuse *m, size_t *written)
{
	struct Writer w;

	wInit(&w, buf, cap);
	wU8(&w, TMSG_XFER_REFUSE);
	wU8(&w, m->reason);
	wU64(&w, m->transferId);
	if (!w.ok)
	{
		return false;
	}

	*written = w.len;
	return true;
}

enum Tcpclv4Decode tcpclv4MsgDecodeXferRefuse(const uint8_t *buf, size_t len,
		struct Tcpclv4XferRefuse *m, size_t *consumed)
{
	struct Reader r;

	rInit(&r, buf, len);
	if (rU8(&r) != TMSG_XFER_REFUSE)
	{
		return r.ok ? TCPCLV4_DECODE_MALFORMED : TCPCLV4_DECODE_NEED_MORE;
	}

	memset(m, 0, sizeof(*m));
	m->reason = rU8(&r);
	m->transferId = rU64(&r);
	if (!r.ok)
	{
		return TCPCLV4_DECODE_NEED_MORE;
	}

	*consumed = r.off;
	return TCPCLV4_DECODE_OK;
}

/* KEEPALIVE */

bool tcpclv4MsgEncodeKeepalive(uint8_t *buf, size_t cap, size_t *written)
{
	struct Writer w;

	wInit(&w, buf, cap);
	wU8(&w, TMSG_KEEPALIVE);
	if (!w.ok)
	{
		return false;
	}

	*written = w.len;
	return true;
}

/* SESS_TERM */

bool tcpclv4MsgEncodeSessTerm(uint8_t *buf, size_t cap,
		const struct Tcpclv4SessTerm *m, size_t *written)
{
	struct Writer w;

	wInit(&w, buf, cap);
	wU8(&w, TMSG_SESS_TERM);
	wU8(&w, m->flags);
	wU8(&w, m->reason);
	if (!w.ok)
	{
		return false;
	}

	*written = w.len;
	return true;
}

enum Tcpclv4Decode tcpclv4MsgDecodeSessTerm(const uint8_t *buf, size_t len,
		struct Tcpclv4SessTerm *m, size_t *consumed)
{
	struct Reader r;

	rInit(&r, buf, len);
	if (rU8(&r) != TMSG_SESS_TERM)
	{
		return r.ok ? TCPCLV4_DECODE_MALFORMED : TCPCLV4_DECODE_NEED_MORE;
	}

	memset(m, 0, sizeof(*m));
	m->flags = rU8(&r);
	m->reason = rU8(&r);
	if (!r.ok)
	{
		return TCPCLV4_DECODE_NEED_MORE;
	}

	*consumed = r.off;
	return TCPCLV4_DECODE_OK;
}

/* MSG_REJECT */

bool tcpclv4MsgEncodeMsgReject(uint8_t *buf, size_t cap,
		const struct Tcpclv4MsgReject *m, size_t *written)
{
	struct Writer w;

	wInit(&w, buf, cap);
	wU8(&w, TMSG_MSG_REJECT);
	wU8(&w, m->reason);
	wU8(&w, m->rejectedType);
	if (!w.ok)
	{
		return false;
	}

	*written = w.len;
	return true;
}

enum Tcpclv4Decode tcpclv4MsgDecodeMsgReject(const uint8_t *buf, size_t len,
		struct Tcpclv4MsgReject *m, size_t *consumed)
{
	struct Reader r;

	rInit(&r, buf, len);
	if (rU8(&r) != TMSG_MSG_REJECT)
	{
		return r.ok ? TCPCLV4_DECODE_MALFORMED : TCPCLV4_DECODE_NEED_MORE;
	}

	memset(m, 0, sizeof(*m));
	m->reason = rU8(&r);
	m->rejectedType = rU8(&r);
	if (!r.ok)
	{
		return TCPCLV4_DECODE_NEED_MORE;
	}

	*consumed = r.off;
	return TCPCLV4_DECODE_OK;
}

/* Extension items */

bool tcpclv4MsgEncodeXferLengthExt(uint8_t *buf, size_t cap, uint64_t length,
		size_t *written)
{
	struct Writer w;

	wInit(&w, buf, cap);
	wU8(&w, 0); /* Not CRITICAL: the item is only a hint. */
	wU16(&w, TMSG_XFEREXT_LENGTH);
	wU16(&w, 8);
	wU64(&w, length);
	if (!w.ok)
	{
		return false;
	}

	*written = w.len;
	return true;
}

int tcpclv4MsgFindXferLength(const uint8_t *buf, size_t len, uint64_t *length)
{
	struct Tcpclv4ExtItem item;
	size_t		      off = 0;
	int		      rc;

	while ((rc = tcpclv4MsgNextExtItem(buf, len, &off, &item)) == 1)
	{
		if (item.type != TMSG_XFEREXT_LENGTH || item.length != 8)
		{
			continue;
		}

		{
			const uint8_t *v = item.value;
			size_t	       i;
			uint64_t       n = 0;

			for (i = 0; i < 8; i++)
			{
				n = (n << 8) | v[i];
			}

			*length = n;
		}

		return 1;
	}

	return rc; /* 0 at the end of the list, -1 when malformed. */
}

int tcpclv4MsgNextExtItem(const uint8_t *buf, size_t len, size_t *off,
		struct Tcpclv4ExtItem *item)
{
	struct Reader r;

	if (*off == len)
	{
		return 0; /* End of the list, exactly as declared. */
	}

	rInit(&r, buf, len);
	r.off = *off;
	memset(item, 0, sizeof(*item));
	item->flags = rU8(&r);
	item->type = rU16(&r);
	item->length = rU16(&r);
	item->value = rBytes(&r, item->length);
	if (!r.ok)
	{
		/*
		 * The last item runs past the declared list length;
		 * RFC 9174 4.8 makes that a reception failure.
		 */
		return -1;
	}

	*off = r.off;
	return 1;
}
