// SPDX-License-Identifier: GPL-2.0-only
/*
 * ugnss - userspace virtual GNSS device driver.
 *
 * Each open() of /dev/ugnss can create one standard /dev/gnssN device via
 * UGNSS_IOCTL_CREATE.
 *   - write() pushes raw GNSS stream bytes (e.g. NMEA-0183) via
 *     gnss_insert_raw() when a consumer holds /dev/gnssN open (bytes written
 *     while closed are silently dropped so daemons do not stall or error).
 *   - read()/poll() delivers struct ugnss_event notifications for
 *     UGNSS_EV_OPEN (consumer count 0 -> 1), UGNSS_EV_CLOSE (1 -> 0), and
 *     UGNSS_EV_WRITE (raw bytes written to /dev/gnssN by a consumer).
 *   - Closing /dev/ugnss cleanly deregisters /dev/gnssN.
 *
 * Lock ordering:
 *   state_lock (create/release lifecycle) must never be taken inside
 *   gnss_operations callbacks.  dev_lock protects ev_list, ev_count,
 *   is_open, closing, and serialises gnss_insert_raw().
 */

#include <linux/gnss.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "ugnss.h"

#define UGNSS_EV_QUEUE_MAX	64
#define UGNSS_TX_CHUNK_MAX	4096

struct ugnss_ev_node {
	struct list_head list;
	struct ugnss_event ev;
};

struct ugnss_dev {
	struct mutex state_lock;	/* protects gdev registration */
	struct mutex dev_lock;		/* protects state below + gnss_insert_raw */
	struct gnss_device *gdev;
	struct list_head ev_list;
	unsigned int ev_count;
	wait_queue_head_t ev_wq;
	bool is_open;
	bool closing;
};

static struct miscdevice ugnss_misc;

static int ugnss_queue_event(struct ugnss_dev *ug, __u32 type,
			     const unsigned char *data, size_t len)
{
	struct ugnss_ev_node *node;

	if (len > UGNSS_WRITE_MAX)
		return -EINVAL;

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node)
		return -ENOMEM;

	node->ev.type = type;
	node->ev.len = (__u32)len;
	if (len && data)
		memcpy(node->ev.data, data, len);

	mutex_lock(&ug->dev_lock);
	if (ug->closing) {
		mutex_unlock(&ug->dev_lock);
		kfree(node);
		return -ENODEV;
	}
	if (type == UGNSS_EV_OPEN)
		ug->is_open = true;
	else if (type == UGNSS_EV_CLOSE)
		ug->is_open = false;

	if (ug->ev_count >= UGNSS_EV_QUEUE_MAX) {
		struct ugnss_ev_node *oldest;

		/* Always drop the oldest write event first; fall back to head. */
		oldest = list_first_entry(&ug->ev_list, struct ugnss_ev_node, list);
		list_del(&oldest->list);
		kfree(oldest);
		ug->ev_count--;
	}
	list_add_tail(&node->list, &ug->ev_list);
	ug->ev_count++;
	mutex_unlock(&ug->dev_lock);

	wake_up_interruptible(&ug->ev_wq);
	return 0;
}

static int ugnss_gnss_open(struct gnss_device *gdev)
{
	struct ugnss_dev *ug = gnss_get_drvdata(gdev);

	/*
	 * Do not block callers opening /dev/gnssN waiting for the daemon to
	 * power up or upload firmware; queue the notification and return.
	 */
	return ugnss_queue_event(ug, UGNSS_EV_OPEN, NULL, 0);
}

static void ugnss_gnss_close(struct gnss_device *gdev)
{
	struct ugnss_dev *ug = gnss_get_drvdata(gdev);

	ugnss_queue_event(ug, UGNSS_EV_CLOSE, NULL, 0);
}

static int ugnss_gnss_write_raw(struct gnss_device *gdev,
				const unsigned char *buf, size_t count)
{
	struct ugnss_dev *ug = gnss_get_drvdata(gdev);
	size_t off = 0;
	int ret;

	while (off < count) {
		size_t chunk = min_t(size_t, count - off, UGNSS_WRITE_MAX);

		ret = ugnss_queue_event(ug, UGNSS_EV_WRITE, buf + off, chunk);
		if (ret)
			return off ? (int)off : ret;
		off += chunk;
	}
	return (int)count;
}

static const struct gnss_operations ugnss_gnss_ops = {
	.open		= ugnss_gnss_open,
	.close		= ugnss_gnss_close,
	.write_raw	= ugnss_gnss_write_raw,
};

static int ugnss_open(struct inode *inode, struct file *file)
{
	struct ugnss_dev *ug;

	ug = kzalloc(sizeof(*ug), GFP_KERNEL);
	if (!ug)
		return -ENOMEM;

	mutex_init(&ug->state_lock);
	mutex_init(&ug->dev_lock);
	INIT_LIST_HEAD(&ug->ev_list);
	init_waitqueue_head(&ug->ev_wq);

	file->private_data = ug;
	return stream_open(inode, file);
}

static int ugnss_release(struct inode *inode, struct file *file)
{
	struct ugnss_dev *ug = file->private_data;
	struct ugnss_ev_node *node, *tmp;
	struct gnss_device *gdev;

	mutex_lock(&ug->dev_lock);
	ug->closing = true;
	ug->is_open = false;
	mutex_unlock(&ug->dev_lock);

	wake_up_interruptible(&ug->ev_wq);

	mutex_lock(&ug->state_lock);
	gdev = ug->gdev;
	ug->gdev = NULL;
	mutex_unlock(&ug->state_lock);

	if (gdev) {
		gnss_deregister_device(gdev);
		gnss_put_device(gdev);
	}

	mutex_lock(&ug->dev_lock);
	list_for_each_entry_safe(node, tmp, &ug->ev_list, list) {
		list_del(&node->list);
		kfree(node);
	}
	ug->ev_count = 0;
	mutex_unlock(&ug->dev_lock);

	kfree(ug);
	return 0;
}

static ssize_t ugnss_read(struct file *file, char __user *buf,
			  size_t count, loff_t *pos)
{
	struct ugnss_dev *ug = file->private_data;
	struct ugnss_ev_node *node;
	int ret;

	if (count < sizeof(struct ugnss_event))
		return -EINVAL;

	for (;;) {
		mutex_lock(&ug->dev_lock);
		if (!list_empty(&ug->ev_list)) {
			node = list_first_entry(&ug->ev_list,
						struct ugnss_ev_node, list);
			list_del(&node->list);
			ug->ev_count--;
			mutex_unlock(&ug->dev_lock);
			break;
		}
		if (ug->closing) {
			mutex_unlock(&ug->dev_lock);
			return 0;
		}
		mutex_unlock(&ug->dev_lock);

		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;

		ret = wait_event_interruptible(ug->ev_wq,
					       ug->closing ||
					       READ_ONCE(ug->ev_count) > 0);
		if (ret)
			return -ERESTARTSYS;
	}

	ret = copy_to_user(buf, &node->ev, sizeof(node->ev)) ?
	      -EFAULT : (int)sizeof(node->ev);
	kfree(node);
	return ret;
}

static ssize_t ugnss_write(struct file *file, const char __user *buf,
			   size_t count, loff_t *pos)
{
	struct ugnss_dev *ug = file->private_data;
	struct gnss_device *gdev;
	unsigned char *kbuf;
	size_t chunk;
	int ret = 0;

	if (!count)
		return 0;

	mutex_lock(&ug->state_lock);
	gdev = ug->gdev;
	if (!gdev) {
		mutex_unlock(&ug->state_lock);
		return -ENODEV;
	}

	chunk = min_t(size_t, count, UGNSS_TX_CHUNK_MAX);
	kbuf = memdup_user(buf, chunk);
	if (IS_ERR(kbuf)) {
		mutex_unlock(&ug->state_lock);
		return PTR_ERR(kbuf);
	}

	mutex_lock(&ug->dev_lock);
	if (ug->is_open && !ug->closing)
		ret = gnss_insert_raw(gdev, kbuf, chunk);
	else
		ret = (int)chunk;	/* drop silently when closed */
	mutex_unlock(&ug->dev_lock);
	mutex_unlock(&ug->state_lock);

	kfree(kbuf);
	return ret;
}

static __poll_t ugnss_poll(struct file *file, poll_table *wait)
{
	struct ugnss_dev *ug = file->private_data;
	__poll_t mask = EPOLLOUT | EPOLLWRNORM;

	poll_wait(file, &ug->ev_wq, wait);

	mutex_lock(&ug->dev_lock);
	if (!list_empty(&ug->ev_list))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (ug->closing)
		mask |= EPOLLHUP;
	mutex_unlock(&ug->dev_lock);

	return mask;
}

static long ugnss_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ugnss_dev *ug = file->private_data;
	struct ugnss_create req;
	struct gnss_device *gdev;
	__u32 id;
	int ret;

	switch (cmd) {
	case UGNSS_IOCTL_CREATE:
		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		if (req.flags != 0 || req.type >= GNSS_TYPE_COUNT)
			return -EINVAL;

		mutex_lock(&ug->state_lock);
		if (ug->gdev) {
			mutex_unlock(&ug->state_lock);
			return -EEXIST;
		}

		gdev = gnss_allocate_device(ugnss_misc.this_device);
		if (!gdev) {
			mutex_unlock(&ug->state_lock);
			return -ENOMEM;
		}
		gdev->type = (enum gnss_type)req.type;
		gdev->ops = &ugnss_gnss_ops;
		gnss_set_drvdata(gdev, ug);

		ret = gnss_register_device(gdev);
		if (ret) {
			gnss_put_device(gdev);
			mutex_unlock(&ug->state_lock);
			return ret;
		}
		ug->gdev = gdev;
		mutex_unlock(&ug->state_lock);
		return 0;

	case UGNSS_IOCTL_GET_ID:
		mutex_lock(&ug->state_lock);
		if (!ug->gdev) {
			mutex_unlock(&ug->state_lock);
			return -ENODEV;
		}
		id = (__u32)ug->gdev->id;
		mutex_unlock(&ug->state_lock);
		return copy_to_user((void __user *)arg, &id, sizeof(id)) ?
		       -EFAULT : 0;

	default:
		return -ENOTTY;
	}
}

static const struct file_operations ugnss_fops = {
	.owner		= THIS_MODULE,
	.open		= ugnss_open,
	.release	= ugnss_release,
	.read		= ugnss_read,
	.write		= ugnss_write,
	.poll		= ugnss_poll,
	.unlocked_ioctl	= ugnss_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

static struct miscdevice ugnss_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "ugnss",
	.fops	= &ugnss_fops,
};

module_misc_device(ugnss_misc);

MODULE_AUTHOR("gki_world");
MODULE_DESCRIPTION("Userspace virtual GNSS device driver (/dev/ugnss -> /dev/gnssN)");
MODULE_LICENSE("GPL");
