#include <linux/module.h>
#include <linux/init.h>
#include <linux/types.h>
#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/string.h>
#include "lorarc.h"

int lorarc_major = 0; // dynamic major
int lorarc_minor = 0;

/* CITE Structure authored by Dan Walkes 19/10/22 */

MODULE_AUTHOR("Daniel A. Winston");
MODULE_LICENSE("Dual BSD/GPL");

struct lorarc_dev lorarc_device;

// Example provided by kernel-internals.org/interrupts/timers
// When interrupted by hardware timer, sample a byte from the LoRa module over 8N1 UART
static enum hrtimer_restart timer_handler(struct hrtimer *timer)
{
    struct lorarc_dev *dev = container_of(timer, struct lorarc_dev, timer);
    int bit = gpio_get_value(LORARC_RX_GPIO);
    
    // Sample 8 data bits on subsequent setup periods
    if (dev->bit_index < 8)
    {
        // Little-Endian bit shifting based on index: LSB arrives first
        if (bit)
            dev->cur_byte |= (1 << dev->bit_index);
        dev->bit_index++;
        
        // Advance the timer arm to next hold window
        hrtimer_forward_now(timer, ns_to_ktime(LORARC_HOLD_TIME));
        return HRTIMER_RESTART;
    }
    
    // Check stop bit (HIGH per 8N1 UART)
    if (bit)
    {
        char c = (char)dev->cur_byte;

        // Newline?
        if (c == '\n' || c == '\r')
        {
            dev->work_len = 0;
        }
        else
        {
            dev->rx_work[dev->work_len++] = c;
            
            // Full 14-char frame ("LORA_SPH_915:X") ready
            if (dev->work_len == LORARC_FRAME_SIZE - 1)
            {
                unsigned long flags;
                // Acquire a spin lock
                spin_lock_irqsave(&dev->lock, flags);
                
                // Write the message into the receive buffer
                memcpy(dev->rx_buf, dev->rx_work, LORARC_FRAME_SIZE - 1);
                dev->rx_buf[LORARC_FRAME_SIZE - 1] = '\0';
                dev->rx_len = LORARC_FRAME_SIZE - 1;
                
                // Data ready to be read
                atomic_set(&dev->data_ready, 1);
                
                // Release the spin lock
                spin_unlock_irqrestore(&dev->lock, flags);
                
                // Signal the wait queue to unblock read()
                wake_up_interruptible(&dev->wq);
                dev->work_len = 0;
            }
        }
    }
    else
    {
        // Frame error, received a byte but no stop bit
        dev->work_len = 0;
    }
    
    // Re-arm IRQ for start of next byte
    // enable_irq(dev->irq_num);
    // Violated hold timing... it didn't mask IRQ on the BCM2835 gpiochip
    atomic_set(&dev->rx_active, 0);
    return HRTIMER_NORESTART;
}

// Example provided by kernel-internals.org/interrupts/request-irq
// Incoming transmission! Arm the timer so we don't miss it!
static irqreturn_t lorarc_irq_handler(int irq, void *dev_id)
{
    struct lorarc_dev *dev = dev_id;
    
    // Disable interrupts during sampling
    // disable_irq_nosync(dev->irq_num);
    // Didn't work, compare and exchange kernel-internals.org/locking/atomics/#compare-and-swap-cmpxchg
    if (atomic_cmpxchg(&dev->rx_active, 0, 1) != 0)
        return IRQ_HANDLED;
    
    dev->cur_byte = 0;
    dev->bit_index = 0;
    // 8N1 UART start bit is on falling edge, let's shift into the middle of the hold window
    hrtimer_start(&dev->timer,
                  ns_to_ktime(LORARC_HOLD_TIME + (LORARC_HOLD_TIME / 2)),
                  HRTIMER_MODE_REL);
    
    return IRQ_HANDLED;
}

int lorarc_open(struct inode *inode, struct file *filp)
{
    PDEBUG("open");
    filp->private_data = container_of(inode->i_cdev, struct lorarc_dev, cdev);
    return 0;
}

int lorarc_release(struct inode *inode, struct file *filp)
{
    PDEBUG("release");
    // Nothing to do here, filp is assigned a pointer to device loaded in kernel
    return 0;
}

ssize_t lorarc_read(struct file *filp, char __user *buf, size_t count,
                    loff_t *f_pos)
{
    struct lorarc_dev *dev = filp->private_data;
    char kbuf[LORARC_FRAME_SIZE];
    size_t len;
    unsigned long flags;
    
    if (count == 0)
        return 0;
    
    PDEBUG("read %zu bytes with offset %lld", count, *f_pos);
    
    // Block until frame is ready
    if (wait_event_interruptible(dev->wq, atomic_read(&dev->data_ready)))
        return -ERESTARTSYS;
    
    // Obtain a lock
    spin_lock_irqsave(&dev->lock, flags);
    
    // No buffer overreads allowed
    len = min(count, dev->rx_len);
    memcpy(kbuf, dev->rx_buf, len);
    atomic_set(&dev->data_ready, 0);
    
    // Release the lock
    spin_unlock_irqrestore(&dev->lock, flags);
    
    if (copy_to_user(buf, kbuf, len))
        return -EFAULT;
    
    return len;
}

ssize_t lorarc_write(struct file *filp, const char __user *buf, size_t count,
                     loff_t *f_pos)
{
    struct lorarc_dev *dev = filp->private_data;
    char kbuf[LORARC_FRAME_SIZE];
    size_t len;
    unsigned long flags;
    
    if (count == 0)
        return 0;
    
    PDEBUG("write %zu bytes with offset %lld", count, *f_pos);
    
    // No buffer overflows allowed
    len = min(count, sizeof(kbuf) - 1);
    if (copy_from_user(kbuf, buf, len))
        return -EFAULT;
    kbuf[len] = '\0';
    
    // Obtain a lock
    spin_lock_irqsave(&dev->lock, flags);
    
    memcpy(dev->rx_buf, kbuf, len + 1);
    dev->rx_len = len;
    atomic_set(&dev->data_ready, 1);
    
    // Release the lock
    spin_unlock_irqrestore(&dev->lock, flags);
    
    wake_up_interruptible(&dev->wq);
    return count;
}

struct file_operations lorarc_fops = {
    .owner   = THIS_MODULE,
    .read    = lorarc_read,
    .write   = lorarc_write,
    .open    = lorarc_open,
    .release = lorarc_release,
};

static char *lorarc_devnode(const struct device *dev, umode_t *mode)
{
    if (mode)
        *mode = 0666;
    return NULL;
}

static int lorarc_setup_cdev(struct lorarc_dev *dev)
{
    int devno = MKDEV(lorarc_major, lorarc_minor);
    int err;
    
    cdev_init(&dev->cdev, &lorarc_fops);
    dev->cdev.owner = THIS_MODULE;
    dev->cdev.ops = &lorarc_fops;
    err = cdev_add(&dev->cdev, devno, 1);
    if (err)
        pr_err("lorarc: error %d adding cdev\n", err);
    
    return err;
}

int lorarc_init_module(void)
{
    dev_t dev = 0;
    int rc;
    
    rc = alloc_chrdev_region(&dev, lorarc_minor, 1, LORARC_DEVICE_NAME);
    lorarc_major = MAJOR(dev);
    if (rc < 0)
    {
        printk(KERN_WARNING "Can't get major %d\n", lorarc_major);
        return rc;
    }
    
    // Initialization
    memset(&lorarc_device, 0, sizeof(lorarc_device));
    lorarc_device.irq_num = -1;
    init_waitqueue_head(&lorarc_device.wq);
    atomic_set(&lorarc_device.rx_active, 0);
    atomic_set(&lorarc_device.data_ready, 0);
    spin_lock_init(&lorarc_device.lock);
    hrtimer_init(&lorarc_device.timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    lorarc_device.timer.function = timer_handler;
    
    // Claim GPIO 17
    rc = gpio_request(LORARC_RX_GPIO, "lorarc_rx");
    if (rc)
        goto err_chrdev;
    
    // Set as input, transmit is unsupported
    rc = gpio_direction_input(LORARC_RX_GPIO);
    if (rc)
        goto err_gpio;
    
    // Use the RX pin as the transmission interrupt
    lorarc_device.irq_num = gpio_to_irq(LORARC_RX_GPIO);
    if (lorarc_device.irq_num < 0)
    {
        rc = lorarc_device.irq_num;
        goto err_gpio;
    }
    // Arm interrupt handler to fire on falling edge per 8N1 UART
    rc = request_irq(lorarc_device.irq_num, lorarc_irq_handler,
                     IRQF_TRIGGER_FALLING, "lorarc_rx", &lorarc_device);
    if (rc)
        goto err_gpio;
    
    lorarc_device.dev_class = class_create(LORARC_DEVICE_NAME);
    if (IS_ERR(lorarc_device.dev_class))
    {
        rc = PTR_ERR(lorarc_device.dev_class);
        goto err_irq;
    }
    lorarc_device.dev_class->devnode = lorarc_devnode;
    
    // Create /dev/lorarc automatically
    lorarc_device.device = device_create(lorarc_device.dev_class, NULL, dev,
                                         NULL, LORARC_DEVICE_NAME);
    if (IS_ERR(lorarc_device.device))
    {
        rc = PTR_ERR(lorarc_device.device);
        goto err_class;
    }
    
    rc = lorarc_setup_cdev(&lorarc_device);
    if (rc)
        goto err_device;
    
    pr_info("lorarc: loaded /dev/%s on GPIO %d (IRQ %d)\n",
            LORARC_DEVICE_NAME, LORARC_RX_GPIO, lorarc_device.irq_num);
    return 0;
    
    // Unwinding goto in reverse order, falls through to the next label
    err_device:
    device_destroy(lorarc_device.dev_class, dev);
    err_class:
    class_destroy(lorarc_device.dev_class);
    err_irq:
    free_irq(lorarc_device.irq_num, &lorarc_device);
    err_gpio:
    gpio_free(LORARC_RX_GPIO);
    err_chrdev:
    unregister_chrdev_region(dev, 1);
    return rc;
}

void lorarc_cleanup_module(void)
{
    dev_t devno = MKDEV(lorarc_major, lorarc_minor);
    
    if (lorarc_device.irq_num >= 0)
        free_irq(lorarc_device.irq_num, &lorarc_device);
    
    hrtimer_cancel(&lorarc_device.timer);
    cdev_del(&lorarc_device.cdev);
    device_destroy(lorarc_device.dev_class, devno);
    class_destroy(lorarc_device.dev_class); 
    
    gpio_free(LORARC_RX_GPIO);
    unregister_chrdev_region(devno, 1);
    
    pr_info("lorarc: unloaded\n");
}

module_init(lorarc_init_module);
module_exit(lorarc_cleanup_module);
