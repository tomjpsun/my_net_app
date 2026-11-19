#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/dhcpv4.h>
#include <zephyr/usb/usb_device.h>
#include <zephyr/drivers/uart.h>
#include "modbus_tcp_slave.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

static struct net_mgmt_event_callback dhcp_cb;

static void dhcp_event_handler(struct net_mgmt_event_callback *cb,
                               uint64_t mgmt_event,
                               struct net_if *iface)
{
    LOG_INF("dhcp event 0x%llx", (unsigned long long)mgmt_event);

    if (mgmt_event == NET_EVENT_IPV4_DHCP_BOUND) {
        char buf[NET_IPV4_ADDR_LEN];
        struct net_if_ipv4 *ipv4 = iface->config.ip.ipv4;

        int ret = modbus_slave_start(CONFIG_MB_TCP_SLAVE_UNIT);

        if (ret < 0) {
            LOG_ERR("Modbus slave start failed: %d", ret);
        } else {
            LOG_INF("Modbus TCP slave started (port %d unit %d)",
                    CONFIG_MB_TCP_SLAVE_PORT, CONFIG_MB_TCP_SLAVE_UNIT);
        }

        if (!ipv4) {
            return;
        }

        LOG_INF("DHCP bound! IP: %s",
                net_addr_ntop(AF_INET,
                              &ipv4->unicast[0].ipv4.address.in_addr,
                              buf, sizeof(buf)));
    }
}

int main(void)
{
    const struct device *usb_uart = DEVICE_DT_GET_ONE(zephyr_cdc_acm_uart);
    struct net_if *iface;

    if (device_is_ready(usb_uart)) {
        usb_enable(NULL);
        k_msleep(1000);
    }

    LOG_INF("=== DM9051 Starting ===");

    iface = net_if_get_default();
    if (!iface) {
        LOG_ERR("No network interface found!");
        return -1;
    }

    net_mgmt_init_event_callback(&dhcp_cb, dhcp_event_handler,
                                 NET_EVENT_IPV4_DHCP_BOUND);
    net_mgmt_add_event_callback(&dhcp_cb);

    net_dhcpv4_start(iface);
    LOG_INF("DHCPv4 started, waiting for IP...");

    /* Poll-based fallback: the DHCP BOUND mgmt event has been observed to
     * not fire on cold boot, so also start the slave once an IPv4 address
     * exists. modbus_slave_start() is idempotent. */
    bool slave_started = false;

    while (1) {
        if (!slave_started) {
            struct net_if_ipv4 *ipv4 = iface->config.ip.ipv4;

            if (ipv4 && ipv4->unicast[0].ipv4.addr_type == NET_ADDR_DHCP &&
                !net_ipv4_is_addr_unspecified(&ipv4->unicast[0].ipv4.address.in_addr)) {
                int ret = modbus_slave_start(CONFIG_MB_TCP_SLAVE_UNIT);

                if (ret == 0) {
                    slave_started = true;
                    LOG_INF("Modbus TCP slave started (port %d unit %d)",
                            CONFIG_MB_TCP_SLAVE_PORT, CONFIG_MB_TCP_SLAVE_UNIT);
                }
            }
        }
        k_msleep(2000);
    }
    return 0;
}
