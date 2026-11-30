/*
 * lorarc.h
 *  
 *  DEBUG functions and chardev skeleton authored by Dan Walkes Oct 23, 2019
 *  
 */

#ifndef LORA_CHAR_DRIVER_LORARC_H
#define LORA_CHAR_DRIVER_LORARC_H

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/wait.h>
#include <linux/spinlock.h>
#include <linux/atomic.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/printk.h>

/* CITE */
#define LORARC_DEBUG 1  //Remove comment on this line to enable debug

#undef PDEBUG             /* undef it, just in case */
#ifdef LORARC_DEBUG
#  ifdef __KERNEL__
/* This one if debugging is on, and kernel space */
#    define PDEBUG(fmt, args...) printk( KERN_DEBUG "lorarc: " fmt, ## args)
#  else
/* This one for user space */
#    define PDEBUG(fmt, args...) fprintf(stderr, fmt, ## args)
#  endif
#else
#  define PDEBUG(fmt, args...) /* not debugging: nothing */
#endif
/* Dan Walkes, 10/23/19 */

#define LORARC_RX_GPIO       (512+17)      // (base + pin #) RPi GPIO17 <- DX-LR30 PA10 
#define LORARC_DEVICE_NAME   "lorarc"
#define LORARC_FRAME_SIZE    15            // PSK_LEN + CMD + \n
#define LORARC_BAUD_RATE     9600
#define LORARC_HOLD_TIME     (NSEC_PER_SEC / LORARC_BAUD_RATE)

struct lorarc_dev
{
    /* CITE */
    struct cdev cdev;
    struct class *dev_class;
    struct device *device;
    int irq_num;
    /* Dan Walkes, 10/23/19 */
    
    struct hrtimer timer;
    uint8_t cur_byte;
    uint8_t bit_index;
    char rx_work[LORARC_FRAME_SIZE];
    size_t work_len;
    
    
    wait_queue_head_t wq;
    atomic_t rx_active;
    atomic_t data_ready;
    spinlock_t lock;
    char rx_buf[LORARC_FRAME_SIZE];
    size_t rx_len;
};

#endif
