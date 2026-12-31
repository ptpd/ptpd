/*
 * Regression test for a stranded transmit timestamp wedging the main loop.
 *
 * When a software TX timestamp is left on the event socket error queue,
 * select() reports the socket readable forever while a normal recvmsg()
 * finds no datagram. netDrainErrQueue() must discard the queued timestamp
 * so the socket stops reporting readable.
 *
 * Build (from the repository root, after ./configure):
 *   cc -DHAVE_CONFIG_H -I. -Isrc test/test_net_errqueue.c src/dep/net.c \
 *       -o test_net_errqueue -lm -lrt
 */

#include "../src/ptpd.h"

#include <sys/types.h>
#include <sys/socket.h>
#include <poll.h>

#if defined(SO_TIMESTAMPING) && defined(MSG_ERRQUEUE)
#include <linux/net_tstamp.h>
#endif

extern int netDrainErrQueue(NetPath *netPath) __attribute__((weak));

/* Stubs for the rest of the daemon that net.c references. */
PtpClock *G_ptpClock = NULL;
void logMessage(int priority, const char *format, ...)
{
	(void)priority;
	(void)format;
}
void clearTime(TimeInternal *time)
{
	if (time) {
		time->seconds = 0;
		time->nanoseconds = 0;
	}
}
int isTimeInternalNegative(const TimeInternal *p)
{
	return p->seconds < 0 || (p->seconds == 0 && p->nanoseconds < 0);
}
void freeIpv4AccessList(Ipv4AccessList **acl)
{
	if (acl)
		*acl = NULL;
}
Ipv4AccessList *createIpv4AccessList(const char *permitList,
				     const char *denyList, int processingOrder)
{
	(void)permitList;
	(void)denyList;
	(void)processingOrder;
	return NULL;
}

static int wait_readable(int fd, int milliseconds)
{
	struct pollfd pfd;
	int rc;

	pfd.fd = fd;
	pfd.events = POLLIN;
	for (;;) {
		rc = poll(&pfd, 1, milliseconds);
		if (rc < 0 && errno == EINTR)
			continue;
		return rc;
	}
}

int main(void)
{
#if !defined(SO_TIMESTAMPING) || !defined(MSG_ERRQUEUE)
	printf("SKIP: SO_TIMESTAMPING or MSG_ERRQUEUE is not available\n");
	return 0;
#else
	struct sockaddr_in addr;
	socklen_t addrlen;
	int rx, tx, flags, rc;
	char c = 'x';
	NetPath netPath;

	rx = socket(AF_INET, SOCK_DGRAM, 0);
	if (rx < 0) {
		perror("socket(rx)");
		return 2;
	}
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = 0;
	if (bind(rx, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("bind(rx)");
		return 2;
	}
	addrlen = sizeof(addr);
	if (getsockname(rx, (struct sockaddr *)&addr, &addrlen) < 0) {
		perror("getsockname(rx)");
		return 2;
	}

	tx = socket(AF_INET, SOCK_DGRAM, 0);
	if (tx < 0) {
		perror("socket(tx)");
		return 2;
	}
	flags = SOF_TIMESTAMPING_TX_SOFTWARE | SOF_TIMESTAMPING_SOFTWARE;
	if (setsockopt(tx, SOL_SOCKET, SO_TIMESTAMPING, &flags, sizeof(flags)) < 0) {
		perror("setsockopt(SO_TIMESTAMPING)");
		return 2;
	}
	if (sendto(tx, &c, 1, 0, (struct sockaddr *)&addr, sizeof(addr)) != 1) {
		perror("sendto");
		return 2;
	}

	/*
	 * The kernel queues a software TX timestamp on tx's error queue.
	 * poll() then reports the socket readable although no datagram exists.
	 */
	if (wait_readable(tx, 2000) <= 0) {
		printf("SKIP: kernel did not queue a software TX timestamp\n");
		return 0;
	}
	errno = 0;
	rc = recv(tx, &c, 1, MSG_DONTWAIT);
	if (rc >= 0 || errno != EAGAIN) {
		printf("FAIL: expected EAGAIN on readable event socket, got rc=%d errno=%d\n", rc, errno);
		return 1;
	}

	if (netDrainErrQueue == NULL) {
		printf("FAIL: netDrainErrQueue() is not implemented\n");
		return 1;
	}

	memset(&netPath, 0, sizeof(netPath));
	netPath.eventSock = tx;
	netPath.generalSock = -1;

	rc = netDrainErrQueue(&netPath);
	if (rc < 1) {
		printf("FAIL: netDrainErrQueue() drained %d timestamps, expected at least 1\n", rc);
		return 1;
	}
	if (wait_readable(tx, 0) != 0) {
		printf("FAIL: event socket still reports readable after draining the error queue\n");
		return 1;
	}
	{
		char buf[64], control[128];
		struct iovec vec;
		struct msghdr msg;

		vec.iov_base = buf;
		vec.iov_len = sizeof(buf);
		memset(&msg, 0, sizeof(msg));
		msg.msg_iov = &vec;
		msg.msg_iovlen = 1;
		msg.msg_control = control;
		msg.msg_controllen = sizeof(control);
		errno = 0;
		rc = recvmsg(tx, &msg, MSG_ERRQUEUE | MSG_DONTWAIT);
		if (rc >= 0 || errno != EAGAIN) {
			printf("FAIL: error queue still readable after draining\n");
			return 1;
		}
	}
	if (netDrainErrQueue(&netPath) != 0) {
		printf("FAIL: second drain returned data\n");
		return 1;
	}
	close(tx);
	close(rx);
	printf("PASS: stranded transmit timestamp drained from the error queue\n");
	return 0;
#endif
}
