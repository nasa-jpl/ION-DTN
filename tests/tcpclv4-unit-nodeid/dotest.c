// SPDX-License-Identifier: BSD-3-Clause
// SPDX-FileCopyrightText: 2026 Sebastian Jennen

/*
 * tcpclv4-unit-nodeid:    unit tests for node ID comparison.
 *                         Built by `make buildcheck` (--enable-tcpclv4).
 *
 * A TCPCLv4 session is keyed on the peer's node ID (RFC 9174 4.6), so
 * getting this comparison wrong either sends a node's traffic to
 * somebody else or refuses to send it at all.
 */

#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "tcpclv4nodeid.h"

static void test_ipn_parsing(void)
{
	uint64_t allocator;
	uint64_t node;

	/*
	 * RFC 9758: "ipn:5" and "ipn:5.0" are the same node, and the
	 * three-element form names the allocator explicitly.  The
	 * service number is no part of a node's identity.
	 */

	assert(tcpclv4NodeIdIpn("ipn:5", &allocator, &node) == 1);
	assert(allocator == 0 && node == 5);

	assert(tcpclv4NodeIdIpn("ipn:5.0", &allocator, &node) == 1);
	assert(allocator == 0 && node == 5);

	assert(tcpclv4NodeIdIpn("ipn:5.42", &allocator, &node) == 1);
	assert(allocator == 0 && node == 5);

	assert(tcpclv4NodeIdIpn("ipn:7.5.0", &allocator, &node) == 1);
	assert(allocator == 7 && node == 5);

	/* The scheme name of a URI is case insensitive. */

	assert(tcpclv4NodeIdIpn("IPN:5.0", &allocator, &node) == 1);
	assert(allocator == 0 && node == 5);

	/*
	 * Anything that is not an ipn node ID is simply not one; it
	 * is not an error, and it is not a match either.
	 */

	assert(tcpclv4NodeIdIpn("dtn://node/", &allocator, &node) == 0);
	assert(tcpclv4NodeIdIpn("ipn:", &allocator, &node) == 0);
	assert(tcpclv4NodeIdIpn("ipn:abc", &allocator, &node) == 0);
	assert(tcpclv4NodeIdIpn("ipn:5.", &allocator, &node) == 0);
	assert(tcpclv4NodeIdIpn("ipn:5.0.0.0", &allocator, &node) == 0);
	assert(tcpclv4NodeIdIpn("ipn:5x", &allocator, &node) == 0);
	assert(tcpclv4NodeIdIpn(NULL, &allocator, &node) == 0);
	assert(tcpclv4NodeIdIpn("", &allocator, &node) == 0);

	/*
	 * A component too large to hold is not a component we can
	 * compare, so it is malformed rather than truncated.
	 */

	assert(tcpclv4NodeIdIpn("ipn:99999999999999999999999.0", &allocator,
			       &node) == 0);
}

static void test_ipn_matching(void)
{
	/*
	 * The same node, spelled every way ION and its peers spell
	 * it, has to compare equal: an egress plan says "ipn:5.0"
	 * while the peer's SESS_INIT may say "ipn:5".
	 */

	assert(tcpclv4NodeIdMatches("ipn:5", "ipn:5.0"));
	assert(tcpclv4NodeIdMatches("ipn:5.0", "ipn:0.5.0"));
	assert(tcpclv4NodeIdMatches("ipn:5.1", "ipn:5.2"));
	assert(tcpclv4NodeIdMatches("IPN:5.0", "ipn:5.0"));

	assert(!tcpclv4NodeIdMatches("ipn:5.0", "ipn:6.0"));
	assert(!tcpclv4NodeIdMatches("ipn:0.5.0", "ipn:7.5.0"));
}

static void test_other_schemes(void)
{
	/*
	 * No scheme-specific rule to apply outside ipn, so two node
	 * IDs are the same node only if they are spelled the same.
	 */

	assert(tcpclv4NodeIdMatches("dtn://node/", "dtn://node/"));
	assert(!tcpclv4NodeIdMatches("dtn://node/", "dtn://other/"));

	/*
	 * An ipn node ID and a dtn one are never the same node, and
	 * the malformed spelling of an ipn EID is not silently taken
	 * for a literal string that happens to match.
	 */

	assert(!tcpclv4NodeIdMatches("ipn:5.0", "dtn://node/"));
	assert(tcpclv4NodeIdMatches("ipn:bogus", "ipn:bogus"));
	assert(!tcpclv4NodeIdMatches("ipn:bogus", "ipn:5.0"));
}

static void test_unset(void)
{
	/*
	 * An unset node ID names no node, so it matches nothing -
	 * itself included.  That is what keeps a session whose peer
	 * could not be identified (RFC 9174 7.9) from being selected
	 * to carry anybody's traffic.
	 */

	assert(!tcpclv4NodeIdIsSet(NULL));
	assert(!tcpclv4NodeIdIsSet(""));
	assert(tcpclv4NodeIdIsSet("ipn:5.0"));

	assert(!tcpclv4NodeIdMatches("", ""));
	assert(!tcpclv4NodeIdMatches("", "ipn:5.0"));
	assert(!tcpclv4NodeIdMatches("ipn:5.0", ""));
	assert(!tcpclv4NodeIdMatches(NULL, "ipn:5.0"));
	assert(!tcpclv4NodeIdMatches("ipn:5.0", NULL));
}

/*
 * The node ID a peer sends in SESS_INIT, as the octets came off the
 * wire - not NUL-terminated, so the length is what counts.
 */

static int wellFormed(const char *s, size_t len)
{
	return tcpclv4NodeIdIsWellFormed((const uint8_t *) s, len);
}

static void test_well_formed(void)
{
	assert(wellFormed("ipn:5.0", 7));
	assert(wellFormed("ipn:0.5.0", 9));
	assert(wellFormed("dtn://peer-b/", 13));
	assert(wellFormed("dtn:none", 8));
	assert(wellFormed("x-y.z+1:%41", 11));

	/* No scheme, an empty one, or one that starts with a digit. */

	assert(!wellFormed("5.0", 3));
	assert(!wellFormed(":5.0", 4));
	assert(!wellFormed("1pn:5.0", 7));
	assert(!wellFormed("ipn", 3));
	assert(!wellFormed("", 0));
	assert(!wellFormed(NULL, 0));

	/*
	 * A NUL would shorten the node ID to "ipn:5.0" once it is a
	 * C string; a newline or other control character would reach
	 * the log as it stands; a space or non-ASCII is not a URI.
	 */

	assert(!wellFormed("ipn:5.0\0junk", 12));
	assert(!wellFormed("ipn:5.0\nforged", 14));
	assert(!wellFormed("ipn:5\t0", 7));
	assert(!wellFormed("dtn://a b/", 10));
	assert(!wellFormed("dtn://\xc3\xa9/", 9));
	assert(!wellFormed("ipn:5.0\x7f", 8));
}

int main(void)
{
	test_ipn_parsing();
	test_ipn_matching();
	test_other_schemes();
	test_unset();
	test_well_formed();
	return 0;
}
