#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/mm.h>
#include <linux/version.h>

#define DEVICE_NAME "sbpipe"
#define DEVICE_COUNT 2
#define ATOMIC_WRITE_SIZE 64U

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Per-device ring capacity in bytes (minimum 64)");

struct sbpipe_device {
    struct cdev cdev;
    dev_t devt;
    char *buffer;
    char *scratch;
    size_t capacity;
    size_t head;
    size_t tail;
    size_t count;
    unsigned int writers;
    struct mutex lock;
    wait_queue_head_t read_queue;
    wait_queue_head_t write_queue;
};

static struct sbpipe_device devices[DEVICE_COUNT];
static dev_t first_dev;
static struct class *sbclass;
static bool ready;

static void ring_peek(struct sbpipe_device *dev, size_t n)
{
    size_t first = min(n, dev->capacity - dev->tail);

    memcpy(dev->scratch, dev->buffer + dev->tail, first);
    memcpy(dev->scratch + first, dev->buffer, n - first);
}

static void ring_consume(struct sbpipe_device *dev, size_t n)
{
    size_t first = dev->capacity - dev->tail;

    dev->tail = n < first ? dev->tail + n : n - first;
    WRITE_ONCE(dev->count, dev->count - n);
}

static void ring_commit(struct sbpipe_device *dev, size_t n)
{
    size_t first = min(n, dev->capacity - dev->head);
    size_t end = dev->capacity - dev->head;

    memcpy(dev->buffer + dev->head, dev->scratch, first);
    memcpy(dev->buffer, dev->scratch + first, n - first);
    dev->head = n < end ? dev->head + n : n - end;
    WRITE_ONCE(dev->count, dev->count + n);
}

static int sbpipe_open(struct inode *inode, struct file *file)
{
    struct sbpipe_device *dev;
    int ret;

    if (!smp_load_acquire(&ready))
        return -ENODEV;
    dev = container_of(inode->i_cdev, struct sbpipe_device, cdev);
    ret = stream_open(inode, file);
    if (ret)
        return ret;

    file->private_data = dev;
    if (file->f_mode & FMODE_WRITE) {
        if (mutex_lock_interruptible(&dev->lock))
            return -ERESTARTSYS;
        WRITE_ONCE(dev->writers, dev->writers + 1);
        mutex_unlock(&dev->lock);
    }
    return 0;
}

static int sbpipe_release(struct inode *inode, struct file *file)
{
    struct sbpipe_device *dev = file->private_data;
    bool last_writer = false;

    if (file->f_mode & FMODE_WRITE) {
        mutex_lock(&dev->lock);
        WRITE_ONCE(dev->writers, dev->writers - 1);
        last_writer = dev->writers == 0;
        mutex_unlock(&dev->lock);
        if (last_writer)
            wake_up_interruptible(&dev->read_queue);
    }
    return 0;
}

static ssize_t sbpipe_read(struct file *file, char __user *buf,
                           size_t len, loff_t *ppos)
{
    struct sbpipe_device *dev = file->private_data;
    size_t n;
    int ret;

    if (!len)
        return 0;
    for (;;) {
        if (mutex_lock_interruptible(&dev->lock))
            return -ERESTARTSYS;
        if (dev->count)
            break;
        if (!dev->writers) {
            mutex_unlock(&dev->lock);
            return 0;
        }
        mutex_unlock(&dev->lock);
        if (file->f_flags & O_NONBLOCK)
            return -EAGAIN;
        ret = wait_event_interruptible(dev->read_queue,
                    READ_ONCE(dev->count) > 0 ||
                    READ_ONCE(dev->writers) == 0);
        if (ret)
            return ret;
    }

    n = min(len, dev->count);
    ring_peek(dev, n);
    if (copy_to_user(buf, dev->scratch, n)) {
        mutex_unlock(&dev->lock);
        return -EFAULT;
    }
    ring_consume(dev, n);
    mutex_unlock(&dev->lock);
    wake_up_interruptible(&dev->write_queue);
    return n;
}

static ssize_t sbpipe_write(struct file *file, const char __user *buf,
                            size_t len, loff_t *ppos)
{
    struct sbpipe_device *dev = file->private_data;
    size_t required, n;
    int ret;

    if (!len)
        return 0;
    required = len <= ATOMIC_WRITE_SIZE ? len : 1;
    for (;;) {
        if (mutex_lock_interruptible(&dev->lock))
            return -ERESTARTSYS;
        if (dev->capacity - dev->count >= required)
            break;
        mutex_unlock(&dev->lock);
        if (file->f_flags & O_NONBLOCK)
            return -EAGAIN;
        ret = wait_event_interruptible(dev->write_queue,
                    dev->capacity - READ_ONCE(dev->count) >= required);
        if (ret)
            return ret;
    }

    n = min(len, dev->capacity - dev->count);
    if (copy_from_user(dev->scratch, buf, n)) {
        mutex_unlock(&dev->lock);
        return -EFAULT;
    }
    ring_commit(dev, n);
    mutex_unlock(&dev->lock);
    wake_up_interruptible(&dev->read_queue);
    return n;
}

static __poll_t sbpipe_poll(struct file *file, poll_table *wait)
{
    struct sbpipe_device *dev = file->private_data;
    __poll_t mask = 0;

    poll_wait(file, &dev->read_queue, wait);
    poll_wait(file, &dev->write_queue, wait);
    mutex_lock(&dev->lock);
    if (dev->count)
        mask |= EPOLLIN | EPOLLRDNORM;
    if (dev->count < dev->capacity)
        mask |= EPOLLOUT | EPOLLWRNORM;
    if ((file->f_mode & FMODE_READ) && !dev->writers)
        mask |= EPOLLHUP;
    mutex_unlock(&dev->lock);
    return mask;
}

static const struct file_operations sbpipe_fops = {
    .owner = THIS_MODULE,
    .open = sbpipe_open,
    .release = sbpipe_release,
    .read = sbpipe_read,
    .write = sbpipe_write,
    .poll = sbpipe_poll,
};

static int sbpipe_register_device(struct sbpipe_device *dev, unsigned int index)
{
    struct device *node;
    int ret;

    dev->devt = MKDEV(MAJOR(first_dev), MINOR(first_dev) + index);
    dev->capacity = capacity;
    mutex_init(&dev->lock);
    init_waitqueue_head(&dev->read_queue);
    init_waitqueue_head(&dev->write_queue);
    dev->buffer = kvzalloc(dev->capacity, GFP_KERNEL);
    if (!dev->buffer) {
        ret = -ENOMEM;
        goto destroy_lock;
    }
    dev->scratch = kvmalloc(dev->capacity, GFP_KERNEL);
    if (!dev->scratch) {
        ret = -ENOMEM;
        goto free_buffer;
    }

    cdev_init(&dev->cdev, &sbpipe_fops);
    dev->cdev.owner = THIS_MODULE;
    ret = cdev_add(&dev->cdev, dev->devt, 1);
    if (ret)
        goto free_scratch;
    node = device_create(sbclass, NULL, dev->devt, dev,
                         DEVICE_NAME "%u", index);
    if (IS_ERR(node)) {
        ret = PTR_ERR(node);
        goto delete_cdev;
    }
    return 0;

delete_cdev:
    cdev_del(&dev->cdev);
free_scratch:
    kvfree(dev->scratch);
free_buffer:
    kvfree(dev->buffer);
destroy_lock:
    mutex_destroy(&dev->lock);
    return ret;
}

static void sbpipe_unregister_device(struct sbpipe_device *dev)
{
    device_destroy(sbclass, dev->devt);
    cdev_del(&dev->cdev);
    kvfree(dev->scratch);
    kvfree(dev->buffer);
    mutex_destroy(&dev->lock);
}

static int __init sbpipe_init(void)
{
    unsigned int i;
    int ret;

    if (capacity < ATOMIC_WRITE_SIZE)
        return -EINVAL;
    ret = alloc_chrdev_region(&first_dev, 0, DEVICE_COUNT, DEVICE_NAME);
    if (ret)
        return ret;
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 4, 0)
    sbclass = class_create(THIS_MODULE, DEVICE_NAME);
#else
    sbclass = class_create(DEVICE_NAME);
#endif
    if (IS_ERR(sbclass)) {
        ret = PTR_ERR(sbclass);
        goto unregister_region;
    }
    for (i = 0; i < DEVICE_COUNT; i++) {
        ret = sbpipe_register_device(&devices[i], i);
        if (ret)
            goto unregister_devices;
    }
    smp_store_release(&ready, true);
    pr_info("sbpipe: registered %u devices, major=%u, capacity=%u\n",
            DEVICE_COUNT, MAJOR(first_dev), capacity);
    return 0;

unregister_devices:
    while (i > 0)
        sbpipe_unregister_device(&devices[--i]);
    class_destroy(sbclass);
unregister_region:
    unregister_chrdev_region(first_dev, DEVICE_COUNT);
    return ret;
}

static void __exit sbpipe_exit(void)
{
    unsigned int i;

    smp_store_release(&ready, false);
    for (i = DEVICE_COUNT; i > 0; i--)
        sbpipe_unregister_device(&devices[i - 1]);
    class_destroy(sbclass);
    unregister_chrdev_region(first_dev, DEVICE_COUNT);
    pr_info("sbpipe: unregistered\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Two independent synchronized pipe-like character devices");

