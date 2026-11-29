// SPDX-License-Identifier: GPL-2.0
/*
 * Virtio Custom Driver - Character Device Interface (/dev/virtio_custom)
 *
 * Exposes a zero-copy mmap() + ioctl() interface to user space backed by
 * per-FD coherent DMA buffers (dma_alloc_coherent / dma_mmap_coherent).
 */

#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/dma-mapping.h>
#include <linux/miscdevice.h>

#include "virtio_custom.h"

#define VIRTIO_CUSTOM_MAX_MMAP_SIZE (16 * 1024 * 1024)

/*
 * Per-open-file-descriptor context.
 *
 * Each open("/dev/virtio_custom") gets its own coherent DMA buffer on the
 * first mmap() call. Because a mapped VMA holds a reference to struct file,
 * release() will not run until both munmap() and close() have completed,
 * keeping (buf, dma_addr, buf_size) valid for the entire lifetime of the FD.
 */
struct virtio_custom_file_ctx {
	struct virtio_custom *custom;
	struct mutex mmap_lock; /* Serializes one-time mmap() buffer allocation */
	void *buf;              /* Kernel virtual address of coherent DMA buffer */
	dma_addr_t dma_addr;    /* Bus / Guest Physical Address (GPA) for QEMU DMA */
	size_t buf_size;        /* Mapped buffer length in bytes */
};

static int virtio_custom_chrdev_open(struct inode *inode, struct file *filp)
{
	/*
	 * misc_open() pre-populates filp->private_data with &custom->miscdev,
	 * allowing us to recover the owning virtio_custom instance without globals.
	 */
	struct miscdevice *mdev = filp->private_data;
	struct virtio_custom *custom = container_of(mdev, struct virtio_custom, miscdev);
	struct virtio_custom_file_ctx *ctx;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->custom = custom;
	mutex_init(&ctx->mmap_lock);
	filp->private_data = ctx;

	return 0;
}

static int virtio_custom_chrdev_release(struct inode *inode, struct file *filp)
{
	struct virtio_custom_file_ctx *ctx = filp->private_data;

	/* Free the coherent DMA buffer once all VMAs and FD references are gone. */
	if (ctx) {
		if (ctx->buf) {
			struct device *dma_dev = ctx->custom->vdev->dev.parent;

			dma_free_coherent(dma_dev, ctx->buf_size, ctx->buf, ctx->dma_addr);
		}
		kfree(ctx);
	}

	return 0;
}

/*
 * Allocate a DMA-coherent buffer on the parent PCI transport device and map it
 * directly into user space (zero-copy). Only one mmap() per FD is permitted.
 */
static int virtio_custom_chrdev_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct virtio_custom_file_ctx *ctx = filp->private_data;
	struct device *dma_dev = ctx->custom->vdev->dev.parent;
	size_t size = vma->vm_end - vma->vm_start;
	void *buf;
	dma_addr_t dma_addr;
	int ret;

	/* Require offset 0 and a bounded, non-zero mapping size. */
	if (vma->vm_pgoff != 0)
		return -EINVAL;

	if (size == 0 || size > VIRTIO_CUSTOM_MAX_MMAP_SIZE)
		return -EINVAL;

	mutex_lock(&ctx->mmap_lock);
	if (ctx->buf) {
		mutex_unlock(&ctx->mmap_lock);
		return -EBUSY;
	}

	/* Allocate physically contiguous, cache-coherent RAM for hardware DMA. */
	buf = dma_alloc_coherent(dma_dev, size, &dma_addr, GFP_KERNEL);
	if (!buf) {
		mutex_unlock(&ctx->mmap_lock);
		return -ENOMEM;
	}

	/* Map the DMA buffer into user space with architecture-appropriate pgprot. */
	ret = dma_mmap_coherent(dma_dev, vma, buf, dma_addr, size);
	if (ret) {
		dma_free_coherent(dma_dev, size, buf, dma_addr);
		mutex_unlock(&ctx->mmap_lock);
		return ret;
	}

	ctx->buf = buf;
	ctx->dma_addr = dma_addr;
	ctx->buf_size = size;
	mutex_unlock(&ctx->mmap_lock);

	return 0;
}

/*
 * Handle VIRTIO_CUSTOM_IOC_DMA: validate user-provided byte offsets within the
 * mmap'd DMA buffer, translate them into DMA addresses, and submit the request
 * to the Virtqueue DMA engine.
 */
static long virtio_custom_chrdev_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct virtio_custom_file_ctx *ctx = filp->private_data;
	struct virtio_custom_dma_req req;
	struct virtio_custom_dma_resp resp = { 0 };
	dma_addr_t dma_base, src_dma = 0, dst_dma = 0;
	size_t buf_size;
	int ret;

	if (cmd != VIRTIO_CUSTOM_IOC_DMA)
		return -ENOTTY;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	/*
	 * Snapshot coherent buffer metadata under mmap_lock, then release the
	 * mutex immediately so concurrent ioctl() calls on the same FD execute
	 * in parallel through the per-request Virtqueue path.
	 */
	mutex_lock(&ctx->mmap_lock);
	dma_base = ctx->dma_addr;
	buf_size = ctx->buf_size;
	mutex_unlock(&ctx->mmap_lock);

	/* Reject calls before mmap() or with invalid transfer length. */
	if (buf_size == 0 || req.len == 0 || req.len > buf_size)
		return -EINVAL;

	/*
	 * Overflow-safe bounds check: ensure [offset, offset + len) stays strictly
	 * inside the caller's mmap'd coherent DMA buffer.
	 */
	switch (req.opcode) {
	case VIRTIO_CUSTOM_DMA_COPY:
	case VIRTIO_CUSTOM_DMA_INVERT:
		if (req.src_offset > buf_size || req.len > buf_size - req.src_offset)
			return -EINVAL;
		if (req.dst_offset > buf_size || req.len > buf_size - req.dst_offset)
			return -EINVAL;
		src_dma = dma_base + req.src_offset;
		dst_dma = dma_base + req.dst_offset;
		break;
	case VIRTIO_CUSTOM_DMA_FILL:
		if (req.dst_offset > buf_size || req.len > buf_size - req.dst_offset)
			return -EINVAL;
		dst_dma = dma_base + req.dst_offset;
		break;
	default:
		return -EINVAL;
	}

	/* Submit the DMA descriptor via Virtqueue and block until completion IRQ. */
	ret = virtio_custom_do_dma(ctx->custom, req.opcode,
				   src_dma, dst_dma,
				   req.len, req.pattern, &resp);

	/* Propagate hardware status and byte count back to user space. */
	req.status = resp.status;
	req.transferred = resp.transferred;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;

	return ret;
}

static const struct file_operations virtio_custom_fops = {
	.owner          = THIS_MODULE,
	.open           = virtio_custom_chrdev_open,
	.release        = virtio_custom_chrdev_release,
	.mmap           = virtio_custom_chrdev_mmap,
	.unlocked_ioctl = virtio_custom_chrdev_ioctl,
};

int virtio_custom_chrdev_init(struct virtio_custom *custom)
{
	int ret;

	custom->miscdev.minor  = MISC_DYNAMIC_MINOR;
	custom->miscdev.name   = "virtio_custom";
	custom->miscdev.fops   = &virtio_custom_fops;
	custom->miscdev.parent = &custom->vdev->dev;

	ret = misc_register(&custom->miscdev);
	if (ret)
		dev_err(&custom->vdev->dev, "Failed to register /dev/virtio_custom: %d\n", ret);

	return ret;
}

void virtio_custom_chrdev_cleanup(struct virtio_custom *custom)
{
	misc_deregister(&custom->miscdev);
}
