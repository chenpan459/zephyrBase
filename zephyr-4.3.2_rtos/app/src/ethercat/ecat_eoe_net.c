/* SPDX-License-Identifier: Apache-2.0 */
#include "ecat_eoe_net.h"
#include "ecat_lan9252.h"
#include <errno.h>
#include <string.h>

#if defined(CONFIG_APP_ECAT_EOE_NET)
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/atomic.h>

static struct {
	struct net_if *iface;
	uint8_t mac[6], tx[ECAT_EOE_MAX_FRAME];
	atomic_t configured, online;
} eoe_net;
K_MUTEX_DEFINE(eoe_tx_lock);

static void interface_init(struct net_if *iface)
{
	eoe_net.iface = iface;
	net_if_set_link_addr(iface, eoe_net.mac, sizeof(eoe_net.mac), NET_LINK_ETHERNET);
	ethernet_init(iface);
	net_if_carrier_off(iface);
}

static int send_frame(const struct device *device, struct net_pkt *packet)
{
	ARG_UNUSED(device);
	size_t length = net_pkt_get_len(packet);

	if (!atomic_get(&eoe_net.configured) || !atomic_get(&eoe_net.online)) {
		return -ENETDOWN;
	}
	if (length < 14 || length > sizeof(eoe_net.tx)) {
		return -EMSGSIZE;
	}
	if (k_mutex_lock(&eoe_tx_lock, K_NO_WAIT) != 0) {
		return -EAGAIN;
	}
	net_pkt_cursor_init(packet);
	int ret = net_pkt_read(packet, eoe_net.tx, length);

	if (ret == 0) {
		ret = ecat_lan9252_send_ethernet(eoe_net.tx, length);
	}
	k_mutex_unlock(&eoe_tx_lock);
	return ret == -EBUSY ? -EAGAIN : ret;
}

static enum ethernet_hw_caps capabilities(const struct device *device)
{
	ARG_UNUSED(device);
	return 0; /* IP/TCP/UDP 由 Zephyr 处理，不声明硬件卸载能力。 */
}

static const struct ethernet_api api = {
	.iface_api.init = interface_init,
	.get_capabilities = capabilities,
	.send = send_frame,
};

ETH_NET_DEVICE_INIT(ecat_eoe, "ecat_eoe", NULL, NULL, NULL, NULL,
	CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &api, NET_ETH_MTU);

int ecat_eoe_net_configure(const uint8_t mac[6])
{
	if (mac == NULL || (mac[0] & 1U) != 0 ||
	    memcmp(mac, (uint8_t[6]){0}, 6) == 0) {
		return -EINVAL;
	}
	if (atomic_get(&eoe_net.online)) {
		return -EBUSY;
	}
	if (eoe_net.iface == NULL) {
		return -ENODEV;
	}
	memcpy(eoe_net.mac, mac, 6);
	net_if_set_link_addr(eoe_net.iface, eoe_net.mac, 6, NET_LINK_ETHERNET);
	atomic_set(&eoe_net.configured, 1);
	return 0;
}

void ecat_eoe_net_set_link(bool online)
{
	if (!atomic_get(&eoe_net.configured)) {
		return;
	}
	if (atomic_set(&eoe_net.online, online ? 1 : 0) == (online ? 1 : 0)) {
		return;
	}
	if (online) {
		(void)net_if_up(eoe_net.iface);
		net_if_carrier_on(eoe_net.iface);
	} else {
		net_if_carrier_off(eoe_net.iface);
	}
}

int ecat_eoe_net_receive(void *context, const uint8_t *frame, size_t length)
{
	ARG_UNUSED(context);
	if (frame == NULL || length < 14 || length > ECAT_EOE_MAX_FRAME) {
		return -EINVAL;
	}
	if (!atomic_get(&eoe_net.configured) || !atomic_get(&eoe_net.online)) {
		return -ENETDOWN;
	}
	struct net_pkt *packet = net_pkt_rx_alloc_with_buffer(eoe_net.iface, length,
		AF_UNSPEC, 0, K_NO_WAIT);

	if (packet == NULL) {
		return -ENOBUFS;
	}
	int ret = net_pkt_write(packet, frame, length);

	if (ret == 0) {
		ret = net_recv_data(eoe_net.iface, packet);
	}
	if (ret < 0) {
		net_pkt_unref(packet);
	}
	return ret;
}
#else
int ecat_eoe_net_configure(const uint8_t mac[6])
{
	(void)mac;
	return -ENOTSUP;
}
int ecat_eoe_net_receive(void *context, const uint8_t *frame, size_t length)
{
	(void)context;
	(void)frame;
	(void)length;
	return -ENOTSUP;
}
void ecat_eoe_net_set_link(bool online)
{
	(void)online;
}
#endif
