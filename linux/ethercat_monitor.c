/**
 * \file ethercat_monitor.c
 *
 * \author Robert Burger <robert.burger@dlr.de>
 *
 * \date 2026-04-15
 *
 * \brief Monitor network device for EtherCAT network device.
 *
 */

/*
 * This file is part of libethercat.
 *
 * libethercat is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * libethercat is distributed in the hope that 
 * it will be useful, but WITHOUT ANY WARRANTY; without even the implied 
 * warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with libethercat
 * If not, see <http://www.gnu.org/licenses/>.
 */

#include <linux/version.h>
#include <linux/cred.h>
#include <linux/capability.h>
#include <linux/rcupdate.h>

#include "ethercat_monitor.h"
#include "ethercat_device.h"

// Base /16 network for monitor device IPs (host order, 0xNNNNNNNN); device <minor>
// gets <base>.<minor>.1/24. Default 0x0AC18000 (172.24.0.0) -> 172.24.<minor>.1,
// matching the previous hardcoded value.
static u32 monitor_ip_base = 0x0AC18000;
module_param(monitor_ip_base, uint, 0444);
MODULE_PARM_DESC(monitor_ip_base, "Base /16 network for monitor device IPs as 0xNNNNNNNN (host order; default 0x0AC18000 = 172.24.0.0); device <minor> gets <base>.<minor>.1/24");

// forward declarations
static int ethercat_monitor_open(struct net_device *dev);
static int ethercat_monitor_stop(struct net_device *dev);
static netdev_tx_t ethercat_monitor_tx(struct sk_buff *skb, struct net_device *dev);
static void ethercat_monitor_get_stats64(struct net_device *dev, struct rtnl_link_stats64 *stats);

//! Open Callback
/*
 * Nothing to open here.
 */
int ethercat_monitor_open(struct net_device *dev) {
    struct monitor_dev *monitor_dev = *(struct monitor_dev **)netdev_priv(dev);
    monitor_dev->enabled = true;
    netif_start_queue(dev);
    return 0;
}

//! Close Callback
/*
 * Nothing to close here.
 */
int ethercat_monitor_stop(struct net_device *dev) {
    struct monitor_dev *monitor_dev = *(struct monitor_dev **)netdev_priv(dev);
    monitor_dev->enabled = false;
    netif_stop_queue(dev);
    return 0;
}

//! TX callback function
/*
 * Drop all frame someone wants to send to the monitor device from outside.
 */
netdev_tx_t ethercat_monitor_tx(struct sk_buff *skb, struct net_device *dev) {
    struct monitor_dev *monitor_dev = *(struct monitor_dev **)netdev_priv(dev);
    dev_kfree_skb(skb);
    monitor_dev->net_dev_stats.tx_dropped++;
    return NETDEV_TX_OK;
}

//! Get statistics callback
void ethercat_monitor_get_stats64(struct net_device *dev, struct rtnl_link_stats64 *stats) 
{
    struct monitor_dev *monitor_dev = *(struct monitor_dev **)netdev_priv(dev);

    // Fill stats from monitor driver's internal counters
    stats->rx_packets = monitor_dev->net_dev_stats.rx_packets;
    stats->tx_packets = monitor_dev->net_dev_stats.tx_packets;
    stats->rx_bytes   = monitor_dev->net_dev_stats.rx_bytes;
    stats->tx_bytes   = monitor_dev->net_dev_stats.tx_bytes;
    stats->tx_dropped = monitor_dev->net_dev_stats.tx_dropped;
    stats->rx_dropped = monitor_dev->net_dev_stats.rx_dropped;
}

//! Network device ops.
static const struct net_device_ops ethercat_monitor_netdev_ops = {
    .ndo_open = ethercat_monitor_open,
    .ndo_stop = ethercat_monitor_stop,
    .ndo_start_xmit = ethercat_monitor_tx,
    .ndo_get_stats64 = ethercat_monitor_get_stats64,
};

/**
 * @brief Creates an EtherCAT monitor device
 *
 * @param[in]   monitor_dev    Pointer to EtherCAT monitor device to create.
 * @param[in]   minor          Device minor number.
 * @return 0 on success, -1 on error.
 */
int ethercat_monitor_create(struct monitor_dev *monitor_dev, u16 minor) {
    int ret = 0, err = 0;
    char monitor_name[64];
    struct ifreq ifr;
    struct net *net;

    monitor_dev->enabled = false; 

    snprintf(&monitor_name[0], 64, "ecat_monitor%d", minor);
    if (!(monitor_dev->net_dev = alloc_netdev(sizeof(struct monitor_dev *), 
                    monitor_name, NET_NAME_UNKNOWN, ether_setup))) 
    {
        pr_err("EtherCAT-Monitor-Device %s: error allocating monitor device\n", monitor_name);
        ret = -1;
    }
    else
    {
        monitor_dev->net_dev->netdev_ops = &ethercat_monitor_netdev_ops;
        *((struct monitor_dev **)netdev_priv(monitor_dev->net_dev)) = monitor_dev;

        // set random MAC address
        eth_hw_addr_random(monitor_dev->net_dev);

        if ((ret = register_netdev(monitor_dev->net_dev))) {
            pr_err("EtherCAT-Monitor-Device %s: error registering monitor net device!\n", monitor_name);
            free_netdev(monitor_dev->net_dev);
            monitor_dev->net_dev = NULL;
            ret = -1;
        } else {
            netif_carrier_off(monitor_dev->net_dev);
            netif_stop_queue(monitor_dev->net_dev);
        }

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 8, 0)
        pr_info("EtherCAT-Monitor-Device %s: created (MAC: %pM)\n", 
                monitor_name, monitor_dev->net_dev->dev_addr);

        // Deactivate interface
        net = dev_net(monitor_dev->net_dev);
        memset(&ifr, 0, sizeof(ifr));
        strncpy(ifr.ifr_name, monitor_name, IFNAMSIZ - 1);
        struct sockaddr_in *addr = (struct sockaddr_in *)&ifr.ifr_addr;
        addr->sin_family = AF_INET;
        __be32 monitor_ip = htonl((monitor_ip_base & 0xFFFF0000) + (minor << 8) + 1); // <base/16>.<minor>.1
        addr->sin_addr.s_addr = monitor_ip;
        err = fcn_devinet_ioctl(net, SIOCSIFADDR, &ifr);
        if (err) {
            pr_err("EtherCAT-Monitor-Device %s: error setting IP address.\n", monitor_name);
        }

        // Set netmask
        struct sockaddr_in *mask = (struct sockaddr_in *)&ifr.ifr_addr;
        mask->sin_family = AF_INET;
        mask->sin_addr.s_addr = htonl(0xFFFFFF00); // 255.255.255.0
        err = fcn_devinet_ioctl(net, SIOCSIFNETMASK, &ifr);
        if (err) {
            pr_err("EtherCAT-Monitor-Device %s: error setting netmask.\n", monitor_name);
        }

        ifr.ifr_flags = monitor_dev->net_dev->flags & ~(IFF_UP | IFF_RUNNING);
        err = fcn_devinet_ioctl(net, SIOCSIFFLAGS, &ifr);
        if (err) {
            pr_err("EtherCAT-Monitor-Device %s: error deactivating interface.\n", monitor_name);
        }

        if (!err) {
            pr_info("EtherCAT-Monitor-Device %s: successfully deactivated monitor device.\n", monitor_name);
        }
#endif
    }

    memset(&monitor_dev->net_dev_stats, 0, sizeof(struct net_device_stats));

    return ret;
}

/** 
 * @brief Destroys an EtherCAT monitor device
 *
 * @param[in]   monitor_dev    Pointer to EtherCAT monitor device to destruct.
 */
void ethercat_monitor_destroy(struct monitor_dev *monitor_dev) {
    struct net_device *net_dev = monitor_dev->net_dev;
    if (net_dev != NULL) {
        unregister_netdev(net_dev);

        /* Publish NULL and wait for in-flight ethercat_monitor_frame()
         * RCU readers before freeing, so no one dereferences the
         * net_dev after free_netdev(). */
        rcu_assign_pointer(monitor_dev->net_dev, NULL);
        synchronize_rcu();

        free_netdev(net_dev);
    }
}

/**
 * @brief Send an EtherCAT frame to the monitor device
 *
 * @param[in]   monitor_dev Pointer to EtherCAT monitor device to destruct.
 * @param[in]   data        Pointer to memory containing the beginning of the EtherCAT frame.
 * @param[in]   datalen     Size of EtherCAT frame.
 */
void ethercat_monitor_frame(struct monitor_dev *monitor_dev, const uint8_t *data, size_t datalen) {
    struct sk_buff *skb = NULL;
    unsigned char *tmp = NULL;
    struct net_device *net_dev;

    if (!monitor_dev->enabled)
        return;

    /* Read the net_dev under RCU so we never dereference it after
     * ethercat_monitor_destroy() has freed it. */
    rcu_read_lock();
    net_dev = rcu_dereference(monitor_dev->net_dev);
    if (net_dev == NULL) {
        rcu_read_unlock();
        return;
    }

    skb = __netdev_alloc_skb(net_dev, ETH_FRAME_LEN, GFP_ATOMIC | __GFP_NOWARN | __GFP_NORETRY);
    if (skb == NULL) {
        monitor_dev->net_dev_stats.rx_dropped++;
        rcu_read_unlock();
        return;
    }

    tmp = skb_put(skb, datalen);
    memcpy(tmp, data, datalen);

    monitor_dev->net_dev_stats.rx_bytes += datalen;
    monitor_dev->net_dev_stats.rx_packets++;

    skb->dev = net_dev;
    skb->pkt_type = PACKET_LOOPBACK;
    skb->protocol = eth_type_trans(skb, net_dev);
    skb->ip_summed = CHECKSUM_UNNECESSARY;
    rcu_read_unlock();

    /* netif_receive_skb may sleep (process context); the net_dev is kept
     * alive by unregister_netdev's synchronize_net until it is freed. */
    if (netif_receive_skb(skb) != NET_RX_SUCCESS) {
        monitor_dev->net_dev_stats.rx_dropped++;
    }
}

/**
 * @brief En- or disable monitor device.
 *
 * @param[in]   monitor_dev Pointer to EtherCAT monitor device to destruct.
 * @param[in]   enable      Set to 0 to disable, otherwise enable.
 */
void ethercat_monitor_enable(struct monitor_dev *monitor_dev, unsigned int enable) {
    int err = 0;
    struct ifreq ifr;
    struct net *net;
    const struct cred *old_cred;
    struct cred *new_cred;

    if (monitor_dev->net_dev == NULL) {
        pr_err("EtherCAT-Monitor-Device: not created, cannot (de)activate.\n");
        return;
    }

    net = dev_net(monitor_dev->net_dev);
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, monitor_dev->net_dev->name, IFNAMSIZ - 1);
    ifr.ifr_flags = enable == 0 ?
        monitor_dev->net_dev->flags & ~(IFF_UP | IFF_RUNNING) :
        monitor_dev->net_dev->flags | IFF_UP;

    /* SIOCSIFFLAGS requires CAP_NET_ADMIN. Use a temporary credential
     * override for the duration of the ioctl instead of mutating the
     * caller's (possibly unprivileged, thread-shared) credential struct,
     * which the old cap_raise/cap_lower left elevated if anything went
     * wrong between the two. init_cred is not exported to modules, so
     * build a minimal cred with just CAP_NET_ADMIN raised. */
    new_cred = prepare_creds();
    if (!new_cred) {
        pr_err("EtherCAT-Monitor-Device %s: failed to allocate creds.\n", monitor_dev->net_dev->name);
        return;
    }
    cap_raise(new_cred->cap_effective, CAP_NET_ADMIN);
    cap_raise(new_cred->cap_permitted, CAP_NET_ADMIN);

    old_cred = override_creds(new_cred);
    err = fcn_devinet_ioctl(net, SIOCSIFFLAGS, &ifr);
    revert_creds(old_cred);
    put_cred(new_cred);

    if (err) {
        pr_err("EtherCAT-Monitor-Device %s: error (de)activating interface -> %d.\n", monitor_dev->net_dev->name, err);
    } else {
        pr_info("EtherCAT-Monitor-Device %s: successfully (de)activated monitor device.\n", monitor_dev->net_dev->name);
    }
}
