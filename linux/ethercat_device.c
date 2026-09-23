/**
 * \file ethercat_device.h
 *
 * \author Robert Burger <robert.burger@dlr.de>
 *
 * \date 2023-03-23
 *
 * \brief Character device for EtherCAT network device.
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

#include "ethercat_device.h"
#include "ethercat_device_ioctl.h"

#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/errno.h>
#include <linux/types.h>
#include <linux/fcntl.h>
#include <linux/version.h>
#include <linux/cdev.h>
#include <linux/slab.h>
#include <linux/skbuff.h>
#include <linux/netdevice.h>

#include <linux/ethtool.h>

MODULE_AUTHOR("Robert Burger <robert.burger@dlr.de>");
MODULE_DESCRIPTION("ethercat char device driver");
MODULE_LICENSE("GPL");

#define ETH_FRAME_LEN_PAGE_SIZE \
    (((ETH_FRAME_LEN) + (PAGE_SIZE) - 1) / (PAGE_SIZE)) * (PAGE_SIZE)

int ecat_skb_buffers = 256;
module_param(ecat_skb_buffers, int, 0644);
MODULE_PARM_DESC(ecat_skb_buffers, "Number of sk_buff allocated during device create for send and receive.");

// forward declarations
int  ethercat_init(void);
void ethercat_exit(void);

static int          ethercat_device_open   (struct inode *inode, struct file *file);
static int          ethercat_device_release(struct inode *inode, struct file *file);
static ssize_t      ethercat_device_read   (struct file *filp, char *buff, size_t len, loff_t *off);
static ssize_t      ethercat_device_write  (struct file *filp, const char *buff, size_t len, loff_t *off);
static unsigned int ethercat_device_poll   (struct file *filp, poll_table *wait);
static long         ethercat_device_unlocked_ioctl(struct file *file, unsigned int num, unsigned long params);
static int          ethercat_device_netdev_do_ioctl(struct ethercat_device *ecat_dev, struct ifreq *ifr, int cmd);
static int          dummy_fcn_devinet_ioctl(struct net *net, unsigned int cmd, struct ifreq *ifr);

static struct file_operations ethercat_device_fops = {
    .open           = ethercat_device_open,
    .release        = ethercat_device_release,
    .read           = ethercat_device_read,
    .write          = ethercat_device_write,
    .unlocked_ioctl = ethercat_device_unlocked_ioctl,
    .poll           = ethercat_device_poll
};

static dev_t ecat_chr_dev;
struct class *ecat_chr_class;
u16 ecat_chr_major = 0;
atomic_t ecat_chr_minor = ATOMIC_INIT(0);
u16 ecat_chr_cnt   = 10;

//#define MODULE_DEBUG
#ifdef MODULE_DEBUG
#define DBG_BUF_SIZE    4096
static char debug_buf[DBG_BUF_SIZE];

#define debug_pr_info(...) pr_info(__VA_ARGS__)
#define debug_printk(...) printk(__VA_ARGS__)
#define debug_print_frame(msg, buf, buflen) {    \
    print_hex_dump_bytes(msg, DUMP_PREFIX_NONE, buf, buflen); }
#else
#define debug_pr_info(...)
#define debug_printk(...)
#define debug_print_frame(msg, buf, buflen)
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 8, 0)
#include <linux/kprobes.h>
static struct kprobe kp = {
    .symbol_name = "kallsyms_lookup_name"
};

typedef unsigned long (*kallsyms_lookup_name_t)(const char *name);
kallsyms_lookup_name_t fcn_kallsyms_lookup_name;
#endif

int dummy_fcn_devinet_ioctl(struct net *net, unsigned int cmd, struct ifreq *ifr) { return -ENOTSUPP; }
fcn_devinet_ioctl_t fcn_devinet_ioctl = &dummy_fcn_devinet_ioctl;

//================================================================================================
//                                    ethercat device stuff
//

//! \brief EtherCAT device initialization.
/*!
 * \return 0 on success
 */
static int ethercat_device_init(void) {
    int ret = 0;

    // create driver class and character devices
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
    ecat_chr_class = class_create("ecat");
#else
    ecat_chr_class = class_create(THIS_MODULE, "ecat");
#endif
    if (IS_ERR(ecat_chr_class)) {
        pr_err("EtherCAT-Char-Device: class_create failed\n");
        ret = PTR_ERR(ecat_chr_class);
        ecat_chr_class = NULL;
        return ret;
    }

    if ((ret = alloc_chrdev_region(&ecat_chr_dev, 0, ecat_chr_cnt, "ecat")) < 0) {
        pr_err("EtherCAT-Char-Device: cannot obtain major nr!\n");
        class_destroy(ecat_chr_class);
        ecat_chr_class = NULL;
        return ret;
    }

    // get major and minor
    ecat_chr_major = MAJOR(ecat_chr_dev);

    debug_pr_info("allocated major nr: %d\n", ecat_chr_major);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 8, 0)
    // kallsyms_lookup_name() is not exported since 5.8, so we probe it to get its
    // address, then use it to resolve the non-exported devinet_ioctl() by name.
    // If any step fails we keep the dummy (IP config / IFUP unavailable, logged).
    if (register_kprobe(&kp) != 0) {
        pr_warn("EtherCAT-Char-Device: kprobe on kallsyms_lookup_name failed; devinet_ioctl unavailable.\n");
    } else {
        fcn_kallsyms_lookup_name = (kallsyms_lookup_name_t)kp.addr;
        unregister_kprobe(&kp);

        fcn_devinet_ioctl_t fcn_tmp = NULL;

        if (fcn_kallsyms_lookup_name) { fcn_tmp = (fcn_devinet_ioctl_t)fcn_kallsyms_lookup_name("devinet_ioctl"); }
        if (fcn_tmp) {
            pr_info("EtherCAT-Tun-Device: Success getting func pointer for \"devinet_ioctl\".\n");
            fcn_devinet_ioctl = fcn_tmp;
        } else {
            pr_warn("EtherCAT-Tun-Device: Failed getting func pointer for \"devinet_ioctl\". Setting IP and bringing tun inferface UP not available.\n");
        }
    }
#endif

    ret = ethercat_tun_init();
    if (ret) {
        pr_err("EtherCAT-Char-Device: tun init failed (%d)\n", ret);
        unregister_chrdev_region(ecat_chr_dev, ecat_chr_cnt);
        class_destroy(ecat_chr_class);
        ecat_chr_class = NULL;
        return ret;
    }

    return 0;
}

//! \brief EtherCAT device destruction.
/*!
 * \return 0 on success
 */
static int ethercat_device_exit(void) {
    ethercat_tun_exit();

    // unregister the allocated region and character device class
    unregister_chrdev_region(ecat_chr_dev, ecat_chr_cnt);
    class_destroy(ecat_chr_class);

    debug_pr_info("removed.\n");

    return 0;
}

struct ethercat_device *ethercat_device_create(struct net_device *net_dev) {
    struct ethercat_device *ecat_dev;
    int ret = 0;
    unsigned i = 0;
    char old_name[IFNAMSIZ];

    pr_info("EtherCAT-Char-Device: creating.\n");

    ecat_dev = kzalloc(sizeof(struct ethercat_device), GFP_KERNEL);
    if (!ecat_dev) {
        pr_err("error allocating EtherCAT device\n");
        return NULL;
    }

    ecat_dev->net_dev = net_dev;
    ecat_dev->link_state = 0;
    ecat_dev->minor = atomic_fetch_inc(&ecat_chr_minor);
    ecat_dev->rx_timeout_ns = 1000000; /* 1 ms default; user-tunable via SET_POLLING_RX_TIMEOUT */

    // init before cdev_add(): the device must not be openable before the
    // single-open lock is valid
    mutex_init(&ecat_dev->open_lock);

    // remember the original name so we can restore it on failure (the
    // driver may register the netdev as a normal interface afterwards)
    snprintf(old_name, sizeof(old_name), "%s", net_dev->name);

    cdev_init(&ecat_dev->cdev, &ethercat_device_fops);
    ecat_dev->cdev.owner  = THIS_MODULE;
    ecat_dev->cdev.ops    = &ethercat_device_fops;
    if ((ret = cdev_add(&ecat_dev->cdev, MKDEV(ecat_chr_major, ecat_dev->minor), 1)) != 0) {
        pr_err("EtherCAT-Char-Devices ecat%d: error %d adding char devices!", ecat_dev->minor, ret);
        goto err_free;
    }

    // create device node in /dev filesystem
    ecat_dev->dev = device_create(ecat_chr_class, NULL,
            MKDEV(ecat_chr_major, ecat_dev->minor), ecat_dev,
            "ecat%d", ecat_dev->minor);
    if (IS_ERR(ecat_dev->dev)) {
        pr_err("EtherCAT-Char-Device ecat%d: error %ld creating device file!\n",
               ecat_dev->minor, PTR_ERR(ecat_dev->dev));
        ecat_dev->dev = NULL;
        goto err_cdev_del;
    }

    snprintf(net_dev->name, IFNAMSIZ, "ecat%d", ecat_dev->minor);
    pr_info("EtherCAT-Char-Device %s: created device file.\n", net_dev->name);

    // init skb queues and wait queue
    spin_lock_init(&ecat_dev->queue_lock);
    init_swait_queue_head(&ecat_dev->rx_wait);
    init_waitqueue_head(&ecat_dev->poll_wait);
    skb_queue_head_init(&ecat_dev->rx_queue);
    skb_queue_head_init(&ecat_dev->skb_queue_free);

    for (i = 0; i < ecat_skb_buffers; i++) {
        struct sk_buff *skb = dev_alloc_skb(ETH_FRAME_LEN_PAGE_SIZE);
        if (!skb) {
            pr_err("EtherCAT-Char-Device %s: error allocating device socket buffer!\n", net_dev->name);
            goto err_free_skbs;
        }

        skb->len = 0;
        skb_queue_tail(&ecat_dev->skb_queue_free, skb);
    }

    ret = ecat_dev->net_dev->netdev_ops->ndo_open(ecat_dev->net_dev);
    if (ret) {
        pr_err("EtherCAT-Char-Device %s: error %d opening net device!\n", net_dev->name, ret);
        goto err_free_skbs;
    }

    ret = ethercat_monitor_create(&ecat_dev->monitor_dev, ecat_dev->minor);
    if (ret) {
        pr_err("EtherCAT-Char-Device %s: error creating monitor device!\n", net_dev->name);
        goto err_ndo_stop;
    }

    ret = ethercat_tun_device_create(&ecat_dev->tun_dev, ecat_dev->minor, net_dev->dev_addr);
    if (ret) {
        pr_err("EtherCAT-Char-Device %s: error creating tun device!\n", net_dev->name);
        ethercat_monitor_destroy(&ecat_dev->monitor_dev);
        goto err_ndo_stop;
    }

    // driver holds one reference; each open() takes another
    kref_init(&ecat_dev->ref);

    return ecat_dev;

err_ndo_stop:
    ecat_dev->net_dev->netdev_ops->ndo_stop(ecat_dev->net_dev);
err_free_skbs:
    while (!skb_queue_empty(&ecat_dev->skb_queue_free)) {
        dev_kfree_skb(skb_dequeue(&ecat_dev->skb_queue_free));
    }
    device_destroy(ecat_chr_class, MKDEV(ecat_chr_major, ecat_dev->minor));
err_cdev_del:
    cdev_del(&ecat_dev->cdev);
err_free:
    snprintf(net_dev->name, IFNAMSIZ, "%s", old_name);
    kfree(ecat_dev);
    return NULL;
}

EXPORT_SYMBOL(ethercat_device_create);

//! Release callback for the last reference of an EtherCAT device.
/*!
 * Frees the remaining resources. The hardware was already stopped by
 * ethercat_device_destroy() at driver remove time.
 */
static void ethercat_device_release_ref(struct kref *ref) {
    struct ethercat_device *ecat_dev = container_of(ref, struct ethercat_device, ref);
    unsigned long flags = 0u;

    spin_lock_irqsave(&ecat_dev->queue_lock, flags);
    while (!skb_queue_empty(&ecat_dev->rx_queue)) {
        dev_kfree_skb(skb_dequeue(&ecat_dev->rx_queue));
    }

    while (!skb_queue_empty(&ecat_dev->skb_queue_free)) {
        dev_kfree_skb(skb_dequeue(&ecat_dev->skb_queue_free));
    }
    spin_unlock_irqrestore(&ecat_dev->queue_lock, flags);

    // char device cleanup
    cdev_del(&ecat_dev->cdev);
    device_destroy(ecat_chr_class, MKDEV(ecat_chr_major, ecat_dev->minor));

    kfree(ecat_dev);
}

//! Release a reference to an EtherCAT device.
/*!
 * The device is destroyed when the last reference is released.
 * \param[in]   ecat_dev    Pointer to EtherCAT device.
 */
static void ethercat_device_put(struct ethercat_device *ecat_dev) {
    if (ecat_dev) {
        kref_put(&ecat_dev->ref, ethercat_device_release_ref);
    }
}

//! Destructs an EtherCAT device (driver remove, phase 1).
/*!
 * Stops the network device (frees the IRQ, stops RX/TX), destroys the
 * tun/monitor devices and releases the driver's reference. The device
 * structure itself is freed in ethercat_device_release_ref() when the
 * last reference (all open files) is released.
 * \param[in]   ecat_dev    Pointer to EtherCAT device to destruct.
 * \return 0 on success.
 */
int ethercat_device_destroy(struct ethercat_device *ecat_dev) {
    // stop the NIC first: frees the IRQ and stops the RX/TX sources, so
    // no ethercat_device_receive()/monitor frames can arrive while we
    // tear the rest down
    ecat_dev->net_dev->netdev_ops->ndo_stop(ecat_dev->net_dev);

    ethercat_tun_device_destroy(&ecat_dev->tun_dev);
    ethercat_monitor_destroy(&ecat_dev->monitor_dev);

    // fail closed for file ops racing us, then drop the driver's reference
    smp_store_release(&ecat_dev->removed, true);
    wake_up_interruptible(&ecat_dev->poll_wait);
    ethercat_device_put(ecat_dev);

    return 0;
}

EXPORT_SYMBOL(ethercat_device_destroy);

void ethercat_device_set_link(struct ethercat_device *ecat_dev, bool link) {
    // ecat_dev may be NULL during the initial ndo_open that
    // ethercat_device_create() triggers, which runs before the driver
    // assigns adapter->ecat_dev. Treat that as a no-op; the watchdog will
    // establish the real link state once ecat_dev is valid.
    if (!ecat_dev)
        return;

    if (ecat_dev->link_state != link) {
        if (link) {
            netif_carrier_on(ecat_dev->net_dev);
            netif_start_queue(ecat_dev->net_dev);
            set_bit(__LINK_STATE_START, &ecat_dev->net_dev->state);
        } else {
            netif_stop_queue(ecat_dev->net_dev);
            netif_carrier_off(ecat_dev->net_dev);
            clear_bit(__LINK_STATE_START, &ecat_dev->net_dev->state);
        }

        ecat_dev->link_state = link;
        swake_up_one(&ecat_dev->rx_wait);
    }
}

EXPORT_SYMBOL(ethercat_device_set_link);

//! Packet receive function, called from network driver when a new packet arrives.
/*!
 * @param[in]   ecat_dev    Pointer to ethercat_device.
 * @param[in]   data        Pointer to packet data.
 * @param[in]   size        Size of packet data.
 */
void ethercat_device_receive(struct ethercat_device *ecat_dev, const void *data, size_t size) 
{
    struct sk_buff *skb;
    unsigned long flags = 0u;

    if (size > ETH_FRAME_LEN) {
        pr_warn_ratelimited("EtherCAT-Char-Device %s: dropping oversized frame (size %zu > %d)\n",
                            ecat_dev->net_dev->name, size, ETH_FRAME_LEN);
        ecat_dev->net_dev->stats.rx_length_errors++;
        return;
    }

    spin_lock_irqsave(&ecat_dev->queue_lock, flags);

    skb = skb_dequeue(&ecat_dev->skb_queue_free); 
    if (!skb && ecat_dev->ethercat_polling) {
        // clean up skb previously sent, maybe this gives us buffers back.
        // unlock spinlock while calling poll_tx
        spin_unlock_irqrestore(&ecat_dev->queue_lock, flags); 

        (void)ethercat_device_netdev_do_ioctl(ecat_dev, NULL, ETHERCAT_DEVICE_NET_DEVICE_DO_POLL_TX);
        
        // relock spinlock and try to get sk_buff
        flags = 0u;
        spin_lock_irqsave(&ecat_dev->queue_lock, flags);
        skb = skb_dequeue(&ecat_dev->skb_queue_free); 
    }
        
    if (!skb) {
        pr_warn_ratelimited("EtherCAT-Char-Device %s: out of buffers!\n", ecat_dev->net_dev->name);
    } else {
        skb->len = size;
        memcpy(skb->data, data, size);
        skb_queue_tail(&ecat_dev->rx_queue, skb);

        debug_print_frame("ethercat char dev driver: received", skb->data, skb->len);

        if (ecat_dev->ethercat_polling == false) {
            swake_up_one(&ecat_dev->rx_wait);
        }
        wake_up_interruptible(&ecat_dev->poll_wait);
    }
    
    spin_unlock_irqrestore(&ecat_dev->queue_lock, flags);

    ethercat_monitor_frame(&ecat_dev->monitor_dev, data, size);
}

EXPORT_SYMBOL(ethercat_device_receive);

//! \brief Sent finished function called from network device if a frame was sent.
/*!
 * \param[in]   ecat_dev    Pointer to EtherCAT device.
 * \param[in]   skb         Pointer to socket buffer to free.
 */
void ethercat_device_sent_finished(struct ethercat_device *ecat_dev, struct sk_buff *skb) {
    unsigned long flags = 0u;
    spin_lock_irqsave(&ecat_dev->queue_lock, flags);
    skb->len = 0;
    skb_queue_tail(&ecat_dev->skb_queue_free, skb);
    spin_unlock_irqrestore(&ecat_dev->queue_lock, flags);
}

EXPORT_SYMBOL(ethercat_device_sent_finished);

static int ethercat_device_netdev_do_ioctl(struct ethercat_device *ecat_dev, struct ifreq *ifr, int cmd) {
    int retval = -ENOTTY;

    /* ndo_eth_ioctl exists since 5.14; drivers may implement the EtherCAT
     * commands in either op, so try ndo_eth_ioctl first and fall back to
     * ndo_do_ioctl when it does not own the command */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 14, 0)
    if (ecat_dev->net_dev->netdev_ops->ndo_eth_ioctl != NULL) {
        retval = ecat_dev->net_dev->netdev_ops->ndo_eth_ioctl(ecat_dev->net_dev, ifr, cmd);
        if (retval != -EOPNOTSUPP && retval != -ENOTTY)
            return retval;
    }
#endif
    if (ecat_dev->net_dev->netdev_ops->ndo_do_ioctl != NULL) {
        retval = ecat_dev->net_dev->netdev_ops->ndo_do_ioctl(ecat_dev->net_dev, ifr, cmd);
    }

    return retval;
}

//! driver open function
/*!
 * Only one process may hold the device at a time; a second open() fails
 * with -EBUSY until the first file is closed.
 * @param inode pointer to inode structure
 * @param file pointer to file struct
 * @return 0 on success, -ENODEV if the device is being removed,
 *         -EBUSY if the device is already open.
 */
static int ethercat_device_open(struct inode *inode, struct file *filp) {
    int local_ret = 0;
    unsigned long flags = 0u;
    struct ethercat_device *ecat_dev;
    ecat_dev = (void *)container_of(inode->i_cdev, struct ethercat_device, cdev);

    debug_pr_info("ethercat char dev driver: open called\n");

    // take a reference first, then check: safe against a concurrent
    // driver remove releasing the last reference
    kref_get(&ecat_dev->ref);
    if (smp_load_acquire(&ecat_dev->removed)) {
        ethercat_device_put(ecat_dev);
        return -ENODEV;
    }

    // only one open permitted: check-and-set under open_lock. dup()/fork()
    // share the same struct file and do not call open() again, so they are
    // not affected.
    mutex_lock(&ecat_dev->open_lock);
    if (ecat_dev->opened) {
        mutex_unlock(&ecat_dev->open_lock);
        ethercat_device_put(ecat_dev);
        pr_info("EtherCAT-Char-Device %s: already open, rejecting second open\n",
                ecat_dev->net_dev->name);
        return -EBUSY;
    }
    ecat_dev->opened = true;
    mutex_unlock(&ecat_dev->open_lock);

    ecat_dev->ethercat_polling = false;

    local_ret = ethercat_device_netdev_do_ioctl(ecat_dev, NULL, ETHERCAT_DEVICE_NET_DEVICE_GET_POLLING);
    if (local_ret > 0) {
        ecat_dev->ethercat_polling = true;
    }

    if (ecat_dev->ethercat_polling) {
        int not_cleaned = 1;
        // consume frames ...
        do {
            not_cleaned = ethercat_device_netdev_do_ioctl(ecat_dev, NULL, ETHERCAT_DEVICE_NET_DEVICE_DO_POLL_RX);
        } while (not_cleaned != 0);
    }
    
    spin_lock_irqsave(&ecat_dev->queue_lock, flags);

    while (!skb_queue_empty(&ecat_dev->rx_queue)) { 
        struct sk_buff *skb = skb_dequeue(&ecat_dev->rx_queue);
        skb->len = 0;
        skb_queue_tail(&ecat_dev->skb_queue_free, skb);
    }
    
    spin_unlock_irqrestore(&ecat_dev->queue_lock, flags);
    
    if (ecat_dev->ethercat_polling) {
        int not_cleaned = 1;
        // clean TX frames ...
        do {
            not_cleaned = ethercat_device_netdev_do_ioctl(ecat_dev, NULL, ETHERCAT_DEVICE_NET_DEVICE_DO_POLL_TX);
        } while (not_cleaned != 0);
    }

    // set user memory to file structure
    filp->private_data = (void*)ecat_dev;

    return 0;
}

//! driver release function
/*!
 * @param inode pointer to inode structure
 * @param file pointer to file struct
 * @param return 0
 */
static int ethercat_device_release(struct inode *inode, struct file *filp) {
    struct ethercat_device *ecat_dev;
    ecat_dev = (struct ethercat_device *)filp->private_data;

    debug_pr_info("libetherat char dev driver: release called\n");

    // release the single-open flag before dropping the reference: the
    // mutex must be used while the device is still alive (it is freed in
    // the last put below), and a new open() may then proceed immediately
    mutex_lock(&ecat_dev->open_lock);
    ecat_dev->opened = false;
    mutex_unlock(&ecat_dev->open_lock);

    // drop the reference taken in open(); frees the device if last
    ethercat_device_put(ecat_dev);

    return 0;
}

//! driver read function
/* Called when a process, which already opened the dev file, attempts to
 * read from it.
 * 
 * @param[in]   filp    Pointer to open file.
 * @param[out]  buff    Pointer to user supplied buffer, will be filled with data.
 * @param[in]   len     Length of buffer.
 * @param[in]   off     Offset in buffer.
 * @return read size in bytes or error.
 */
static ssize_t ethercat_device_read(struct file *filp, char *buff, size_t len, loff_t *off)
{
    struct sk_buff *skb;
    ssize_t copy_len = 0;
    struct ethercat_device *ecat_dev = (struct ethercat_device *)filp->private_data;
    unsigned long flags = 0u;

    if (smp_load_acquire(&ecat_dev->removed)) {
        copy_len = -ENODEV;
    } else if (!netif_running(ecat_dev->net_dev)) {
        copy_len = -ENETDOWN;
    } else if (!access_ok(buff, len)) {
        copy_len = -EFAULT;
    } else {
        spin_lock_irqsave(&ecat_dev->queue_lock, flags);
        skb = skb_dequeue(&ecat_dev->rx_queue);

        if (skb == NULL) {
            if (ecat_dev->ethercat_polling) {
                copy_len = -ETIMEDOUT;
                s64 start_ns = ktime_get_ns();

                do {
                    // unlock before poll func
                    spin_unlock_irqrestore(&ecat_dev->queue_lock, flags);

                    // controller polling funcs (also cleanup tx buffers)
                    (void)ethercat_device_netdev_do_ioctl(ecat_dev, NULL, ETHERCAT_DEVICE_NET_DEVICE_DO_POLL_TX);
                    (void)ethercat_device_netdev_do_ioctl(ecat_dev, NULL, ETHERCAT_DEVICE_NET_DEVICE_DO_POLL_RX);
                    
                    // lock again
                    flags = 0u;
                    spin_lock_irqsave(&ecat_dev->queue_lock, flags);

                    // check indices
                    skb = skb_dequeue(&ecat_dev->rx_queue);

                    // check timeout
                    if ((ktime_get_ns() - start_ns) >= ecat_dev->rx_timeout_ns) {
                        break;
                    }

                    if (filp->f_flags & O_NONBLOCK) {
                        break;
                    }
                } while (!skb);
            } else { // interrupt mode
                // unlock before poll func
                spin_unlock_irqrestore(&ecat_dev->queue_lock, flags);
                
                int wait_ret = swait_event_interruptible_timeout_exclusive(ecat_dev->rx_wait, !skb_queue_empty(&ecat_dev->rx_queue), HZ);

                // lock again
                flags = 0u;
                spin_lock_irqsave(&ecat_dev->queue_lock, flags);

                if (wait_ret > 0) {
                    skb = skb_dequeue(&ecat_dev->rx_queue);
                    if (!skb) {
                        /* woken without a frame (pending signal): report
                         * it - a blocking read must never return 0 (EOF) */
                        copy_len = -ERESTARTSYS;
                    }
                } else {
                    copy_len = -ETIMEDOUT;
                }
            }
        }

        if (skb) {
            if (len < skb->len) {
                /* buffer too small for the whole frame: don't silently drop
                 * the tail - put the skb back (preserving order) and report */
                skb_queue_head(&ecat_dev->rx_queue, skb);
                spin_unlock_irqrestore(&ecat_dev->queue_lock, flags);
                copy_len = -EMSGSIZE;
            } else {
                copy_len = skb->len;
                /* release the lock before touching user memory:
                 * copy_to_user() may sleep on a page fault */
                spin_unlock_irqrestore(&ecat_dev->queue_lock, flags);

                if (copy_to_user(buff, skb->data, copy_len)) {
                    copy_len = -EFAULT;
                }

                spin_lock_irqsave(&ecat_dev->queue_lock, flags);
                skb->len = 0;
                skb_queue_tail(&ecat_dev->skb_queue_free, skb);
            }
        }

        spin_unlock_irqrestore(&ecat_dev->queue_lock, flags);
    }

    return copy_len;
}

//! driver poll function
/*  Called when a process polls/selects on the device file.
 *  Reports POLLIN when a received frame is queued, POLLHUP once the
 *  device has been removed.
 *
 * @param[in]   filp    Pointer to open file.
 * @param[in]   wait    Poll table to register the wait queue on.
 * @return poll event mask.
 */
static unsigned int ethercat_device_poll(struct file *filp, poll_table *wait)
{
    struct ethercat_device *ecat_dev = (struct ethercat_device *)filp->private_data;
    unsigned int mask = 0;
    unsigned long flags;

    poll_wait(filp, &ecat_dev->poll_wait, wait);

    if (smp_load_acquire(&ecat_dev->removed)) {
        return POLLHUP;
    }

    spin_lock_irqsave(&ecat_dev->queue_lock, flags);
    if (!skb_queue_empty(&ecat_dev->rx_queue)) {
        mask |= POLLIN | POLLRDNORM;
    }
    spin_unlock_irqrestore(&ecat_dev->queue_lock, flags);

    return mask;
}

//! driver read function
/*  Called when a process writes to dev file.
 * 
 * @param[in]   filp    Pointer to open file.
 * @param[in]   buff    Pointer to user supplied buffer.
 * @param[in]   len     Length of buffer.
 * @param[in]   off     Offset in buffer.
 * @return written size in bytes or error.
 */
static ssize_t ethercat_device_write(struct file *filp, const char *buff, size_t len, loff_t *off)
{
    struct sk_buff *skb;
    ssize_t ret = 0;
    struct ethercat_device *ecat_dev = (struct ethercat_device *)filp->private_data;
    unsigned long flags = 0u;

    if (smp_load_acquire(&ecat_dev->removed)) {
        ret = -ENODEV;
    } else if (!netif_running(ecat_dev->net_dev)) {
        ret = -ENETDOWN;
    } else if (!access_ok(buff, len)) {
        ret = -EFAULT;
    } else if (len > ETH_FRAME_LEN) {
        ret = -EINVAL;
    } else if (netif_tx_queue_stopped(netdev_get_tx_queue(ecat_dev->net_dev, 0))) {
        ret = -EBUSY;
    } else {
        spin_lock_irqsave(&ecat_dev->queue_lock, flags);
        skb = skb_dequeue(&ecat_dev->skb_queue_free);
        spin_unlock_irqrestore(&ecat_dev->queue_lock, flags);
        if (!skb) {
            pr_warn("EtherCAT-Char-Device %s: no more buffer available!\n", ecat_dev->net_dev->name);
            ret = -ENOMEM;
        } else {
            skb->len = len;
            unsigned long bytes_not_copied = copy_from_user(skb->data, buff, len);
            if (bytes_not_copied != 0) {
                ret = -EFAULT;
            } else {
                netdev_tx_t local_ret = 0;
                debug_print_frame("ethercat char dev driver: sending", skb->data, skb->len);

                skb->dev = ecat_dev->net_dev;
                local_ret = skb->dev->netdev_ops->ndo_start_xmit(skb, skb->dev);
                if (local_ret == NETDEV_TX_OK) {
                    ethercat_monitor_frame(&ecat_dev->monitor_dev, skb->data, len);
                    skb = NULL; // will be returned in 'ethercat_device_sent_finished'
                    ret = len;
                } else {
                    ret = -EBUSY;
                }
                
                if (ecat_dev->ethercat_polling) {
                    // clean up skb previously sent, this may not clean up the current skb but from older sends.
                    (void)ethercat_device_netdev_do_ioctl(ecat_dev, NULL, ETHERCAT_DEVICE_NET_DEVICE_DO_POLL_TX);
                }
            }

            if (skb) {
                spin_lock_irqsave(&ecat_dev->queue_lock, flags);
                skb->len = 0;
                skb_queue_tail(&ecat_dev->skb_queue_free, skb);
                spin_unlock_irqrestore(&ecat_dev->queue_lock, flags);
            }
        }
    }

    return ret;
}

static long ethercat_device_unlocked_ioctl(struct file *filp, unsigned int num, unsigned long arg) {
    long ret = 0;
    struct ethercat_device *ecat_dev;

    ecat_dev = (struct ethercat_device *)filp->private_data;

    if (smp_load_acquire(&ecat_dev->removed)) {
        return -ENODEV;
    }

    switch (num) {
        case ETHERCAT_DEVICE_MONITOR_ENABLE: {
            unsigned int enable = 0;
            if (__copy_from_user(&enable, (void *)arg, sizeof(unsigned int))) {
                ret = -EFAULT;
            } else {
                ethercat_monitor_enable(&ecat_dev->monitor_dev, enable);
            }

            break;
        }
        case ETHERCAT_DEVICE_SET_POLLING_RX_TIMEOUT: {
            if (__copy_from_user(&ecat_dev->rx_timeout_ns, (void *)arg, sizeof(uint64_t))) {
                ret = -EFAULT;
            }

            pr_info("set rx_timeout_ns to %lld\n", ecat_dev->rx_timeout_ns);
            break;
        }
        case ETHERCAT_DEVICE_SET_POLLING: { 
            uint32_t set_polling;
            if (__copy_from_user(&set_polling, (void *)arg, sizeof(uint32_t))) {
                ret = -EFAULT;
            }

            if (ret == 0) {
                int local_ret;

                if (set_polling) {
                    (void)ethercat_device_netdev_do_ioctl(ecat_dev, NULL, ETHERCAT_DEVICE_NET_DEVICE_SET_POLLING);
                } else {
                    (void)ethercat_device_netdev_do_ioctl(ecat_dev, NULL, ETHERCAT_DEVICE_NET_DEVICE_RESET_POLLING);
                }

                local_ret = ethercat_device_netdev_do_ioctl(ecat_dev, NULL, ETHERCAT_DEVICE_NET_DEVICE_GET_POLLING);
                if (local_ret > 0) {
                    ecat_dev->ethercat_polling = true;
                } else {
                    ecat_dev->ethercat_polling = false;
                }
            } else {
                ret = -EFAULT;
            }

            break;
        }
        case ETHERCAT_DEVICE_GET_POLLING: {
            uint32_t val = ecat_dev->ethercat_polling == false ? 0 : 1;
            if (__copy_to_user((void *)arg, &val, sizeof(uint32_t))) {
                ret = -EFAULT;
            }
            break;
        }
        case ETHERCAT_DEVICE_GET_LINK_STATE: {
            if (__copy_to_user((void *)arg, &ecat_dev->link_state, sizeof(uint8_t))) {
                ret = -EFAULT;
            }
            break;
        }
        case ETHERCAT_DEVICE_SET_RX_USECS: {
            struct ethtool_coalesce ec;
            struct kernel_ethtool_coalesce kernel_coal;
            struct netlink_ext_ack extack;
            u32 rx_usecs_low = 0u;

            if (!ecat_dev->net_dev->ethtool_ops ||
                !ecat_dev->net_dev->ethtool_ops->get_coalesce ||
                !ecat_dev->net_dev->ethtool_ops->set_coalesce) {
                ret = -EOPNOTSUPP;
            } else if (__copy_from_user(&rx_usecs_low, (void *)arg, sizeof(uint32_t))) {
                ret = -EFAULT;
            } else {
                ecat_dev->net_dev->ethtool_ops->get_coalesce(
                        ecat_dev->net_dev,
                        &ec, &kernel_coal, &extack);

                ec.rx_coalesce_usecs_low = rx_usecs_low;

                ret = ecat_dev->net_dev->ethtool_ops->set_coalesce(
                        ecat_dev->net_dev,
                        &ec, &kernel_coal, &extack);
            }
            break;
        }
        case ETHERCAT_DEVICE_SET_TX_USECS: {
            struct ethtool_coalesce ec;
            struct kernel_ethtool_coalesce kernel_coal;
            struct netlink_ext_ack extack;
            u32 tx_usecs_low = 0u;

            if (!ecat_dev->net_dev->ethtool_ops ||
                !ecat_dev->net_dev->ethtool_ops->get_coalesce ||
                !ecat_dev->net_dev->ethtool_ops->set_coalesce) {
                ret = -EOPNOTSUPP;
            } else if (__copy_from_user(&tx_usecs_low, (void *)arg, sizeof(uint32_t))) {
                ret = -EFAULT;
            } else {
                ecat_dev->net_dev->ethtool_ops->get_coalesce(
                        ecat_dev->net_dev,
                        &ec, &kernel_coal, &extack);

                ec.tx_coalesce_usecs_low = tx_usecs_low;

                ret = ecat_dev->net_dev->ethtool_ops->set_coalesce(
                        ecat_dev->net_dev,
                        &ec, &kernel_coal, &extack);
            }
            break;
        }
        default:
            ret = -ENOTTY;
            break;
    }

    return ret;
}

//! initializing ethercat module
/*! 
 */
int  ethercat_init(void) {
    int ret;

    pr_info("EtherCAT-Char-Device: initiliazing\n");

    /* init hardware driver */
    ret = ethercat_device_init();
    if (ret) {
        pr_err("EtherCAT-Char-Device: init failed (%d)\n", ret);
        return ret;
    }

    return 0;
}

//! exiting ethercat module
/*!
 */
void  ethercat_exit(void) {
    pr_info("EtherCAT-Char-Device: exiting\n");

    ethercat_device_exit();
}

module_init(ethercat_init);
module_exit(ethercat_exit);

