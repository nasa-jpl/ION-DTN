#include <stdio.h>
#include <stdlib.h>
#include "adm_ion_admin_impl.h"
#include "eureka.h"
#include "ion_admin.h"
#include "rfx.h"
#include "shared/adm/adm.h"
#include "udpcla.h"

#define REQUIRE(expr)                                         \
	do                                                    \
	{                                                     \
		if (!(expr))                                  \
		{                                             \
			fprintf(stderr, "FAIL: %s\n", #expr); \
			return 1;                             \
		}                                             \
	} while (0)

/* Only the AMP parameter decoder is replaced. The control updates real SDR state. */
uint32_t adm_get_parm_uint(tnvc_t *parms, uint8_t idx, int *success)
{
	*success = (parms == NULL && idx == 0);
	return 60;
}

static int checkClock(void)
{
	Sdr	  sdr = getIonsdr();
	SdrObject obj = getIonDbObject();
	IonDB	  db;
	int8_t	  status;

	REQUIRE(sdr_begin_xn(sdr));
	sdr_stage(sdr, (char *) &db, obj, sizeof(db));
	db.maxClockErrorMillis = 125;
	sdr_write(sdr, obj, (char *) &db, sizeof(db));
	REQUIRE(sdr_end_xn(sdr) == 0);
	dtn_ion_ionadmin_ctrl_node_clock_error_set(NULL, NULL, &status);
	REQUIRE(status == CTRL_SUCCESS);
	REQUIRE(sdr_begin_xn(sdr));
	sdr_read(sdr, (char *) &db, obj, sizeof(db));
	sdr_exit_xn(sdr);
	REQUIRE(db.maxClockError == 60 && db.maxClockErrorMillis == 0);
	return 0;
}

static int checkForwarding(void)
{
	UdpClaSocket   sock;
	int	       size = 0;
	socklen_t      length = sizeof(size);
	struct timeval timeout = { 10, 0 };
	char	       data[UDPCLA_BUFSZ];

	REQUIRE(initUdpClaSocket("127.0.0.1:4556", &sock) == 0);
	REQUIRE(getsockopt(sock.main_socket, SOL_SOCKET, SO_RCVBUF, &size,
				&length) == 0);
	REQUIRE(size > 0);
	REQUIRE(setsockopt(sock.main_socket, SOL_SOCKET, SO_RCVTIMEO, &timeout,
				sizeof(timeout)) == 0);
	REQUIRE(system("bpsendtest -rep 2 ipn:1.1 ipn:2.1 payload") == 0);
	/* bpsendtest sends one pilot bundle and two file bundles. */
	int copies = 0;
	for (int i = 0; i < 3; i++)
	{
		ssize_t n = recv(sock.main_socket, data, sizeof(data), 0);
		REQUIRE(n > 0);
		int found = 0;
		for (ssize_t j = 0; j + 12 <= n; j++)
		{
			if (memcmp(data + j, "subsec-probe", 12) == 0)
			{
				found = 1;
				break;
			}
		}
		copies += found;
	}
	cleanupUdpClaSocket(&sock);
	REQUIRE(copies == 2);
	return 0;
}

int main(void)
{
	char peer[] = "ipn:5.0";
	char addr[] = "127.0.0.1:4557";
	char protocol[] = "udp";
	REQUIRE(bp_attach() == 0);
	time_t now = getCtime();
	REQUIRE(ion_add_range_ms(now, now + 120, 1, 6, 0, 1000) == -1);
	discardErrmsgs();
	REQUIRE(ion_add_range_ms(now, now + 120, 1, 6, 0, 999) == 0);
	REQUIRE(ion_add_range(now, now + 120, 1, 7, 1) == 0);
	REQUIRE(checkForwarding() == 0);
	REQUIRE(bp_discovery_acquired(addr, peer, protocol, 3000, 4000) == 0);
	REQUIRE(bp_find_discovery(peer) != 0);
	IonNeighbor *neighbor = getNeighbor(getIonVdb(), 5);
	REQUIRE(neighbor != NULL && neighbor->xmitRate == 3000);
	REQUIRE(bp_discovery_lost(addr, peer, protocol) == 0);
	REQUIRE(bp_find_discovery(peer) == 0);
	neighbor = getNeighbor(getIonVdb(), 5);
	REQUIRE(neighbor != NULL && neighbor->xmitRate == 0);
	REQUIRE(checkClock() == 0);
	bp_detach();
	return 0;
}
