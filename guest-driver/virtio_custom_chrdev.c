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

	/* Reusable coherent bounce buffers for VIRTIO_CUSTOM_IOC_DMA_COPY */
	struct mutex copy_lock;
	void *copy_src;
	dma_addr_t copy_src_dma;
	void *copy_dst;
	dma_addr_t copy_dst_dma;
	size_t copy_buf_size;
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
	mutex_init(&ctx->copy_lock);
	filp->private_data = ctx;

	return 0;
}

static int virtio_custom_chrdev_release(struct inode *inode, struct file *filp)
{
	struct virtio_custom_file_ctx *ctx = filp->private_data;

	/* Free the coherent DMA buffers once all VMAs and FD references are gone. */
	if (ctx) {
		struct device *dma_dev = ctx->custom->vdev->dev.parent;

		if (ctx->buf)
			dma_free_coherent(dma_dev, ctx->buf_size, ctx->buf, ctx->dma_addr);
		if (ctx->copy_src)
			dma_free_coherent(dma_dev, ctx->copy_buf_size,
					  ctx->copy_src, ctx->copy_src_dma);
		if (ctx->copy_dst)
			dma_free_coherent(dma_dev, ctx->copy_buf_size,
					  ctx->copy_dst, ctx->copy_dst_dma);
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
 * Grow per-FD coherent bounce buffers used by VIRTIO_CUSTOM_IOC_DMA_COPY.
 * Caller must hold ctx->copy_lock.
 */
static int virtio_custom_ensure_copy_bufs(struct virtio_custom_file_ctx *ctx, size_t len)
{
	struct device *dma_dev = ctx->custom->vdev->dev.parent;
	size_t alloc_size;
	void *new_src, *new_dst;
	dma_addr_t new_src_dma, new_dst_dma;

	if (len <= ctx->copy_buf_size)
		return 0;

	alloc_size = PAGE_ALIGN(len);
	new_src = dma_alloc_coherent(dma_dev, alloc_size, &new_src_dma, GFP_KERNEL);
	if (!new_src)
		return -ENOMEM;

	new_dst = dma_alloc_coherent(dma_dev, alloc_size, &new_dst_dma, GFP_KERNEL);
	if (!new_dst) {
		dma_free_coherent(dma_dev, alloc_size, new_src, new_src_dma);
		return -ENOMEM;
	}

	if (ctx->copy_src)
		dma_free_coherent(dma_dev, ctx->copy_buf_size,
				  ctx->copy_src, ctx->copy_src_dma);
	if (ctx->copy_dst)
		dma_free_coherent(dma_dev, ctx->copy_buf_size,
				  ctx->copy_dst, ctx->copy_dst_dma);

	ctx->copy_src = new_src;
	ctx->copy_src_dma = new_src_dma;
	ctx->copy_dst = new_dst;
	ctx->copy_dst_dma = new_dst_dma;
	ctx->copy_buf_size = alloc_size;

	return 0;
}

/*
 * Handle VIRTIO_CUSTOM_IOC_DMA_COPY: traditional copy_from_user() / DMA /
 * copy_to_user() path reusing per-FD coherent bounce buffers so benchmarks
 * isolate user-kernel copy overhead rather than allocation latency.
 */
static long virtio_custom_chrdev_ioctl_copy(struct virtio_custom_file_ctx *ctx,
					    unsigned long arg)
{
	struct virtio_custom_dma_copy_req req;
	struct virtio_custom_dma_resp resp = { 0 };
	int ret;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	if (req.len == 0 || req.len > VIRTIO_CUSTOM_MAX_MMAP_SIZE)
		return -EINVAL;

	switch (req.opcode) {
	case VIRTIO_CUSTOM_DMA_COPY:
	case VIRTIO_CUSTOM_DMA_INVERT:
		if (req.src_uptr == 0 || req.dst_uptr == 0)
			return -EINVAL;
		break;
	case VIRTIO_CUSTOM_DMA_FILL:
		if (req.dst_uptr == 0)
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}

	mutex_lock(&ctx->copy_lock);
	ret = virtio_custom_ensure_copy_bufs(ctx, req.len);
	if (ret) {
		mutex_unlock(&ctx->copy_lock);
		return ret;
	}

	if (req.opcode == VIRTIO_CUSTOM_DMA_COPY ||
	    req.opcode == VIRTIO_CUSTOM_DMA_INVERT) {
		if (copy_from_user(ctx->copy_src,
				   (const void __user *)(uintptr_t)req.src_uptr,
				   req.len)) {
			mutex_unlock(&ctx->copy_lock);
			return -EFAULT;
		}
		ret = virtio_custom_do_dma(ctx->custom, req.opcode,
					   ctx->copy_src_dma, ctx->copy_dst_dma,
					   req.len, req.pattern, &resp);
	} else {
		ret = virtio_custom_do_dma(ctx->custom, req.opcode,
					   0, ctx->copy_dst_dma,
					   req.len, req.pattern, &resp);
	}

	if (ret == 0 && copy_to_user((void __user *)(uintptr_t)req.dst_uptr,
				     ctx->copy_dst, req.len)) {
		mutex_unlock(&ctx->copy_lock);
		return -EFAULT;
	}
	mutex_unlock(&ctx->copy_lock);

	req.status = resp.status;
	req.transferred = resp.transferred;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;

	return ret;
}

/*
 * Handle VIRTIO_CUSTOM_IOC_DMA (zero-copy mmap) and VIRTIO_CUSTOM_IOC_DMA_COPY
 * (copy_from_user / copy_to_user comparison path).
 */
static long virtio_custom_chrdev_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct virtio_custom_file_ctx *ctx = filp->private_data;
	struct virtio_custom_dma_req req;
	struct virtio_custom_dma_resp resp = { 0 };
	dma_addr_t dma_base, src_dma = 0, dst_dma = 0;
	size_t buf_size;
	int ret;

	if (cmd == VIRTIO_CUSTOM_IOC_DMA_COPY)
		return virtio_custom_chrdev_ioctl_copy(ctx, arg);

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
