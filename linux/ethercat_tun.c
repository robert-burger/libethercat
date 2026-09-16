/**
 * \file ethercat_tun.c
 *
 * \author Robert Burger <robert.burger@dlr.de>
 *
 * \date 2026-04-15
 *
 * \brief Tun network device for EtherCAT network device.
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

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/version.h>
#include <linux/etherdevice.h>
#include <linux/skbuff.h>
#include <linux/if_tun.h>
#include <linux/if.h>
#include <linux/device.h>
#include <linux/ip.h>
#include <linux/in.h>
#include <linux/inetdevice.h>

#include "ethercat_tun.h"
#include "ethercat_device.h"

#define DEVICE_NAME "ecat_tun"
#define MAJOR_NUM 240

// bound the rx_queue so an unread tun device cannot exhaust memory
#define TUN_RX_QUEUE_MAX 1000

static struct class *ethercat_tun_class;
static dev_t ethercat_tun_dev_num;
u16 ethercat_tun_dev_major;

// Base /16 network for tun device IPs (host order, 0xNNNNNNNN); device <minor>
// gets <base>.<minor>.1/24. Default 0x0AC19000 (172.25.0.0) -> 172.25.<minor>.1,
// matching the previous hardcoded value.
static u32 tun_ip_base = 0x0AC19000;
module_param(tun_ip_base, uint, 0444);
MODULE_PARM_DESC(tun_ip_base, "Base /16 network for tun device IPs as 0xNNNNNNNN (host order; default 0x0AC19000 = 172.25.0.0); device <minor> gets <base>.<minor>.1/24");

// forward declarations
static int tun_open(struct net_device *dev);
static int tun_stop(struct net_device *dev);
static netdev_tx_t tun_start_xmit(struct sk_buff *skb, struct net_device *dev);
static struct net_device_ops tun_net_ops;
// File Operations
static ssize_t ethercat_tun_chrdev_read(struct file *file, char __user *buf, size_t len, loff_t *off);
static ssize_t ethercat_tun_chrdev_write(struct file *file, const char __user *buf, size_t len, loff_t *off);
static int ethercat_tun_chrdev_open(struct inode *inode, struct file *file);
static int ethercat_tun_chrdev_release(struct inode *inode, struct file *file);
static unsigned int ethercat_tun_chrdev_poll(struct file *file, poll_table *wait);

// File Operations
ssize_t ethercat_tun_chrdev_read(struct file *file, char __user *buf, size_t len, loff_t *off)
{
    struct tun_dev *tun = file->private_data;
    struct sk_buff *skb;
    unsigned long flags;

    spin_lock_irqsave(&tun->rx_lock, flags);
    skb = skb_dequeue(&tun->rx_queue);
    spin_unlock_irqrestore(&tun->rx_lock, flags);
    if (!skb)
        return -EAGAIN;

    len = min(len, skb->len);
    if (copy_to_user(buf, skb->data, len)) {
        kfree_skb(skb);
        return -EFAULT;
    }

    kfree_skb(skb);
    return len;
}

ssize_t ethercat_tun_chrdev_write(struct file *file, const char __user *buf, size_t len, loff_t *off)
{
    struct tun_dev *tun = file->private_data;
    struct sk_buff *skb;
    unsigned char *tmp = NULL;

    if (len > ETH_FRAME_LEN)
        return -EINVAL;

    skb = alloc_skb(len, GFP_KERNEL);
    if (!skb)
        return -ENOMEM;

    tmp = skb_put(skb, len);
    if (copy_from_user(tmp, buf, len)) {
        kfree_skb(skb);
        return -EFAULT;
    }

    skb->dev = tun->dev;
    skb->pkt_type = PACKET_HOST;
    skb->protocol = eth_type_trans(skb, tun->dev);
    skb->ip_summed = CHECKSUM_NONE; // user-supplied data, checksums not verified

    netif_receive_skb(skb);

    return len;
}

unsigned int ethercat_tun_chrdev_poll(struct file *file, poll_table *wait)
{
    struct tun_dev *tun = file->private_data;
    unsigned int mask = 0;
    unsigned long flags;

    poll_wait(file, &tun->rx_wait, wait);

    // Check rx_queue for packets
    spin_lock_irqsave(&tun->rx_lock, flags);
    if (!skb_queue_empty(&tun->rx_queue)) {
        mask |= POLLIN | POLLRDNORM;  // data is available to be read.
    }
    spin_unlock_irqrestore(&tun->rx_lock, flags);

    return mask;
}

int ethercat_tun_chrdev_open(struct inode *inode, struct file *file)
{
    struct tun_dev *tun = container_of(inode->i_cdev, struct tun_dev, cdev);
    file->private_data = tun;
    return 0;
}

int ethercat_tun_chrdev_release(struct inode *inode, struct file *file)
{
    return 0;
}

// File Operations
static struct file_operations fops = {
    .owner = THIS_MODULE,
    .read = ethercat_tun_chrdev_read,
    .write = ethercat_tun_chrdev_write,
    .open = ethercat_tun_chrdev_open,
    .release = ethercat_tun_chrdev_release,
    .poll = ethercat_tun_chrdev_poll,
};

int tun_open(struct net_device *dev)
{
    netif_start_queue(dev);
    pr_info("EtherCAT-TUN-Device %s: opened\n", dev->name);
    return 0;
}

int tun_stop(struct net_device *dev)
{
    netif_stop_queue(dev);
    pr_info("EtherCAT-TUN-Device %s: stopped\n", dev->name);
    return 0;
}

netdev_tx_t tun_start_xmit(struct sk_buff *skb, struct net_device *dev)
{
    struct tun_dev *tun = *((struct tun_dev **)netdev_priv(dev));
    unsigned long flags;

    spin_lock_irqsave(&tun->rx_lock, flags);
    if (skb_queue_len(&tun->rx_queue) >= TUN_RX_QUEUE_MAX) {
        // queue full: drop, do not requeue (no NAPI/retry on this device)
        spin_unlock_irqrestore(&tun->rx_lock, flags);
        dev->stats.tx_dropped++;
        kfree_skb(skb);
        return NETDEV_TX_OK;
    }
    skb_queue_tail(&tun->rx_queue, skb);
    spin_unlock_irqrestore(&tun->rx_lock, flags);
    wake_up_interruptible(&tun->rx_wait);

    // Statistics
    dev->stats.tx_packets++;
    dev->stats.tx_bytes += skb->len;

    return NETDEV_TX_OK;
}

// Netdevice-Operations
static struct net_device_ops tun_net_ops = {
    .ndo_open = tun_open,
    .ndo_stop = tun_stop,
    .ndo_start_xmit = tun_start_xmit,
};

/**
 * @brief Create EtherCAT tun device
 *
 * @param[in]   tun_dev     Pointer to tun_dev structure.
 * @param[in]   minor       tun device minor number.
 * @param[in]   dev_addr    Device MAC address (6-Byte!!)
 * @return 0 on success, -1 on error.
 */
int ethercat_tun_device_create(struct tun_dev *tun_dev, int minor, const unsigned char *dev_addr)
{
    struct net_device *dev;
    struct ifreq ifr;
    struct net *net;
    int err;

    // Setze Namen
    snprintf(tun_dev->name, TUN_DEV_NAME_MAX_LENGTH, DEVICE_NAME "%d", minor);

    pr_info("EtherCAT-Tun-Device %s: creating\n", tun_dev->name);

    spin_lock_init(&tun_dev->rx_lock);
    tun_dev->minor = minor;

    // Initialisiere cdev
    cdev_init(&tun_dev->cdev, &fops);
    tun_dev->cdev.owner = THIS_MODULE;
    tun_dev->cdev.ops = &fops;
    err = cdev_add(&tun_dev->cdev, MKDEV(ethercat_tun_dev_major, minor), 1);
    if (err) {
        pr_err("EtherCAT-Tun-Device %s: error creating character device!\n", tun_dev->name);
        return err;
    }

    // Erstelle Device-Datei
    struct device *dev_node = device_create(ethercat_tun_class, NULL,
            MKDEV(ethercat_tun_dev_major, minor),
            tun_dev, DEVICE_NAME "%d", minor);
    if (IS_ERR(dev_node)) {
        pr_err("EtherCAT-Tun-Device %s: error creating device file!\n", tun_dev->name);
        err = PTR_ERR(dev_node);
        cdev_del(&tun_dev->cdev);
        return err;
    }

    init_waitqueue_head(&tun_dev->rx_wait);

    pr_info("EtherCAT-Tun-Device %s: characted device successfully created.\n", tun_dev->name);

    dev = alloc_netdev(sizeof(struct tun_dev *), tun_dev->name, NET_NAME_UNKNOWN, ether_setup);
    if (!dev) {
        pr_err("EtherCAT-Tun-Device %s: error creating net device\n", tun_dev->name);
        err = -ENOMEM;
        goto err_device_destroy;
    }

    pr_info("EtherCAT-Tun-Device %s: net device successfully created.\n", tun_dev->name);

    tun_dev->dev = dev;
    dev->netdev_ops = &tun_net_ops;
    *((struct tun_dev **)netdev_priv(dev)) = tun_dev;
    dev->priv_flags |= IFF_NO_QUEUE;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 15, 0)
    dev_addr_mod(tun_dev->dev, 0, dev_addr, ETH_ALEN);
#else
    memcpy((void *)dev->dev_addr, dev_addr, ETH_ALEN);
#endif

    // Initialize netdev and resources
    skb_queue_head_init(&tun_dev->rx_queue);
    err = register_netdev(dev);
    if (err) {
        free_netdev(dev);
        tun_dev->dev = NULL;
        goto err_device_destroy;
    }

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 8, 0)
    pr_info("EtherCAT-TUN-Device %s created (MAC: %pM)\n", dev->name, dev->dev_addr);

    // Set interface IP address.
    net = dev_net(dev);
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, dev->name, IFNAMSIZ - 1);
    struct sockaddr_in *addr = (struct sockaddr_in *)&ifr.ifr_addr;
    addr->sin_family = AF_INET;
    __be32 tun_ip = htonl((tun_ip_base & 0xFFFF0000) + (minor << 8) + 1); // <base/16>.<minor>.1
    addr->sin_addr.s_addr = tun_ip;
    err = fcn_devinet_ioctl(net, SIOCSIFADDR, &ifr);
    if (err) {
        pr_err("EtherCAT-TUN-Device %s: error setting IP address.\n", dev->name);
        goto err_free;
    }

    // Set netmask
    struct sockaddr_in *mask = (struct sockaddr_in *)&ifr.ifr_addr;
    mask->sin_family = AF_INET;
    mask->sin_addr.s_addr = htonl(0xFFFFFF00); // 255.255.255.0
    err = fcn_devinet_ioctl(net, SIOCSIFNETMASK, &ifr);
    if (err) {
        pr_err("EtherCAT-TUN-Device %s: error setting netmask.\n", dev->name);
        goto err_free;
    }

    // Activate interface
    ifr.ifr_flags = dev->flags | IFF_UP;
    err = fcn_devinet_ioctl(net, SIOCSIFFLAGS, &ifr);
    if (err) {
        pr_err("EtherCAT-TUN-Device %s: error activating interface.\n", dev->name);
        goto err_free;
    }

    pr_info("EtherCAT-TUN-Device %s: IP %pI4/24 set.\n", dev->name, &tun_ip);
#endif

    return 0;

err_free:
    unregister_netdev(dev);
    free_netdev(dev);
    tun_dev->dev = NULL;
err_device_destroy:
    device_destroy(ethercat_tun_class, MKDEV(ethercat_tun_dev_major, minor));
    cdev_del(&tun_dev->cdev);
    return err;
}

/**
 * @brief Destroy EtherCAT tun device
 *
 * @param[in]   tun_dev     Pointer to tun_dev structure.
 */
void ethercat_tun_device_destroy(struct tun_dev *tun_dev) {
    struct sk_buff *skb;
    unsigned long flags;

    // drop any frames still queued
    spin_lock_irqsave(&tun_dev->rx_lock, flags);
    while ((skb = skb_dequeue(&tun_dev->rx_queue)) != NULL) {
        kfree_skb(skb);
    }
    spin_unlock_irqrestore(&tun_dev->rx_lock, flags);

    // Entferne Netdevice
    if (tun_dev->dev != NULL) {
        unregister_netdev(tun_dev->dev);
        free_netdev(tun_dev->dev);
        tun_dev->dev = NULL;
    }

    // Entferne Device-Datei
    device_destroy(ethercat_tun_class, MKDEV(ethercat_tun_dev_major, tun_dev->minor));

    // Entferne cdev
    cdev_del(&tun_dev->cdev);
}


// EtherCAT-TUN-Device initialization
int ethercat_tun_init(void)
{
    int ret = 0;

    pr_info("EtherCAT-Tun-Device: initializing...\n");

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
    ethercat_tun_class = class_create(DEVICE_NAME);
#else
    ethercat_tun_class = class_create(THIS_MODULE, DEVICE_NAME);
#endif
    if (IS_ERR(ethercat_tun_class)) {
        pr_err("EtherCAT-Tun-Device: Error during class_create\n");
        ret = PTR_ERR(ethercat_tun_class);
        ethercat_tun_class = NULL;
        return ret;
    }

    // reserve new major number
    if ((ret = alloc_chrdev_region(&ethercat_tun_dev_num, 0, 10, DEVICE_NAME)) < 0) {
        pr_err("EtherCAT-Tun-Device: Error allocating char device region!\n");
        class_destroy(ethercat_tun_class);
        ethercat_tun_class = NULL;
        return ret;
    }

    ethercat_tun_dev_major = MAJOR(ethercat_tun_dev_num);

    pr_info("EtherCAT-Tun-Device: Done initializing.\n");
    return 0;
}

// EtherCAT-TUN-Device cleanup
void ethercat_tun_exit(void)
{
    int minor;

    // destroy any per-device nodes not already removed
    for (minor = 0; minor < 10; minor++) {
        device_destroy(ethercat_tun_class, MKDEV(ethercat_tun_dev_major, minor));
    }

    class_destroy(ethercat_tun_class);
    unregister_chrdev_region(ethercat_tun_dev_num, 10);

    pr_info("Modul removed\n");
}

