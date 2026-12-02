// Linux 5.15 / ARM64, 4 KiB pages, immutable DMA_TO_DEVICE model pages.
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/dma-mapping.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/idr.h>
#include <linux/kref.h>
#include <linux/mutex.h>
#include <linux/ktime.h>
#include <linux/clk.h>
#include <linux/io.h>
#include <linux/overflow.h>
#include <linux/sched.h>
#include "q3_abi.h"
#if !defined(CONFIG_ARM64) || defined(CONFIG_CPU_BIG_ENDIAN)
#error "gemv-q3 requires a little-endian ARM64 kernel"
#endif

// Plain insmod uses the submission defaults; parameters are optional diagnostics.
static unsigned int max_pin_mb = 1024;
module_param(max_pin_mb, uint, 0444);
MODULE_PARM_DESC(max_pin_mb, "Maximum pinned or copied model bytes per session, MiB (1..1536)");
static bool cache_output = true;
module_param(cache_output, bool, 0444);
MODULE_PARM_DESC(cache_output, "Use cacheable streaming DMA output, with coherent fallback");
static bool copy_fallback = true;
module_param(copy_fallback, bool, 0444);
MODULE_PARM_DESC(copy_fallback, "On short pin or long-term pin ENOMEM/EFAULT, copy weights once into owned pages");

struct q3_region {
    struct page **pages;
    dma_addr_t *dma;
    __le64 *table;
    dma_addr_t table_dma;
    unsigned int count, pinned, owned, mapped, offset;
    u64 bytes;
};
struct q3_device {
    u32 formats;
    struct device *dev;
    void __iomem *regs;
    struct clk *clock;
    struct miscdevice misc;
    struct kref refs;
    struct mutex lock;
    struct idr regions;
    void *activation, *output;
    dma_addr_t activation_dma, output_dma;
    u64 pinned_bytes;
    bool opened, removed, poisoned, output_streaming, profile_jobs;
};

static void free_region(struct q3_device *d, struct q3_region *r)
{
    unsigned int i;
    if (r->table) dma_free_coherent(d->dev, r->count * sizeof(__le64), r->table, r->table_dma);
    for (i = 0; i < r->mapped; i++) dma_unmap_page(d->dev, r->dma[i], PAGE_SIZE, DMA_TO_DEVICE);
    if (r->pinned) unpin_user_pages(r->pages, r->pinned);
    for (i = 0; i < r->owned; i++) __free_page(r->pages[i]);
    kvfree(r->pages);
    kvfree(r->dma);
    kfree(r);
}
static void clear_regions(struct q3_device *d)
{
    struct q3_region *r;
    int id;
    idr_for_each_entry(&d->regions, r, id) free_region(d, r);
    idr_destroy(&d->regions);
    idr_init(&d->regions);
    d->pinned_bytes = 0;
}
static void free_device(struct kref *ref)
{
    struct q3_device *d = container_of(ref, struct q3_device, refs);
    clear_regions(d);
    if (d->activation) dma_free_coherent(d->dev, Q3_ACT_BYTES, d->activation, d->activation_dma);
    if (d->output_streaming) {
        dma_unmap_single(d->dev, d->output_dma, Q3_OUT_BYTES, DMA_FROM_DEVICE);
        kfree(d->output);
    } else if (d->output) {
        dma_free_coherent(d->dev, Q3_OUT_BYTES, d->output, d->output_dma);
    }
    if (d->clock) { clk_disable_unprepare(d->clock); clk_put(d->clock); }
    put_device(d->dev);
    kfree(d);
}
static int allocate_output(struct q3_device *d)
{
    if (cache_output) {
        d->output = kmalloc(Q3_OUT_BYTES, GFP_KERNEL);
        if (d->output) {
            d->output_dma = dma_map_single(d->dev, d->output, Q3_OUT_BYTES, DMA_FROM_DEVICE);
            if (!dma_mapping_error(d->dev, d->output_dma)) {
                d->output_streaming = true;
                return 0;
            }
            kfree(d->output);
            d->output = NULL;
        }
    }
    d->output = dma_alloc_coherent(d->dev, Q3_OUT_BYTES, &d->output_dma, GFP_KERNEL);
    return d->output ? 0 : -ENOMEM;
}
static void put_address(struct q3_device *d, unsigned int reg, u64 address)
{
    writel(lower_32_bits(address), d->regs + reg);
    writel(upper_32_bits(address), d->regs + reg + 4);
}
static int wait_done(struct q3_device *d, unsigned int timeout_ms)
{
    u64 deadline = ktime_get_ns() + (u64)timeout_ms * 1000000;
    unsigned int polls = 0;
    for (;;) {
        if (readl(d->regs + Q3_CTRL) & 2) return 0;
        if (!(polls & 63) && ktime_get_ns() >= deadline) return -ETIMEDOUT;
        cpu_relax();
        if (!(++polls & 1023)) cond_resched();
    }
}
static int probe_signature(struct q3_device *d, u32 command, u32 expected)
{
    writel(0, d->regs + Q3_NB);
    writel(0, d->regs + Q3_ROWS);
    writel(command, d->regs + Q3_START_BLOCK);
    writel(1, d->regs + Q3_CTRL);
    if (wait_done(d, 100)) return -ETIMEDOUT;
    return readl(d->regs + Q3_STATUS) == expected ? 0 : -ENODEV;
}
static int copy_region_pages(struct q3_region *r, u64 address)
{
    u64 copied = 0;
    unsigned int i;
    /* Ordinary nonmovable pages; physical contiguity is not required by the IP. */
    for (i = 0; i < r->count; i++) {
        unsigned int offset = i ? 0 : r->offset;
        size_t bytes = min_t(u64, PAGE_SIZE - offset, r->bytes - copied);
        r->pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
        if (!r->pages[i]) return -ENOMEM;
        r->owned++;
        /* ARM64 has no highmem; GFP_KERNEL pages have a direct mapping. */
        if (copy_from_user((char *)page_address(r->pages[i]) + offset,
                           u64_to_user_ptr(address + copied), bytes)) return -EFAULT;
        copied += bytes;
        cond_resched();
    }
    return 0;
}
static int register_region(struct q3_device *d, struct q3_registration *req)
{
    struct q3_region *r;
    u64 end, charged, limit = (u64)max_pin_mb << 20;
    unsigned long base;
    long n;
    unsigned int i;
    int rc;
    const char *stage = "page metadata allocation";
    u64 started = ktime_get_ns();
    if (!req->bytes || req->bytes > limit || req->handle || req->pages ||
        check_add_overflow(req->address, req->bytes, &end) || end > ULONG_MAX ||
        !access_ok(u64_to_user_ptr(req->address), req->bytes)) return -EINVAL;
    base = req->address & PAGE_MASK;
    charged = PAGE_ALIGN(end - base);
    if (charged > limit - d->pinned_bytes) return -ENOSPC;
    r = kzalloc(sizeof(*r), GFP_KERNEL);
    if (!r) {
        dev_err(d->dev, "register: region allocation failed, bytes=%llu\n",
                (unsigned long long)req->bytes);
        return -ENOMEM;
    }
    r->bytes = req->bytes;
    r->offset = req->address & ~PAGE_MASK;
    r->count = charged >> PAGE_SHIFT;
    r->pages = kvmalloc_array(r->count, sizeof(*r->pages), GFP_KERNEL | __GFP_ZERO);
    r->dma = kvmalloc_array(r->count, sizeof(*r->dma), GFP_KERNEL | __GFP_ZERO);
    if (!r->pages || !r->dma) { rc = -ENOMEM; goto fail; }
    stage = "pin_user_pages_fast(FOLL_LONGTERM)";
    n = pin_user_pages_fast(base, r->count, FOLL_LONGTERM, r->pages);
    if (n > 0) r->pinned = n;
    if (n != r->count && copy_fallback &&
        (n >= 0 || n == -ENOMEM || n == -EFAULT)) {
        /* A short positive return owns n pins. Release them before replacing
         * the page array; free_region must later free only the owned copies.
         * A negative return owns no pins. Keep FOLL_LONGTERM unchanged. */
        if (r->pinned) {
            unpin_user_pages(r->pages, r->pinned);
            r->pinned = 0;
        }
        dev_warn_once(d->dev, "long-term pin incomplete; using one-time weight-copy fallback\n");
        memset(r->pages, 0, r->count * sizeof(*r->pages));
        stage = "owned weight-page allocation/copy";
        rc = copy_region_pages(r, req->address);
        if (rc) goto fail;
    } else if (n != r->count) { rc = n < 0 ? n : -EFAULT; goto fail; }
    stage = "coherent page-table allocation";
    r->table = dma_alloc_coherent(d->dev, r->count * sizeof(__le64), &r->table_dma, GFP_KERNEL);
    if (!r->table) { rc = -ENOMEM; goto fail; }
    stage = "DMA page mapping";
    for (i = 0; i < r->count; i++) {
        r->dma[i] = dma_map_page(d->dev, r->pages[i], 0, PAGE_SIZE, DMA_TO_DEVICE);
        if (dma_mapping_error(d->dev, r->dma[i])) { rc = -EIO; goto fail; }
        r->mapped++;
        if (r->dma[i] & (PAGE_SIZE - 1)) { rc = -EINVAL; goto fail; }
        r->table[i] = cpu_to_le64(r->dma[i]);
    }
    stage = "registration handle allocation";
    rc = idr_alloc(&d->regions, r, 1, 513, GFP_KERNEL);
    if (rc < 0) goto fail;
    d->pinned_bytes += charged;
    req->handle = rc;
    req->pages = r->count;
    req->elapsed_ns = ktime_get_ns() - started;
    if (r->owned)
        dev_info(d->dev, "registered copied weights: handle=%u bytes=%llu pages=%u pin_result=%ld\n",
                 req->handle, (unsigned long long)req->bytes, r->owned, n);
    return 0;
fail:
    dev_err(d->dev,
            "register: %s failed, rc=%d bytes=%llu pages=%u pinned=%u owned=%u mapped=%u table_bytes=%zu\n",
            stage, rc, (unsigned long long)req->bytes, r->count, r->pinned,
            r->owned, r->mapped, (size_t)r->count * sizeof(__le64));
    free_region(d, r);
    return rc;
}
static int run_job(struct q3_device *d, struct q3_job *j)
{
    struct q3_region *r = idr_find(&d->regions, j->handle);
    bool profile = d->profile_jobs;
    u64 bytes, offset, start = profile ? ktime_get_ns() : 0, t;
    unsigned int activation_bytes, output_bytes;
    int rc;
    if (!r || (j->type != 2 && j->type != 3 && j->type != 6) || !j->nb || j->nb > Q3_MAX_BLOCKS ||
        !j->rows || j->rows > Q3_MAX_ROWS || !j->timeout_ms || j->timeout_ms > 20000) return -EINVAL;
    if (!(d->formats & (1u << j->type))) return -EOPNOTSUPP;
    bytes = (u64)j->nb * j->rows * (j->type == 6 ? 210 : j->type == 3 ? 110 : 84);
    if (j->weight_byte_offset > r->bytes || bytes > r->bytes - j->weight_byte_offset) return -EINVAL;
    offset = r->offset + j->weight_byte_offset;
    if (offset > U32_MAX) return -EINVAL;
    activation_bytes = j->nb * 292;
    output_bytes = j->rows * sizeof(float);
    j->copy_in_ns = j->program_ns = j->wait_ns = j->copy_out_ns = j->total_ns = 0;
    j->status = 0;
    if (!access_ok(u64_to_user_ptr(j->output), output_bytes)) return -EFAULT;
    if (!(readl(d->regs + Q3_CTRL) & 4)) return -EBUSY;
    t = profile ? ktime_get_ns() : 0;
    if (copy_from_user(d->activation, u64_to_user_ptr(j->activation), activation_bytes)) return -EFAULT;
    memset(d->activation + activation_bytes, 0, ALIGN(activation_bytes, 16) - activation_bytes);
    j->copy_in_ns = profile ? ktime_get_ns() - t : 0;
    t = profile ? ktime_get_ns() : 0;
    put_address(d, Q3_PT, r->table_dma);
    put_address(d, Q3_ACT, d->activation_dma);
    put_address(d, Q3_OUT, d->output_dma);
    /* Page entries already contain complete DMA addresses. */
    put_address(d, Q3_WEIGHT, 0);
    put_address(d, Q3_WEIGHT_ODD, 0);
    writel((u32)offset, d->regs + Q3_OFFSET);
    writel(j->type == 6 ? Q6_FLAG : j->type == 3 ? Q3_FLAG : 0, d->regs + Q3_START_BLOCK);
    writel(j->nb, d->regs + Q3_NB);
    writel(j->rows, d->regs + Q3_ROWS);
    dma_wmb();
    writel(1, d->regs + Q3_CTRL);
    j->program_ns = profile ? ktime_get_ns() - t : 0;
    t = profile ? ktime_get_ns() : 0;
    rc = wait_done(d, j->timeout_ms);
    j->wait_ns = profile ? ktime_get_ns() - t : 0;
    if (rc) {
        /* Keep all DMA allocations and pins until reboot. Never guess that DMA stopped. */
        d->poisoned = true;
        __module_get(THIS_MODULE);
        kref_get(&d->refs);
        dev_err(d->dev, "timeout: DMA mappings quarantined; reboot before reprogramming PL\n");
        goto out;
    }
    dma_rmb();
    j->status = readl(d->regs + Q3_STATUS);
    if (j->status != 2) { rc = -EIO; goto out; }
    t = profile ? ktime_get_ns() : 0;
    if (d->output_streaming)
        dma_sync_single_for_cpu(d->dev, d->output_dma, output_bytes, DMA_FROM_DEVICE);
    rc = copy_to_user(u64_to_user_ptr(j->output), d->output, output_bytes) ? -EFAULT : 0;
    /* Return ownership even when the userspace copy failed. A timeout above
     * never accesses this buffer and retains its mapping until reboot. */
    if (d->output_streaming)
        dma_sync_single_for_device(d->dev, d->output_dma, output_bytes, DMA_FROM_DEVICE);
    j->copy_out_ns = profile ? ktime_get_ns() - t : 0;
out:
    j->total_ns = profile ? ktime_get_ns() - start : 0;
    return rc;
}
static long q3_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct q3_device *d = file->private_data;
    void __user *p = (void __user *)arg;
    int rc = 0;
    mutex_lock(&d->lock);
    if (d->removed || d->poisoned) { rc = -EIO; goto out; }
    switch (cmd) {
    case Q3_IOC_PROFILE: {
        u32 enabled;
        if (copy_from_user(&enabled, p, sizeof(enabled))) { rc = -EFAULT; break; }
        if (enabled > 1) { rc = -EINVAL; break; }
        d->profile_jobs = enabled;
        break;
    }
    case Q3_IOC_CAPS: {
        struct q3_caps caps = {1, d->formats};
        rc = copy_to_user(p, &caps, sizeof(caps)) ? -EFAULT : 0;
        break;
    }
    case Q3_IOC_INFO: {
        struct q3_info info = {Q3_ABI_VERSION, Q3_MAX_BLOCKS, Q3_MAX_ROWS, PAGE_SIZE,
                               clk_get_rate(d->clock), d->pinned_bytes};
        rc = copy_to_user(p, &info, sizeof(info)) ? -EFAULT : 0;
        break;
    }
    case Q3_IOC_REGISTER: {
        struct q3_registration req;
        if (copy_from_user(&req, p, sizeof(req))) { rc = -EFAULT; break; }
        rc = register_region(d, &req);
        if (!rc && copy_to_user(p, &req, sizeof(req))) {
            struct q3_region *r = idr_remove(&d->regions, req.handle);
            d->pinned_bytes -= (u64)r->count * PAGE_SIZE;
            free_region(d, r);
            rc = -EFAULT;
        }
        break;
    }
    case Q3_IOC_RUN: {
        struct q3_job job;
        if (copy_from_user(&job, p, sizeof(job))) { rc = -EFAULT; break; }
        rc = run_job(d, &job);
        if (copy_to_user(p, &job, sizeof(job))) rc = -EFAULT;
        break;
    }
    default: rc = -ENOTTY;
    }
out:
    mutex_unlock(&d->lock);
    return rc;
}
static int q3_open(struct inode *inode, struct file *file)
{
    struct q3_device *d = container_of(file->private_data, struct q3_device, misc);
    int rc = 0;
    mutex_lock(&d->lock);
    if (d->removed || d->poisoned) rc = -ENODEV;
    else if (d->opened) rc = -EBUSY;
    else { d->opened = true; d->profile_jobs = true; kref_get(&d->refs); file->private_data = d; }
    mutex_unlock(&d->lock);
    return rc;
}
static int q3_release(struct inode *inode, struct file *file)
{
    struct q3_device *d = file->private_data;
    mutex_lock(&d->lock);
    if (!d->poisoned) clear_regions(d);
    d->opened = false;
    mutex_unlock(&d->lock);
    kref_put(&d->refs, free_device);
    return 0;
}
static const struct file_operations q3_fops = {
    .owner = THIS_MODULE, .open = q3_open, .release = q3_release,
    .unlocked_ioctl = q3_ioctl, .llseek = no_llseek,
};
static int q3_probe(struct platform_device *pdev)
{
    struct q3_device *d;
    struct resource *res;
    int rc;
    if (PAGE_SIZE != 4096 || !max_pin_mb || max_pin_mb > 1536) return -EINVAL;
    d = kzalloc(sizeof(*d), GFP_KERNEL);
    if (!d) return -ENOMEM;
    d->dev = get_device(&pdev->dev);
    kref_init(&d->refs);
    mutex_init(&d->lock);
    idr_init(&d->regions);
    res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
    if (!res || resource_size(res) < 0xa8) { rc = -EINVAL; goto fail; }
    d->regs = devm_ioremap_resource(&pdev->dev, res);
    if (IS_ERR(d->regs)) { rc = PTR_ERR(d->regs); goto fail; }
    d->clock = clk_get(&pdev->dev, "ap_clk");
    if (IS_ERR(d->clock)) { rc = PTR_ERR(d->clock); d->clock = NULL; goto fail; }
    rc = clk_prepare_enable(d->clock);
    if (rc) { clk_put(d->clock); d->clock = NULL; goto fail; }
    /* Both weight masters must map low DDR, and share the DMA address domain. */
    rc = dma_set_mask_and_coherent(d->dev, DMA_BIT_MASK(31));
    if (rc) goto fail;
    if (!(readl(d->regs + Q3_CTRL) & 4)) { rc = -EBUSY; goto fail; }
    writel(0, d->regs + 4);
    writel(0, d->regs + 8);
    rc = probe_signature(d, 0xfffffffeu, Q3_DUAL_SIGNATURE);
    if (!rc) rc = probe_signature(d, 0xffffffffu, Q3_SIGNATURE);
    if (rc) goto fail;
    d->formats = Q3_FORMATS_BASE;
    rc = probe_signature(d, 0xfffffffdu, Q6_SIGNATURE);
    if (rc && rc != -ENODEV) goto fail;
    if (!rc) d->formats |= 1u << 6;
    dev_info(d->dev, "supported formats mask=0x%x (Q6=%u)\n", d->formats, !!(d->formats & (1u << 6)));
    d->activation = dma_alloc_coherent(d->dev, Q3_ACT_BYTES, &d->activation_dma, GFP_KERNEL);
    if (!d->activation) { rc = -ENOMEM; goto fail; }
    rc = allocate_output(d);
    if (rc) goto fail;
    dev_info(d->dev, "output DMA uses %s memory\n", d->output_streaming ? "streaming cacheable" : "coherent");
    d->misc.minor = MISC_DYNAMIC_MINOR;
    d->misc.name = "gemv_q3";
    d->misc.fops = &q3_fops;
    d->misc.parent = d->dev;
    d->misc.mode = 0600;
    rc = misc_register(&d->misc);
    if (rc) goto fail;
    platform_set_drvdata(pdev, d);
    dev_info(d->dev, "native Q2_K/Q3_K, dual DMA, clock %lu Hz, max pins %u MiB\n", clk_get_rate(d->clock), max_pin_mb);
    return 0;
fail:
    kref_put(&d->refs, free_device);
    return rc;
}
static int q3_remove(struct platform_device *pdev)
{
    struct q3_device *d = platform_get_drvdata(pdev);
    misc_deregister(&d->misc);
    mutex_lock(&d->lock);
    d->removed = true;
    mutex_unlock(&d->lock);
    kref_put(&d->refs, free_device);
    return 0;
}
static const struct of_device_id q3_match[] = {{ .compatible = "ece382m,gemv-q3-1.0" }, {}};
MODULE_DEVICE_TABLE(of, q3_match);
static struct platform_driver q3_driver = {
    .probe = q3_probe, .remove = q3_remove,
    .driver = { .name = "gemv_q3", .of_match_table = q3_match, .suppress_bind_attrs = true },
};
module_platform_driver(q3_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Pinned immutable Q2_K/Q3_K GEMV, dual page DMA, profiling ABI");
