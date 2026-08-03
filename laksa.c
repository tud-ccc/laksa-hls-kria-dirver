// SPDX-License-Identifier: GPL-2.0-only
/*
 * laksa.c - Linux platform driver for Vitis HLS kernels with m_axi
 * interfaces.
 *
 * Exposes /dev/laksa as a character device. Userspace controls the
 * entire lifecycle:
 *   1. Allocate DMA buffers (IOCTL_ALLOC_BUFFER) — sizes set by caller.
 *   2. Write input data into buffers (IOCTL_WRITE_BUFFER).
 *   3. Launch the kernel (IOCTL_START_KERNEL) — caller supplies the AXI Lite
 *      register offsets for each argument from xmain_top_hw.h.
 *   4. Poll for completion (IOCTL_POLL_DONE).
 *   5. Read output data (IOCTL_READ_BUFFER).
 *   6. Free buffers when done (IOCTL_FREE_BUFFER).
 *
 * Nothing about buffer sizes, argument counts, or register offsets is
 * hardcoded — the driver is reusable across different HLS designs.
 *
 * Device tree compatible string: "tud,laksa"
 */

#include "laksa.h"

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

/* --------------------------------------------------------------------------
 * AXI Lite ap_ctrl register bits (Vitis HLS standard layout)
 * -------------------------------------------------------------------------- */
#define AP_START BIT(0) /* write 1 to launch the kernel             */
#define AP_DONE  BIT(1) /* set by HW when kernel finishes           */
#define AP_IDLE  BIT(2) /* set by HW when kernel is idle            */
#define AP_READY BIT(3) /* set by HW when kernel is ready for input */

/* --------------------------------------------------------------------------
 * Internal buffer descriptor
 * -------------------------------------------------------------------------- */
struct hls_buf {
    void* virt;      /* kernel virtual address of the coherent buffer */
    dma_addr_t phys; /* physical address passed to the HLS kernel     */
    size_t size;     /* allocated size in bytes                       */
    bool used;       /* true if this slot is occupied                 */
};

/* --------------------------------------------------------------------------
 * Per-device state
 * -------------------------------------------------------------------------- */
struct hls_dev {
    struct cdev cdev;
    struct device* dev;
    void __iomem* regs;                /* AXI Lite register base       */
    struct hls_buf bufs[HLS_MAX_BUFS]; /* managed DMA buffer pool      */
    struct mutex lock;                 /* serialises all ioctl calls    */
    __u32 ctrl_offset;                 /* saved from last START call,
                                          used by POLL_DONE             */
};

static struct class* hls_class;
static dev_t hls_dev_t;
static struct hls_dev* hls_device;

/* --------------------------------------------------------------------------
 * Helpers
 * -------------------------------------------------------------------------- */

/* Return the first unused buffer slot index, or -ENOMEM if all are full. */
static int find_free_slot(struct hls_dev* dev)
{
    int i;

    for (i = 0; i < HLS_MAX_BUFS; i++)
        if (!dev->bufs[i].used) return i;
    return -ENOMEM;
}

/* Validate a buffer index and confirm the slot is in use. */
static int check_buf(struct hls_dev* dev, __u32 idx)
{
    if (idx >= HLS_MAX_BUFS) {
        pr_err(
            "laksa: buf index %u out of range (max %d)\n",
            idx,
            HLS_MAX_BUFS - 1);
        return -EINVAL;
    }
    if (!dev->bufs[idx].used) {
        pr_err("laksa: buf[%u] is not allocated\n", idx);
        return -EINVAL;
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * File operations
 * -------------------------------------------------------------------------- */

static int hls_open(struct inode* inode, struct file* filp)
{
    filp->private_data = container_of(inode->i_cdev, struct hls_dev, cdev);
    return 0;
}

static long hls_ioctl(struct file* file, unsigned int cmd, unsigned long arg)
{
    struct hls_dev* dev = file->private_data;
    long ret = 0;

    mutex_lock(&dev->lock);

    switch (cmd) {

    /* ------------------------------------------------------------------ */
    case IOCTL_ALLOC_BUFFER:
    {
        /* Allocate a DMA-coherent buffer of the requested size.
         * The assigned buffer index is written back into the struct. */

        struct hls_alloc alloc;
        int slot;

        if (copy_from_user(&alloc, (void __user*)arg, sizeof(alloc))) {
            ret = -EFAULT;
            break;
        }
        if (alloc.size == 0) {
            pr_err("laksa: allocation size cannot be 0\n");
            ret = -EINVAL;
            break;
        }

        slot = find_free_slot(dev);
        if (slot < 0) {
            pr_err("laksa: buffer pool full (%d slots)\n", HLS_MAX_BUFS);
            ret = -ENOMEM;
            break;
        }

        dev->bufs[slot].virt = dma_alloc_coherent(
            dev->dev,
            alloc.size,
            &dev->bufs[slot].phys,
            GFP_KERNEL);
        if (!dev->bufs[slot].virt) {
            pr_err(
                "laksa: dma_alloc_coherent failed for %llu bytes\n",
                alloc.size);
            ret = -ENOMEM;
            break;
        }
        dev->bufs[slot].size = alloc.size;
        dev->bufs[slot].used = true;
        alloc.idx = (__u32)slot;

        if (copy_to_user((void __user*)arg, &alloc, sizeof(alloc))) {
            /* Roll back the allocation if we cannot return the index */
            dma_free_coherent(
                dev->dev,
                dev->bufs[slot].size,
                dev->bufs[slot].virt,
                dev->bufs[slot].phys);
            dev->bufs[slot].used = false;
            ret = -EFAULT;
            break;
        }

        pr_info(
            "laksa: buf[%d] allocated  size=%zu  phys=0x%llx\n",
            slot,
            dev->bufs[slot].size,
            (u64)dev->bufs[slot].phys);
        break;
    }

    /* ------------------------------------------------------------------ */
    case IOCTL_FREE_BUFFER:
    {
        /* Release the DMA buffer at the given index. */

        __u32 idx;

        if (copy_from_user(&idx, (void __user*)arg, sizeof(idx))) {
            ret = -EFAULT;
            break;
        }
        ret = check_buf(dev, idx);
        if (ret) break;

        dma_free_coherent(
            dev->dev,
            dev->bufs[idx].size,
            dev->bufs[idx].virt,
            dev->bufs[idx].phys);
        dev->bufs[idx].used = false;
        dev->bufs[idx].virt = NULL;
        dev->bufs[idx].phys = 0;
        dev->bufs[idx].size = 0;

        pr_info("laksa: buf[%u] freed\n", idx);
        break;
    }

    /* ------------------------------------------------------------------ */
    case IOCTL_WRITE_BUFFER:
    {
        /* Copy data from a userspace buffer into a DMA buffer. */

        struct hls_transfer xfer;

        if (copy_from_user(&xfer, (void __user*)arg, sizeof(xfer))) {
            ret = -EFAULT;
            break;
        }
        ret = check_buf(dev, xfer.idx);
        if (ret) break;
        if (xfer.size == 0 || xfer.size > dev->bufs[xfer.idx].size) {
            pr_err(
                "laksa: write size %llu out of range (buf size %zu)\n",
                xfer.size,
                dev->bufs[xfer.idx].size);
            ret = -EINVAL;
            break;
        }
        if (copy_from_user(
                dev->bufs[xfer.idx].virt,
                (void __user*)xfer.data,
                xfer.size)) {
            ret = -EFAULT;
            break;
        }

        pr_info(
            "laksa: wrote %llu bytes into buf[%u]\n",
            xfer.size,
            xfer.idx);
        break;
    }

    /* ------------------------------------------------------------------ */
    case IOCTL_READ_BUFFER:
    {
        /* Copy data from a DMA buffer into a userspace buffer. */

        struct hls_transfer xfer;

        if (copy_from_user(&xfer, (void __user*)arg, sizeof(xfer))) {
            ret = -EFAULT;
            break;
        }
        ret = check_buf(dev, xfer.idx);
        if (ret) break;
        if (xfer.size == 0 || xfer.size > dev->bufs[xfer.idx].size) {
            pr_err(
                "laksa: read size %llu out of range (buf size %zu)\n",
                xfer.size,
                dev->bufs[xfer.idx].size);
            ret = -EINVAL;
            break;
        }
        if (copy_to_user(
                (void __user*)xfer.data,
                dev->bufs[xfer.idx].virt,
                xfer.size)) {
            ret = -EFAULT;
            break;
        }

        pr_info(
            "laksa: read %llu bytes from buf[%u]\n",
            xfer.size,
            xfer.idx);
        break;
    }

    /* ------------------------------------------------------------------ */
    case IOCTL_START_KERNEL:
    {
        /* For each declared argument, write the physical address of the
         * corresponding buffer into the AXI Lite register pair specified
         * by the caller, then assert ap_start. */

        struct hls_start start;
        __u32 i;

        if (copy_from_user(&start, (void __user*)arg, sizeof(start))) {
            ret = -EFAULT;
            break;
        }
        if (start.num_args == 0 || start.num_args > HLS_MAX_ARGS) {
            pr_err(
                "laksa: num_args %u out of range (1-%d)\n",
                start.num_args,
                HLS_MAX_ARGS);
            ret = -EINVAL;
            break;
        }

        /* Write each argument's physical address into the AXI Lite registers */
        for (i = 0; i < start.num_args; i++) {
            struct hls_arg* a = &start.args[i];
            dma_addr_t phys;

            ret = check_buf(dev, a->buf_idx);
            if (ret) {
                pr_err(
                    "laksa: arg[%u] references invalid buf[%u]\n",
                    i,
                    a->buf_idx);
                goto unlock;
            }

            phys = dev->bufs[a->buf_idx].phys;
            iowrite32(lower_32_bits(phys), dev->regs + a->low_offset);
            iowrite32(upper_32_bits(phys), dev->regs + a->high_offset);

            pr_info(
                "laksa: arg[%u] buf[%u] phys=0x%llx "
                "-> regs[0x%02x:0x%02x]\n",
                i,
                a->buf_idx,
                (u64)phys,
                a->low_offset,
                a->high_offset);
        }

        /* Save ctrl_offset so IOCTL_POLL_DONE knows where to read */
        dev->ctrl_offset = start.ctrl_offset;

        /* Assert ap_start */
        iowrite32(AP_START, dev->regs + start.ctrl_offset);
        pr_info(
            "laksa: kernel started (ctrl_offset=0x%02x, %u args)\n",
            start.ctrl_offset,
            start.num_args);
        break;
    }

    /* ------------------------------------------------------------------ */
    case IOCTL_POLL_DONE:
    {
        /* Return 1 if ap_done is set, 0 otherwise.
         * The caller should loop until this returns 1. */

        int done = !!(ioread32(dev->regs + dev->ctrl_offset) & AP_DONE);

        if (copy_to_user((int __user*)arg, &done, sizeof(done))) ret = -EFAULT;
        break;
    }

    default: ret = -ENOTTY;
    }

unlock:
    mutex_unlock(&dev->lock);
    return ret;
}

static const struct file_operations hls_fops = {
    .owner = THIS_MODULE,
    .open = hls_open,
    .unlocked_ioctl = hls_ioctl,
};

/* --------------------------------------------------------------------------
 * Platform driver probe / remove
 * -------------------------------------------------------------------------- */

static int hls_probe(struct platform_device* pdev)
{
    struct device* dev = &pdev->dev;
    struct resource* res;
    int ret;

    pr_info("laksa: probing device\n");

    /*
     * ZynqMP has a 40-bit physical address space. Using 40-bit DMA mask
     * allows buffers above 4 GB, which avoids the limited low-memory zone.
     * Fall back to 32-bit if 40-bit is not supported.
     */
    if (dma_set_mask_and_coherent(dev, DMA_BIT_MASK(40))) {
        pr_warn("laksa: 40-bit DMA not supported, trying 32-bit\n");
        if (dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32))) {
            dev_err(dev, "32-bit DMA not supported either\n");
            return -EIO;
        }
    }

    hls_device = devm_kzalloc(dev, sizeof(*hls_device), GFP_KERNEL);
    if (!hls_device) return -ENOMEM;

    hls_device->dev = dev;
    mutex_init(&hls_device->lock);

    /*
     * Map the AXI Lite control register space.
     * The base address is taken from the "reg" property in the device tree.
     */
    res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
    hls_device->regs = devm_ioremap_resource(dev, res);
    if (IS_ERR(hls_device->regs)) {
        dev_err(dev, "failed to map AXI Lite registers\n");
        return PTR_ERR(hls_device->regs);
    }

    pr_info(
        "laksa: AXI Lite regs mapped at %p (phys 0x%llx, size %llu)\n",
        hls_device->regs,
        (u64)res->start,
        (u64)resource_size(res));

    /* Register the character device */
    ret = alloc_chrdev_region(&hls_dev_t, 0, 1, "laksa");
    if (ret) {
        dev_err(dev, "failed to allocate chrdev region\n");
        return ret;
    }

    cdev_init(&hls_device->cdev, &hls_fops);
    ret = cdev_add(&hls_device->cdev, hls_dev_t, 1);
    if (ret) {
        dev_err(dev, "failed to add cdev\n");
        goto err_cdev;
    }

    hls_class = class_create(THIS_MODULE, "laksa");
    if (IS_ERR(hls_class)) {
        ret = PTR_ERR(hls_class);
        goto err_class;
    }

    if (!device_create(hls_class, NULL, hls_dev_t, NULL, "laksa")) {
        ret = -ENOMEM;
        goto err_device;
    }

    platform_set_drvdata(pdev, hls_device);
    pr_info(
        "laksa: ready at /dev/laksa (max %d bufs, %d args)\n",
        HLS_MAX_BUFS,
        HLS_MAX_ARGS);
    return 0;

err_device:
    class_destroy(hls_class);
err_class:
    cdev_del(&hls_device->cdev);
err_cdev:
    unregister_chrdev_region(hls_dev_t, 1);
    return ret;
}

static int hls_remove(struct platform_device* pdev)
{
    struct hls_dev* dev = platform_get_drvdata(pdev);
    int i;

    /* Free any buffers that userspace forgot to release */
    for (i = 0; i < HLS_MAX_BUFS; i++) {
        if (dev->bufs[i].used) {
            pr_warn("laksa: freeing leaked buf[%d] on remove\n", i);
            dma_free_coherent(
                dev->dev,
                dev->bufs[i].size,
                dev->bufs[i].virt,
                dev->bufs[i].phys);
        }
    }

    device_destroy(hls_class, hls_dev_t);
    class_destroy(hls_class);
    cdev_del(&dev->cdev);
    unregister_chrdev_region(hls_dev_t, 1);

    pr_info("laksa: removed\n");
    return 0;
}

/* --------------------------------------------------------------------------
 * Device tree match and driver registration
 * -------------------------------------------------------------------------- */

static const struct of_device_id hls_of_match[] = {
    {.compatible = "tud,laksa"},
    {}};
MODULE_DEVICE_TABLE(of, hls_of_match);

static struct platform_driver hls_driver = {
    .probe = hls_probe,
    .remove = hls_remove,
    .driver =
        {
                 .name = "laksa",
                 .of_match_table = hls_of_match,
                 },
};

module_platform_driver(hls_driver);

MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Jiahong Bi");
MODULE_DESCRIPTION(
    "AXI Lite + DMA driver for Vitis HLS m_axi kernels — "
    "all sizes and register offsets are runtime-configurable");
