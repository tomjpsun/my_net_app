/*
 * Modbus TCP Slave (Pico / DM9051)
 *
 * 角色：ESP32-P4 (basic6) 是 Modbus TCP master，本 Pico 是 RTC/PTP 校時 slave。
 * 契約與 mb_tcp_slave (ESP32-C6) 一致：
 *   FC16 -> 40208~40214 (sync_seconds u64 BE, sync_nanosec u32 BE, trigger)
 *   FC03 -> 40208~40213 (即時時間), 40200~40214 其他狀態欄
 *   master 寫入 trigger=1 後，slave 鎖定該時間並清除 trigger；
 *   master FC03 輪詢直到 trigger 清除，代表時間已鎖定。
 *
 * 補齊 ptp_modbus_registers_t（40200~40241, offset 200）與
 * sys_cmd 區（40900~40901, offset 900）的完整暫存器映射，
 * 未支援欄位保留唯讀 0，避免 master 探測越界。
 */

#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/hostname.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/clock.h>

LOG_MODULE_REGISTER(modbus_tcp_slave, LOG_LEVEL_INF);

#define MB_PORT_DEFAULT		502
#define MB_UNIT_DEFAULT		1
#define MB_PTP_REG_OFFSET	200	/* 40200 */
#define MB_PTP_REG_COUNT	42	/* 40200..40241 */
#define MB_SYNC_REG_OFFSET	208	/* 40208 */
#define MB_SYNC_REG_COUNT	7	/* 40208..40214 */
#define MB_TIME_REG_COUNT	6	/* 40208..40213 */
#define MB_CMD_REG_OFFSET	900	/* 40900 */
#define MB_CMD_REG_COUNT	2	/* 40900..40901 */
#define MB_MAX_READ		125
#define MB_MAX_WRITE		123
#define MB_BACKLOG		2
#define MB_THREAD_STACK_SIZE	3072

/* PTP 狀態 (40200) */
#define PTP_STATUS_LISTENING	1
#define PTP_STATUS_SLAVE_LOCKED	2

static uint16_t ptp_regs[MB_PTP_REG_COUNT];
static uint16_t cmd_regs[MB_CMD_REG_COUNT];
static uint8_t unit_id = MB_UNIT_DEFAULT;
static uint16_t listen_port = MB_PORT_DEFAULT;
static bool slave_enabled;

K_MUTEX_DEFINE(reg_lock);
K_MUTEX_DEFINE(state_lock);

/* 背景刷新 40208~40213 為本機 RTC 時間（master 隨時 FC03 讀取） */
static void update_time_regs(void)
{
	struct timespec ts;
	uint64_t sec;
	uint32_t nsec;

	if (sys_clock_gettime(SYS_CLOCK_REALTIME, &ts) < 0 || ts.tv_sec < 0) {
		return;
	}
	sec = (uint64_t)ts.tv_sec;
	nsec = (uint32_t)ts.tv_nsec;

	k_mutex_lock(&reg_lock, K_FOREVER);
	/* sync_seconds[] 為 u64 Big-Endian，暫存器陣列為 host byte order 的
	 * BE 半字組：regs[0]=sec[63:48] ... regs[3]=sec[15:0] */
	ptp_regs[8] = (uint16_t)(sec >> 48);
	ptp_regs[9] = (uint16_t)(sec >> 32);
	ptp_regs[10] = (uint16_t)(sec >> 16);
	ptp_regs[11] = (uint16_t)sec;
	ptp_regs[12] = (uint16_t)(nsec >> 16);
	ptp_regs[13] = (uint16_t)nsec;
	k_mutex_unlock(&reg_lock);
}

static void apply_time_sync(uint64_t sec, uint32_t nsec)
{
	struct timespec ts = {
		.tv_sec = (time_t)sec,
		.tv_nsec = (long)nsec,
	};
	int ret = sys_clock_settime(SYS_CLOCK_REALTIME, &ts);

	if (ret < 0) {
		LOG_WRN("Clock set failed: %d", ret);
		return;
	}
	LOG_INF("[RTC_SYNC] locked epoch %llu s %u ns", (unsigned long long)sec, nsec);
}

/* 處理一份 Modbus TCP PDU，回填回應 PDU；回傳回應長度，負值=不回應（直接關閉）。 */
static int handle_pdu(const uint8_t *pdu, size_t pdu_len, uint8_t *resp, size_t resp_cap)
{
	uint8_t fc;
	uint16_t reg_addr;
	uint16_t reg_count;
	bool is_write;

	if (pdu_len < 5) {
		return -EINVAL;
	}
	fc = pdu[0];
	is_write = (fc == 0x10);
	if (fc != 0x03 && !is_write) {
		/* 不支援的功能碼 -> exception 0x01 */
		resp[0] = fc | 0x80;
		resp[1] = 0x01;
		return 2;
	}

	reg_addr = sys_get_be16(&pdu[1]);
	reg_count = sys_get_be16(&pdu[3]);

	if (is_write) {
		size_t byte_cnt;

		if (pdu_len < 6) {
			return -EINVAL;
		}
		byte_cnt = pdu[5];
		if (reg_count < 1 || reg_count > MB_MAX_WRITE ||
		    byte_cnt != reg_count * 2 || pdu_len < 6 + byte_cnt) {
			resp[0] = fc | 0x80;
			resp[1] = 0x03;
			return 2;
		}

		/* master 寫 40200 起 15 regs（含時間與 trigger）；整段寫入 ptp_regs */
		if (reg_addr >= MB_PTP_REG_OFFSET &&
		    reg_addr + reg_count <= MB_PTP_REG_OFFSET + MB_PTP_REG_COUNT) {
			uint64_t sec;
			uint32_t nsec;
			uint16_t trigger = 0;

			k_mutex_lock(&reg_lock, K_FOREVER);
			for (uint16_t i = 0; i < reg_count; i++) {
				uint16_t val = sys_get_be16(&pdu[6 + i * 2]);

				ptp_regs[reg_addr - MB_PTP_REG_OFFSET + i] = val;
			}
			sec = ((uint64_t)ptp_regs[8] << 48) |
			      ((uint64_t)ptp_regs[9] << 32) |
			      ((uint64_t)ptp_regs[10] << 16) |
			      (uint64_t)ptp_regs[11];
			nsec = ((uint32_t)ptp_regs[12] << 16) | ptp_regs[13];
			trigger = ptp_regs[14];
			k_mutex_unlock(&reg_lock);

			if (trigger == 1) {
				apply_time_sync(sec, nsec);
				k_mutex_lock(&reg_lock, K_FOREVER);
				/* 清除 trigger (軟體握手)，回報已鎖定 */
				ptp_regs[MB_SYNC_REG_OFFSET - MB_PTP_REG_OFFSET + 6] = 0;
				ptp_regs[0] = PTP_STATUS_SLAVE_LOCKED;
				k_mutex_unlock(&reg_lock);
			}
		} else if (reg_addr >= MB_CMD_REG_OFFSET &&
			   reg_addr + reg_count <= MB_CMD_REG_OFFSET + MB_CMD_REG_COUNT) {
			/* 40900~40901：保留區，接受但不動作 */
		} else {
			resp[0] = fc | 0x80;
			resp[1] = 0x02;
			return 2;
		}

		/* FC16 正常回應：echo addr + count */
		resp[0] = fc;
		sys_put_be16(reg_addr, &resp[1]);
		sys_put_be16(reg_count, &resp[3]);
		return 5;
	}

	/* FC03 讀取 */
	if (reg_count < 1 || reg_count > MB_MAX_READ) {
		resp[0] = fc | 0x80;
		resp[1] = 0x03;
		return 2;
	}
	if (reg_addr >= MB_CMD_REG_OFFSET &&
	    reg_addr + reg_count <= MB_CMD_REG_OFFSET + MB_CMD_REG_COUNT) {
		/* 40900 區讀取 */
		resp[0] = fc;
		resp[1] = (uint8_t)(reg_count * 2);
		k_mutex_lock(&reg_lock, K_FOREVER);
		for (uint16_t i = 0; i < reg_count; i++) {
			uint16_t val = cmd_regs[reg_addr - MB_CMD_REG_OFFSET + i];

			sys_put_be16(val, &resp[2 + i * 2]);
		}
		k_mutex_unlock(&reg_lock);
		return 2 + reg_count * 2;
	}
	if (reg_addr >= MB_PTP_REG_OFFSET &&
	    reg_addr + reg_count <= MB_PTP_REG_OFFSET + MB_PTP_REG_COUNT) {
		/* FC03 讀取前刷新時間暫存器（JIT 模式） */
		update_time_regs();
		resp[0] = fc;
		resp[1] = (uint8_t)(reg_count * 2);
		k_mutex_lock(&reg_lock, K_FOREVER);
		for (uint16_t i = 0; i < reg_count; i++) {
			uint16_t val = ptp_regs[reg_addr - MB_PTP_REG_OFFSET + i];

			sys_put_be16(val, &resp[2 + i * 2]);
		}
		k_mutex_unlock(&reg_lock);
		return 2 + reg_count * 2;
	}

	resp[0] = fc | 0x80;
	resp[1] = 0x02;
	return 2;
}

static void handle_client(int fd)
{
	uint8_t mbap[7];
	uint8_t pdu[1 + 2 + 2 + 1 + MB_MAX_WRITE * 2];
	uint8_t resp[260];

	while (1) {
		struct timeval tv = { .tv_sec = 5 };
		size_t got = 0;
		uint16_t tid, proto, len;
		uint8_t unit;
		int ret;

		(void)zsock_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		while (got < sizeof(mbap)) {
			ret = zsock_recv(fd, &mbap[got], sizeof(mbap) - got, 0);
			if (ret <= 0) {
				goto out;
			}
			got += (size_t)ret;
		}
		tid = sys_get_be16(&mbap[0]);
		proto = sys_get_be16(&mbap[2]);
		len = sys_get_be16(&mbap[4]);
		unit = mbap[6];
		if (proto != 0 || len < 2 || len - 1 > sizeof(pdu)) {
			goto out;
		}
		got = 0;
		while (got < len - 1) {
			ret = zsock_recv(fd, &pdu[got], len - 1 - got, 0);
			if (ret <= 0) {
				goto out;
			}
			got += (size_t)ret;
		}

		/* 只服務已設定的 unit id 或 0xFF 廣播 */
		if (unit != unit_id && unit != 0xFF) {
			/* 依實作慣例：TCP 忽略 unit 不符，仍回應避免 master 卡住 */
		}

		int resp_len = handle_pdu(pdu, got, resp, sizeof(resp));

		if (resp_len < 0) {
			goto out;
		}
		/* 回應 MBAP：echo tid, proto=0, len=1+resp_len, unit */
		uint8_t mbap_out[7];

		sys_put_be16(tid, &mbap_out[0]);
		sys_put_be16(0, &mbap_out[2]);
		sys_put_be16((uint16_t)(1 + resp_len), &mbap_out[4]);
		mbap_out[6] = unit;
		{
			uint8_t out[7 + sizeof(resp)];
			size_t total = 0;

			memcpy(out, mbap_out, 7);
			total = 7;
			memcpy(&out[7], resp, (size_t)resp_len);
			total += (size_t)resp_len;
			size_t sent = 0;

			while (sent < total) {
				ret = zsock_send(fd, &out[sent], total - sent, 0);
				if (ret <= 0) {
					goto out;
				}
				sent += (size_t)ret;
			}
		}
	}
out:
	zsock_close(fd);
}

static void slave_worker(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	while (1) {
		if (!slave_enabled) {
			k_sleep(K_SECONDS(1));
			continue;
		}

		struct sockaddr_in addr = { 0 };
		int lfd;

		addr.sin_family = AF_INET;
		addr.sin_port = net_htons(listen_port);
		addr.sin_addr.s_addr = INADDR_ANY;

		lfd = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (lfd < 0) {
			LOG_ERR("socket failed: %d", errno);
			k_sleep(K_SECONDS(2));
			continue;
		}
		int one = 1;

		(void)zsock_setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		if (zsock_bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
		    zsock_listen(lfd, MB_BACKLOG) < 0) {
			LOG_ERR("bind/listen failed: %d", errno);
			zsock_close(lfd);
			k_sleep(K_SECONDS(2));
			continue;
		}

		LOG_INF("Modbus TCP slave listening on port %u unit %u", listen_port, unit_id);

		while (slave_enabled) {
			struct sockaddr_in peer;
			socklen_t peer_len = sizeof(peer);
			int cfd = zsock_accept(lfd, (struct sockaddr *)&peer, &peer_len);
			char ip[NET_IPV4_ADDR_LEN];

			if (cfd < 0) {
				if (errno != EAGAIN && errno != EWOULDBLOCK) {
					LOG_WRN("accept failed: %d", errno);
					k_sleep(K_MSEC(100));
				}
				continue;
			}
			net_addr_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
			LOG_INF("master connected from %s", ip);
			handle_client(cfd);
			LOG_INF("master disconnected");
		}
		zsock_close(lfd);
	}
}

K_THREAD_DEFINE(slave_thread, MB_THREAD_STACK_SIZE, slave_worker, NULL, NULL, NULL,
		K_PRIO_PREEMPT(7), 0, 0);

/* 背景每秒刷新 40208~40213（periodic cache mode） */
static void refresh_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	while (1) {
		update_time_regs();
		k_sleep(K_MSEC(200));
	}
}

K_THREAD_DEFINE(refresh_tid, 1024, refresh_thread, NULL, NULL, NULL,
		K_PRIO_PREEMPT(9), 0, 0);

static void setup_hostname(void)
{
	struct net_if *iface = net_if_get_default();
	struct net_linkaddr *ll;
	char host[32];

	if (iface == NULL) {
		return;
	}
	ll = net_if_get_link_addr(iface);
	if (ll != NULL && ll->addr != NULL && ll->len == 6) {
		/* 40222~40224: MAC (RO)，與 C6 slave 契約一致 */
		k_mutex_lock(&reg_lock, K_FOREVER);
		ptp_regs[22] = ((uint16_t)ll->addr[0] << 8) | ll->addr[1];
		ptp_regs[23] = ((uint16_t)ll->addr[2] << 8) | ll->addr[3];
		ptp_regs[24] = ((uint16_t)ll->addr[4] << 8) | ll->addr[5];
		ptp_regs[20] = unit_id;	/* 40220: slave UID */
		ptp_regs[21] = 0;	/* 40221: mDNS hostname mode = MAC 後三碼 */
		ptp_regs[1] = PTP_STATUS_LISTENING;
		k_mutex_unlock(&reg_lock);

		snprintf(host, sizeof(host), "mb-tcp-slave-%02x%02x%02x",
			 ll->addr[3], ll->addr[4], ll->addr[5]);
		net_hostname_set(host, strlen(host));
		LOG_INF("hostname set to %s", host);
	}
}

int modbus_slave_start(uint8_t unit)
{
	if (unit < 1 || unit > 247) {
		return -EINVAL;
	}
	unit_id = unit;
	setup_hostname();
	k_mutex_lock(&state_lock, K_FOREVER);
	slave_enabled = true;
	k_mutex_unlock(&state_lock);
	return 0;
}

static int cmd_mb_slave(const struct shell *sh, size_t argc, char **argv)
{
	if (argc >= 2 && strcmp(argv[1], "start") == 0) {
		uint8_t u = MB_UNIT_DEFAULT;

		if (argc >= 3) {
			char *end;
			unsigned long v = strtoul(argv[2], &end, 10);

			if (*end != '\0' || v < 1 || v > 247) {
				shell_error(sh, "unit must be 1..247");
				return -EINVAL;
			}
			u = (uint8_t)v;
		}
		int ret = modbus_slave_start(u);

		if (ret < 0) {
			return ret;
		}
		shell_print(sh, "Modbus TCP slave started on port %u unit %u",
			    listen_port, unit_id);
		return 0;
	}
	if (argc >= 2 && strcmp(argv[1], "stop") == 0) {
		k_mutex_lock(&state_lock, K_FOREVER);
		slave_enabled = false;
		k_mutex_unlock(&state_lock);
		shell_print(sh, "Modbus TCP slave stopped");
		return 0;
	}
	shell_print(sh, "Usage: mb_slave start [unit] | stop");
	return 0;
}

SHELL_CMD_REGISTER(mb_slave, NULL, "Modbus TCP slave control", cmd_mb_slave);
