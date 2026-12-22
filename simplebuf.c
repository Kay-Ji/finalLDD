/* ELT3297: simplebuf - a memory-backed character device
 * Two devices */
#include <linux/init.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/minmax.h>
#include <linux/cdev.h>
#include <linux/device.h>

#define BUF_SIZE	128
#define NDEVS		2

static int trace;
module_param(trace, int, 0444);
MODULE_PARM_DESC(trace, "log each callback: 0 = off, 1 = on");

struct simplebuf_dev {
	char	data[BUF_SIZE];		/* the bytes          */
	size_t	len;			/* how many are valid */
	struct cdev cdev;		/* its entry in the char-device map */
};

static struct simplebuf_dev devs[NDEVS];	/* one per device: state is not shared */
static dev_t base_dev;			/* our first number: the kernel picks it */
static struct class *sb_class;		/* /sys/class/simplebuf */

static dev_t sb_devt(int i)		/* the number of device i */
{
	return MKDEV(MAJOR(base_dev), MINOR(base_dev) + i);
}

static int simplebuf_open(struct inode *inode, struct file *file)
{
	struct simplebuf_dev *dev =		/* 1 find */
		container_of(inode->i_cdev, struct simplebuf_dev, cdev);

	file->private_data = dev;		/* 2 park */
	if (trace)
		pr_info("simplebuf: open, minor %u (dev %td)\n",
			iminor(inode), dev - devs);
	return 0;
}

static int simplebuf_release(struct inode *inode, struct file *file)
{
	struct simplebuf_dev *dev = file->private_data;

	if (trace)
		pr_info("simplebuf: release, dev %td\n", dev - devs);
	return 0;
}

static ssize_t simplebuf_read(struct file *file, char __user *buf,
			      size_t count, loff_t *ppos)
{
	struct simplebuf_dev *dev = file->private_data;	/* 3 use */
	size_t n;

	if (*ppos >= dev->len)				/* 1 EOF     */
		return 0;
	n = min_t(size_t, count, dev->len - *ppos);	/* 2 clamp   */
	if (copy_to_user(buf, dev->data + *ppos, n))	/* 3 copy    */
		return -EFAULT;
	*ppos += n;					/* 4 advance */
	return n;					/* 5 return  */
}

static ssize_t simplebuf_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	struct simplebuf_dev *dev = file->private_data;

	if (count > sizeof(dev->data))
		return -ENOSPC;			/* reject oversize */
	if (count == 0)
		return 0;			/* keep old data   */
	dev->len = 0;				/* invalidate      */
	if (copy_from_user(dev->data, buf, count))
		return -EFAULT;
	dev->len = count;			/* commit          */
	if (trace)
		pr_info("simplebuf: write %zu bytes to dev %td: %.*s",
			count, dev - devs, (int)dev->len, dev->data);
	return count;				/* bytes consumed  */
}

static loff_t simplebuf_llseek(struct file *file, loff_t off, int whence)
{
	struct simplebuf_dev *dev = file->private_data;
	loff_t pos;					/* draft  */

	switch (whence) {
	case SEEK_SET: pos = off;               break;
	case SEEK_CUR: pos = file->f_pos + off; break;
	case SEEK_END: pos = dev->len + off;    break;
	default:       return -EINVAL;
	}
	if (pos < 0 || pos > sizeof(dev->data))		/* check  */
		return -EINVAL;
	file->f_pos = pos;				/* commit */
	return pos;
}

/* One table of code for every device: code is shared, state is not */
static const struct file_operations simplebuf_fops = {
	.owner		= THIS_MODULE,	/* pin the module while a file is open */
	.open		= simplebuf_open,
	.release	= simplebuf_release,
	.read		= simplebuf_read,
	.write		= simplebuf_write,
	.llseek		= simplebuf_llseek,
};

static int __init simplebuf_init(void)
{
	struct device *d;
	int ret, i;			/* i signed: the ladder counts down past 0 */

	pr_info("simplebuf: init started\n");
	if (trace != 0 && trace != 1) {
		pr_err("simplebuf: trace must be 0 or 1, got %d\n", trace);
		return -EINVAL;		/* exit() will not be called */
	}
	ret = alloc_chrdev_region(&base_dev, 0, NDEVS, "simplebuf");
	if (ret)
		return ret;		/* first resource: nothing to undo */

	sb_class = class_create("simplebuf");
	if (IS_ERR(sb_class)) {
		ret = PTR_ERR(sb_class);
		goto err_unregister;
	}

	for (i = 0; i < NDEVS; i++) {
		cdev_init(&devs[i].cdev, &simplebuf_fops);
		devs[i].cdev.owner = THIS_MODULE;	/* after cdev_init(): it zeroes the cdev */
		ret = cdev_add(&devs[i].cdev, sb_devt(i), 1);	/* live from here on */
		if (ret)
			goto err_devices;

		/* announce AFTER cdev_add(): the node can be opened at once */
		d = device_create(sb_class, NULL, sb_devt(i), NULL, "simplebuf%d", i);
		if (IS_ERR(d)) {
			ret = PTR_ERR(d);
			goto err_cdev;
		}
	}

	pr_info("simplebuf: loaded, %d devices at %u:%u (trace=%d)\n",
		NDEVS, MAJOR(base_dev), MINOR(base_dev), trace);
	return 0;

err_cdev:
	cdev_del(&devs[i].cdev);	/* device i's own half */
err_devices:
	while (--i >= 0) {		/* devices i-1 .. 0, newest first */
		device_destroy(sb_class, sb_devt(i));
		cdev_del(&devs[i].cdev);
	}
	class_destroy(sb_class);
err_unregister:
	unregister_chrdev_region(base_dev, NDEVS);
	return ret;
}

static void __exit simplebuf_exit(void)
{
	int i = NDEVS;

	while (--i >= 0) {		/* the same ladder, every device built */
		device_destroy(sb_class, sb_devt(i));	/* the node goes */
		cdev_del(&devs[i].cdev);		/* no new opens */
	}
	class_destroy(sb_class);
	unregister_chrdev_region(base_dev, NDEVS);	/* same first, same count */
	pr_info("simplebuf: unloaded\n");
}

module_init(simplebuf_init);
module_exit(simplebuf_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("simplebuf: memory-backed character device (LDD demo)");
