// SPDX-License-Identifier: GPL-2.0
/*
 * sbpipe - pipe-like character device driver
 * Developed from ELT3297 simplebuf.c
 *
 * Two independent devices: /dev/sbpipe0 and /dev/sbpipe1.
 * Each device has its own dynamically allocated ring buffer,
 * mutex lock, and read/write wait queues.
 *
 * Concurrency strategy:
 *   - One struct mutex per device protects: buf (logical contents),
 *     head, tail, count, readers, writers.
 *   - Wait conditions use READ_ONCE/WRITE_ONCE on count and writers,
 *     and wait_event_interruptible() is always called AFTER releasing
 *     dev->lock (never sleeping while holding the lock needed by wakers).
 *   - copy_to_user() / copy_from_user() run under the mutex (allowed
 *     for mutexes, forbidden for spinlocks); head/tail/count are updated
 *     only after all bytes are copied successfully, so -EFAULT leaves the
 *     logical ring buffer completely unchanged.
 *
 * Fault-injection variant:
 *   Compile with -DSBPIPE_BUGGY_NOLOCK to intentionally omit locking in
 *   sbpipe_read()/sbpipe_write() so the test suite can prove it detects
 *   real concurrency bugs.
 */

#include <linux/init.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/minmax.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/sched/signal.h>

#define NDEVS			2
#define SBPIPE_DEFAULT_CAP	4096U
#define SBPIPE_ATOMIC_MAX	64U
#define SBPIPE_MAX_CAP		(16U * 1024U * 1024U)

static unsigned int capacity = SBPIPE_DEFAULT_CAP;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "ring buffer capacity in bytes per device (default 4096, min 64)");

static int trace;
module_param(trace, int, 0444);
MODULE_PARM_DESC(trace, "log open/release/read/write callbacks: 0 = off, 1 = on");

struct sbpipe_dev {
	char *buf;			/* dynamically allocated ring buffer */
	size_t head;			/* read index: [0, capacity) */
	size_t tail;			/* write index: [0, capacity) */
	size_t count;			/* valid unread bytes: [0, capacity] */
	unsigned int readers;		/* number of open read handles */
	unsigned int writers;		/* number of open write handles */
	struct mutex lock;		/* protects all fields above */
	wait_queue_head_t readq;	/* readers wait for data or EOF */
	wait_queue_head_t writeq;	/* writers wait for free space */
	struct cdev cdev;		/* char device entry */
};

static struct sbpipe_dev devs[NDEVS];	/* independent state per device */
static dev_t base_dev;			/* dynamically allocated major/minor base */
static struct class *sb_class;		/* /sys/class/sbpipe */

static dev_t sb_devt(int i)
{
	return MKDEV(MAJOR(base_dev), MINOR(base_dev) + i);
}

static bool sbpipe_can_read(struct sbpipe_dev *dev)
{
	return READ_ONCE(dev->count) > 0 || READ_ONCE(dev->writers) == 0;
}

static bool sbpipe_can_write(struct sbpipe_dev *dev, size_t need)
{
	size_t c = READ_ONCE(dev->count);

	return (c < capacity) && (capacity - c >= need);
}

static int sbpipe_open(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *dev =
		container_of(inode->i_cdev, struct sbpipe_dev, cdev);

	/* Stream device: clears FMODE_LSEEK so lseek() returns -ESPIPE */
	stream_open(inode, file);
	file->private_data = dev;

	mutex_lock(&dev->lock);
	if (file->f_mode & FMODE_READ)
		dev->readers++;
	if (file->f_mode & FMODE_WRITE)
		WRITE_ONCE(dev->writers, dev->writers + 1);
	mutex_unlock(&dev->lock);

	if (trace)
		pr_info("sbpipe: open minor %u (dev %td, mode=0x%x, flags=0x%x)\n",
			iminor(inode), dev - devs, file->f_mode, file->f_flags);
	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *dev = file->private_data;
	bool wake_readers = false;

	mutex_lock(&dev->lock);
	if ((file->f_mode & FMODE_READ) && dev->readers > 0)
		dev->readers--;
	if ((file->f_mode & FMODE_WRITE) && dev->writers > 0) {
		WRITE_ONCE(dev->writers, dev->writers - 1);
		if (dev->writers == 0)
			wake_readers = true;
	}
	mutex_unlock(&dev->lock);

	/* Wake all waiting readers so they observe EOF when buffer is empty */
	if (wake_readers)
		wake_up_interruptible(&dev->readq);

	if (trace)
		pr_info("sbpipe: release dev %td (wake_readers=%d)\n",
			dev - devs, wake_readers);
	return 0;
}

static ssize_t sbpipe_read(struct file *file, char __user *buf,
			   size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = file->private_data;
	size_t head, cur_count, n, first, second;
	int ret;

	(void)ppos;

	if (count == 0)
		return 0;

#ifndef SBPIPE_BUGGY_NOLOCK
	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;
#endif

	while (READ_ONCE(dev->count) == 0) {
		if (READ_ONCE(dev->writers) == 0) {
#ifndef SBPIPE_BUGGY_NOLOCK
			mutex_unlock(&dev->lock);
#endif
			return 0;	/* EOF: empty and no active writer */
		}
		if (file->f_flags & O_NONBLOCK) {
#ifndef SBPIPE_BUGGY_NOLOCK
			mutex_unlock(&dev->lock);
#endif
			return -EAGAIN;
		}
#ifndef SBPIPE_BUGGY_NOLOCK
		mutex_unlock(&dev->lock);
#endif
		ret = wait_event_interruptible(dev->readq, sbpipe_can_read(dev));
		if (ret)
			return ret;	/* -ERESTARTSYS */
#ifndef SBPIPE_BUGGY_NOLOCK
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
#endif
	}

	head = dev->head % capacity;
	cur_count = dev->count;
	if (cur_count > capacity)
		cur_count = capacity;

	n = min_t(size_t, count, cur_count);
	first = min_t(size_t, n, capacity - head);
	second = n - first;

	/* Copy out BEFORE updating head/count so -EFAULT leaves buffer intact */
	if (copy_to_user(buf, dev->buf + head, first)) {
#ifndef SBPIPE_BUGGY_NOLOCK
		mutex_unlock(&dev->lock);
#endif
		return -EFAULT;
	}
	if (second > 0 && copy_to_user(buf + first, dev->buf, second)) {
#ifndef SBPIPE_BUGGY_NOLOCK
		mutex_unlock(&dev->lock);
#endif
		return -EFAULT;
	}

	dev->head = (head + n) % capacity;
#ifdef SBPIPE_BUGGY_NOLOCK
	/* Fault-injection mode: non-atomic update without lock */
	if (dev->count >= n)
		WRITE_ONCE(dev->count, dev->count - n);
	else
		WRITE_ONCE(dev->count, 0);
#else
	WRITE_ONCE(dev->count, dev->count - n);
	mutex_unlock(&dev->lock);
#endif

	wake_up_interruptible(&dev->writeq);

	if (trace)
		pr_info("sbpipe: read %zu bytes from dev %td\n", n, dev - devs);
	return (ssize_t)n;
}

static ssize_t sbpipe_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = file->private_data;
	size_t need, tail, cur_count, free_space, n, first, second;
	int ret;

	(void)ppos;

	if (count == 0)
		return 0;

	/* Writes up to 64 bytes must be stored completely in one atomic step */
	need = (count <= SBPIPE_ATOMIC_MAX) ? count : 1;

#ifndef SBPIPE_BUGGY_NOLOCK
	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;
#endif

	for (;;) {
		cur_count = READ_ONCE(dev->count);
		if (cur_count > capacity)
			cur_count = capacity;
		free_space = capacity - cur_count;

		if (free_space >= need)
			break;

		if (file->f_flags & O_NONBLOCK) {
#ifndef SBPIPE_BUGGY_NOLOCK
			mutex_unlock(&dev->lock);
#endif
			return -EAGAIN;
		}
#ifndef SBPIPE_BUGGY_NOLOCK
		mutex_unlock(&dev->lock);
#endif
		ret = wait_event_interruptible(dev->writeq,
					       sbpipe_can_write(dev, need));
		if (ret)
			return ret;	/* -ERESTARTSYS */
#ifndef SBPIPE_BUGGY_NOLOCK
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
#endif
	}

	tail = dev->tail % capacity;
	cur_count = dev->count;
	if (cur_count > capacity)
		cur_count = capacity;
	free_space = capacity - cur_count;

	n = min_t(size_t, count, free_space);
	if (n == 0) {
#ifndef SBPIPE_BUGGY_NOLOCK
		mutex_unlock(&dev->lock);
#endif
		return -EAGAIN;
	}
	first = min_t(size_t, n, capacity - tail);
	second = n - first;

	/*
	 * Copy only into unused slots [tail, tail + n).
	 * Because head/tail/count are NOT updated until copy_from_user()
	 * succeeds completely, -EFAULT leaves logical buffer state unchanged.
	 */
	if (copy_from_user(dev->buf + tail, buf, first)) {
#ifndef SBPIPE_BUGGY_NOLOCK
		mutex_unlock(&dev->lock);
#endif
		return -EFAULT;
	}
	if (second > 0 && copy_from_user(dev->buf, buf + first, second)) {
#ifndef SBPIPE_BUGGY_NOLOCK
		mutex_unlock(&dev->lock);
#endif
		return -EFAULT;
	}

	dev->tail = (tail + n) % capacity;
#ifdef SBPIPE_BUGGY_NOLOCK
	/* Fault-injection mode: non-atomic update without lock */
	WRITE_ONCE(dev->count, min_t(size_t, dev->count + n, capacity));
#else
	WRITE_ONCE(dev->count, dev->count + n);
	mutex_unlock(&dev->lock);
#endif

	wake_up_interruptible(&dev->readq);

	if (trace)
		pr_info("sbpipe: write %zu bytes to dev %td\n", n, dev - devs);
	return (ssize_t)n;
}

static __poll_t sbpipe_poll(struct file *file, poll_table *wait)
{
	struct sbpipe_dev *dev = file->private_data;
	__poll_t mask = 0;

	/* Register wait queues BEFORE inspecting shared state */
	poll_wait(file, &dev->readq, wait);
	poll_wait(file, &dev->writeq, wait);

	mutex_lock(&dev->lock);
	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	else if (dev->writers == 0)
		mask |= EPOLLIN | EPOLLRDNORM | EPOLLHUP;

	if (dev->count < capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;
	mutex_unlock(&dev->lock);

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner		= THIS_MODULE,
	.open		= sbpipe_open,
	.release	= sbpipe_release,
	.read		= sbpipe_read,
	.write		= sbpipe_write,
	.poll		= sbpipe_poll,
};

static int __init sbpipe_init(void)
{
	struct device *d;
	int ret, i;

	if (trace != 0 && trace != 1) {
		pr_err("sbpipe: trace must be 0 or 1, got %d\n", trace);
		return -EINVAL;
	}
	if (capacity < SBPIPE_ATOMIC_MAX || capacity > SBPIPE_MAX_CAP) {
		pr_err("sbpipe: capacity must be in [%u, %u], got %u\n",
		       SBPIPE_ATOMIC_MAX, SBPIPE_MAX_CAP, capacity);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&base_dev, 0, NDEVS, "sbpipe");
	if (ret)
		return ret;

	sb_class = class_create("sbpipe");
	if (IS_ERR(sb_class)) {
		ret = PTR_ERR(sb_class);
		goto err_unregister;
	}

	for (i = 0; i < NDEVS; i++) {
		devs[i].buf = kvzalloc(capacity, GFP_KERNEL);
		if (!devs[i].buf) {
			ret = -ENOMEM;
			goto err_devices;
		}
		devs[i].head = 0;
		devs[i].tail = 0;
		devs[i].count = 0;
		devs[i].readers = 0;
		devs[i].writers = 0;
		mutex_init(&devs[i].lock);
		init_waitqueue_head(&devs[i].readq);
		init_waitqueue_head(&devs[i].writeq);

		cdev_init(&devs[i].cdev, &sbpipe_fops);
		devs[i].cdev.owner = THIS_MODULE;
		ret = cdev_add(&devs[i].cdev, sb_devt(i), 1);
		if (ret)
			goto err_buf;

		d = device_create(sb_class, NULL, sb_devt(i), NULL,
				  "sbpipe%d", i);
		if (IS_ERR(d)) {
			ret = PTR_ERR(d);
			goto err_cdev;
		}
	}

#ifdef SBPIPE_BUGGY_NOLOCK
	pr_info("sbpipe_buggy: loaded FAULT-INJECTION build (NO LOCK)\n");
#endif
	pr_info("sbpipe: loaded %d devices at %u:%u (capacity=%u, trace=%d)\n",
		NDEVS, MAJOR(base_dev), MINOR(base_dev), capacity, trace);
	return 0;

err_cdev:
	cdev_del(&devs[i].cdev);
err_buf:
	mutex_destroy(&devs[i].lock);
	kvfree(devs[i].buf);
	devs[i].buf = NULL;
err_devices:
	while (--i >= 0) {
		device_destroy(sb_class, sb_devt(i));
		cdev_del(&devs[i].cdev);
		mutex_destroy(&devs[i].lock);
		kvfree(devs[i].buf);
		devs[i].buf = NULL;
	}
	class_destroy(sb_class);
err_unregister:
	unregister_chrdev_region(base_dev, NDEVS);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i = NDEVS;

	while (--i >= 0) {
		device_destroy(sb_class, sb_devt(i));
		cdev_del(&devs[i].cdev);
		mutex_destroy(&devs[i].lock);
		kvfree(devs[i].buf);
		devs[i].buf = NULL;
	}
	class_destroy(sb_class);
	unregister_chrdev_region(base_dev, NDEVS);
	pr_info("sbpipe: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("son1805");
MODULE_DESCRIPTION("sbpipe: pipe-like character device driver (ELT3297 final)");
