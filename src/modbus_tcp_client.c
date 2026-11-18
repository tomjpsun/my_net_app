#include <stdint.h>
#include <stdlib.h>
#include <sys/time.h>
#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/socket.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/byteorder.h>
#include <string.h>
#include <time.h>

LOG_MODULE_REGISTER(modbus_tcp_client, LOG_LEVEL_INF);

#define MB_PORT_DEFAULT 502
#define MB_UNIT_DEFAULT 1
#define MB_TIME_REG 208
#define MB_TIME_READ_COUNT 6
#define MB_TIME_WRITE_COUNT 7
#define MB_PERIOD K_SECONDS(1)
#define MB_TIMEOUT_SEC 2
#define MB_THREAD_STACK_SIZE 3072

struct mb_target {
	struct sockaddr_in addr;
	uint8_t unit;
	bool configured;
};

static struct mb_target target;
K_MUTEX_DEFINE(target_lock);
K_SEM_DEFINE(target_ready, 0, 1);
static uint16_t transaction_id;

static int send_all(int sock, const uint8_t *buf, size_t len)
{
	while (len > 0) {
		ssize_t sent = zsock_send(sock, buf, len, 0);

		if (sent <= 0) {
			return sent == 0 ? -EPIPE : -errno;
		}
		buf += sent;
		len -= sent;
	}
	return 0;
}

static int recv_all(int sock, uint8_t *buf, size_t len)
{
	while (len > 0) {
		ssize_t received = zsock_recv(sock, buf, len, 0);

		if (received <= 0) {
			return received == 0 ? -ECONNRESET : -errno;
		}
		buf += received;
		len -= received;
	}
	return 0;
}

static int mb_exchange(int sock, uint8_t unit, const uint8_t *pdu, size_t pdu_len,
		       uint8_t *response, size_t response_cap, size_t *response_len)
{
	uint8_t request[7 + 1 + 1 + 5 + 14];
	uint8_t header[7];
	uint16_t tid = ++transaction_id;
	uint16_t length = (uint16_t)(1 + pdu_len);
	int ret;

	sys_put_be16(tid, &request[0]);
	sys_put_be16(0, &request[2]);
	sys_put_be16(length, &request[4]);
	request[6] = unit;
	memcpy(&request[7], pdu, pdu_len);

	ret = send_all(sock, request, 7 + pdu_len);
	if (ret < 0) {
		return ret;
	}
	ret = recv_all(sock, header, sizeof(header));
	if (ret < 0) {
		return ret;
	}

	uint16_t resp_tid = sys_get_be16(&header[0]);
	uint16_t proto = sys_get_be16(&header[2]);
	uint16_t resp_len = sys_get_be16(&header[4]);
	if (resp_tid != tid || proto != 0 || header[6] != unit || resp_len < 2 ||
	    resp_len - 1 > response_cap) {
		return -EPROTO;
	}

	size_t payload_len = resp_len - 1;
	ret = recv_all(sock, response, payload_len);
	if (ret < 0) {
		return ret;
	}
	if ((response[0] & 0x80) != 0) {
		return -EIO;
	}
	*response_len = payload_len;
	return 0;
}

static int read_server_time(int sock, uint8_t unit, struct timespec *ts)
{
	const uint8_t pdu[] = {0x03, 0x00, MB_TIME_REG, 0x00, MB_TIME_READ_COUNT};
	uint8_t response[16];
	size_t response_len;
	uint64_t sec;
	uint32_t nsec;
	int ret = mb_exchange(sock, unit, pdu, sizeof(pdu), response, sizeof(response),
			      &response_len);

	if (ret < 0) {
		return ret;
	}
	if (response_len != 14 || response[0] != 0x03 || response[1] != 12) {
		return -EPROTO;
	}

	sec = ((uint64_t)sys_get_be16(&response[2]) << 48) |
	      ((uint64_t)sys_get_be16(&response[4]) << 32) |
	      ((uint64_t)sys_get_be16(&response[6]) << 16) |
	      (uint64_t)sys_get_be16(&response[8]);
	nsec = ((uint32_t)sys_get_be16(&response[10]) << 16) |
	       (uint32_t)sys_get_be16(&response[12]);
	if (nsec >= 1000000000U || sec > INT64_MAX) {
		return -ERANGE;
	}
	ts->tv_sec = (time_t)sec;
	ts->tv_nsec = nsec;
	return 0;
}

static int write_local_time(int sock, uint8_t unit)
{
	struct timespec ts;
	uint8_t pdu[1 + 2 + 2 + 1 + MB_TIME_WRITE_COUNT * 2];
	uint8_t response[8];
	size_t response_len;
	uint64_t sec;
	uint32_t nsec;
	int ret = sys_clock_gettime(SYS_CLOCK_REALTIME, &ts);

	if (ret < 0 || ts.tv_sec < 0) {
		return ret < 0 ? ret : -ERANGE;
	}
	sec = (uint64_t)ts.tv_sec;
	nsec = (uint32_t)ts.tv_nsec;

	pdu[0] = 0x10;
	sys_put_be16(MB_TIME_REG, &pdu[1]);
	sys_put_be16(MB_TIME_WRITE_COUNT, &pdu[3]);
	pdu[5] = MB_TIME_WRITE_COUNT * 2;
	sys_put_be16((uint16_t)(sec >> 48), &pdu[6]);
	sys_put_be16((uint16_t)(sec >> 32), &pdu[8]);
	sys_put_be16((uint16_t)(sec >> 16), &pdu[10]);
	sys_put_be16((uint16_t)sec, &pdu[12]);
	sys_put_be16((uint16_t)(nsec >> 16), &pdu[14]);
	sys_put_be16((uint16_t)nsec, &pdu[16]);
	sys_put_be16(1, &pdu[18]);

	ret = mb_exchange(sock, unit, pdu, sizeof(pdu), response, sizeof(response),
			  &response_len);
	if (ret < 0) {
		return ret;
	}
	if (response_len != 5 || response[0] != 0x10 ||
	    sys_get_be16(&response[1]) != MB_TIME_REG ||
	    sys_get_be16(&response[3]) != MB_TIME_WRITE_COUNT) {
		return -EPROTO;
	}
	return 0;
}

static void modbus_worker(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	while (1) {
		struct mb_target peer;
		struct timeval timeout = {.tv_sec = MB_TIMEOUT_SEC};
		int sock;

		k_sem_take(&target_ready, K_FOREVER);
		k_mutex_lock(&target_lock, K_FOREVER);
		peer = target;
		k_mutex_unlock(&target_lock);

		while (peer.configured) {
			sock = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			if (sock >= 0) {
				(void)zsock_setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout,
						      sizeof(timeout));
				(void)zsock_setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout,
						      sizeof(timeout));
				if (zsock_connect(sock, (struct sockaddr *)&peer.addr,
					  sizeof(peer.addr)) == 0) {
					struct timespec server_time;
					int ret = read_server_time(sock, peer.unit, &server_time);

					if (ret < 0) {
						LOG_WRN("Modbus FC03 time read failed: %d", ret);
					} else if ((ret = sys_clock_settime(SYS_CLOCK_REALTIME, &server_time)) < 0) {
						LOG_WRN("Clock calibration failed: %d", ret);
					} else if ((ret = write_local_time(sock, peer.unit)) < 0) {
						LOG_WRN("FC16 time write failed: %d", ret);
					} else {
						char address[NET_IPV4_ADDR_LEN];

						net_addr_ntop(AF_INET, &peer.addr.sin_addr, address, sizeof(address));
						LOG_INF("Time synced with %s:%u unit %u", address,
							net_ntohs(peer.addr.sin_port), peer.unit);
					}
				} else {
					LOG_WRN("Modbus TCP connect failed: %d", errno);
				}
				zsock_close(sock);
			}

			k_sleep(MB_PERIOD);
			k_mutex_lock(&target_lock, K_FOREVER);
			peer = target;
			k_mutex_unlock(&target_lock);
		}
	}
}

static int cmd_mb_target(const struct shell *sh, size_t argc, char **argv)
{
	struct mb_target next = {0};
	unsigned long port = MB_PORT_DEFAULT;
	unsigned long unit = MB_UNIT_DEFAULT;

	if (argc < 3 || argc > 5 || strcmp(argv[1], "target") != 0) {
		shell_error(sh, "Usage: mb target <IPv4> [port] [unit]");
		return -EINVAL;
	}
	if (argc >= 4) {
		char *end;
		port = strtoul(argv[3], &end, 10);
		if (*end != '\0' || port == 0 || port > UINT16_MAX) {
			shell_error(sh, "Invalid TCP port");
			return -EINVAL;
		}
	}
	if (argc >= 5) {
		char *end;
		unit = strtoul(argv[4], &end, 10);
		if (*end != '\0' || unit == 0 || unit > 247) {
			shell_error(sh, "Unit must be 1..247");
			return -EINVAL;
		}
	}
	next.addr.sin_family = AF_INET;
	next.addr.sin_port = net_htons((uint16_t)port);
	if (net_addr_pton(AF_INET, argv[2], &next.addr.sin_addr) < 0) {
		shell_error(sh, "Invalid IPv4 address");
		return -EINVAL;
	}
	next.unit = (uint8_t)unit;
	next.configured = true;
	k_mutex_lock(&target_lock, K_FOREVER);
	target = next;
	k_mutex_unlock(&target_lock);
	k_sem_give(&target_ready);
	shell_print(sh, "Target set: %s:%lu unit %lu", argv[2], port, unit);
	return 0;
}

SHELL_CMD_REGISTER(mb, NULL, "Modbus TCP client target configuration", cmd_mb_target);

K_THREAD_DEFINE(mb_client_thread, MB_THREAD_STACK_SIZE, modbus_worker, NULL, NULL, NULL,
		K_PRIO_PREEMPT(8), 0, 0);

