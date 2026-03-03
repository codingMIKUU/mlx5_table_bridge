#include <linux/module.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/ioctl.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/vmalloc.h>
#include <linux/uaccess.h>
#include <linux/types.h>
#include "scheduler.h"

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Bridge module for kernel-managed SRM shared tables");
MODULE_AUTHOR("Zxm");

#define DEV_NAME "mlx5_table_bridge"
#define DEV_MAJOR 0

#define BRIDGE_IOCTL_MAGIC 'B'
#define REG_TABLE_TO_MLX5 _IOW(BRIDGE_IOCTL_MAGIC, 0x01, struct user_table_info)
#define ALLOC_APP_TABLE _IOWR(BRIDGE_IOCTL_MAGIC, 0x02, struct app_table_alloc_req)

#define SRM_AUTO_APP_ID 0xffffffffU
#define MAX_SRM_APPS MAX_SRM_APPS_NUM
#define KERN_MAX_USER_THREADS MAX_USER_THREADS_NUM

#define MMAP_WQE_OFFSET   (0ULL)
#define MMAP_LEVEL_OFFSET (1ULL << 30)
#define MMAP_XRC_OFFSET   (2ULL << 30)

#define WQE_TABLE_BYTES (sizeof(struct aligned_u32) * KERN_MAX_USER_THREADS * NUM_LEVEL * NUM_SCHED)
#define LEVEL_TABLE_BYTES (sizeof(struct aligned_u32) * MAX_SRM_APPS * NUM_LEVEL * NUM_SCHED)

struct user_table_info {
    void *table_addr;
    void *level_table_addr;
    void *xrc_table_addr;
    size_t level_table_size;
    size_t table_size;
    size_t xrc_table_size;
    size_t xrc_qp_num_per_srm;
};

struct app_table_alloc_req {
    __u32 app_id;
    __u32 app_threads;
    __u32 xrc_qp_num_per_srm;
    __u32 flags;

    __u64 wqe_table_offset;
    __u64 level_table_offset;
    __u64 xrc_table_offset;

    __u64 wqe_table_span;
    __u64 level_table_span;
    __u64 xrc_table_span;
};

struct app_slot {
    bool in_use;
    u32 app_id;
    u32 thread_base;
    u32 thread_count;
    struct file *owner;
};

static dev_t dev_num;
static struct cdev bridge_cdev;
static struct class *bridge_class;

static struct aligned_u32 *kernel_wqe_table;
static struct aligned_u32 *kernel_level_table;
static struct xrc_table_entry *kernel_xrc_table;
static size_t kernel_xrc_table_bytes;

static bool registered_to_mlx5;
static u32 global_xrc_qp_num_per_srm;

static DEFINE_MUTEX(table_lock);
static bool thread_used[KERN_MAX_USER_THREADS];
static struct app_slot app_slots[MAX_SRM_APPS];

int mlx5_ib_register_external_table(void *table, size_t size, struct page **pages,
                                    void *level_table, size_t level_size, struct page **level_pages,
                                    void *xrc_table, size_t xrc_size, struct page **xrc_pages,
                                    int xrc_qp_num_per_srm);

static int find_free_app_slot(u32 wanted_app_id)
{
    int i;

    if (wanted_app_id != SRM_AUTO_APP_ID) {
        if (wanted_app_id >= MAX_SRM_APPS)
            return -EINVAL;
        if (app_slots[wanted_app_id].in_use)
            return -EBUSY;
        return wanted_app_id;
    }

    for (i = 0; i < MAX_SRM_APPS; i++) {
        if (!app_slots[i].in_use)
            return i;
    }

    return -ENOSPC;
}

static int alloc_thread_range(u32 thread_count)
{
    u32 st, i;

    if (!thread_count || thread_count > KERN_MAX_USER_THREADS)
        return -EINVAL;

    for (st = 0; st + thread_count <= KERN_MAX_USER_THREADS; st++) {
        bool ok = true;
        for (i = st; i < st + thread_count; i++) {
            if (thread_used[i]) {
                ok = false;
                break;
            }
        }
        if (!ok)
            continue;

        for (i = st; i < st + thread_count; i++)
            thread_used[i] = true;
        return st;
    }

    return -ENOSPC;
}

static void free_thread_range(u32 st, u32 thread_count)
{
    u32 i;
    if (st + thread_count > KERN_MAX_USER_THREADS)
        return;
    for (i = st; i < st + thread_count; i++)
        thread_used[i] = false;
}

static int ensure_register_to_mlx5(u32 xrc_qp_num_per_srm)
{
    int ret;

    if (registered_to_mlx5)
        return 0;

    if (!xrc_qp_num_per_srm || xrc_qp_num_per_srm > MAX_USER_XRC_QP_PER_SRM)
        return -EINVAL;

    global_xrc_qp_num_per_srm = xrc_qp_num_per_srm;
    kernel_xrc_table_bytes = sizeof(struct xrc_table_entry) *
                             KERN_MAX_USER_THREADS * NUM_LEVEL * NUM_SCHED *
                             global_xrc_qp_num_per_srm;

    ret = mlx5_ib_register_external_table(kernel_wqe_table, WQE_TABLE_BYTES, NULL,
                                          kernel_level_table, LEVEL_TABLE_BYTES, NULL,
                                          kernel_xrc_table, kernel_xrc_table_bytes, NULL,
                                          global_xrc_qp_num_per_srm);
    if (ret)
        return ret;

    registered_to_mlx5 = true;
    pr_info("bridge: registered kernel tables to mlx5_ib, xrc_qp_num_per_srm=%u\n",
            global_xrc_qp_num_per_srm);
    return 0;
}

static void cleanup_slots_by_owner(struct file *file)
{
    int i;
    for (i = 0; i < MAX_SRM_APPS; i++) {
        struct app_slot *slot = &app_slots[i];
        if (!slot->in_use || slot->owner != file)
            continue;

        free_thread_range(slot->thread_base, slot->thread_count);

        memset(kernel_wqe_table + slot->thread_base * NUM_LEVEL * NUM_SCHED,
               0,
               sizeof(struct aligned_u32) * slot->thread_count * NUM_LEVEL * NUM_SCHED);
        memset(kernel_level_table + slot->app_id * NUM_LEVEL * NUM_SCHED,
               0,
               sizeof(struct aligned_u32) * NUM_LEVEL * NUM_SCHED);
        if (global_xrc_qp_num_per_srm) {
            size_t off = (size_t)slot->thread_base * NUM_LEVEL * NUM_SCHED * global_xrc_qp_num_per_srm;
            size_t len = (size_t)slot->thread_count * NUM_LEVEL * NUM_SCHED * global_xrc_qp_num_per_srm;
            memset(kernel_xrc_table + off, 0, sizeof(struct xrc_table_entry) * len);
        }

        memset(slot, 0, sizeof(*slot));
    }
}

static void cleanup_one_slot(int slot_id)
{
    struct app_slot *slot;
    if (slot_id < 0 || slot_id >= MAX_SRM_APPS)
        return;

    slot = &app_slots[slot_id];
    if (!slot->in_use)
        return;

    free_thread_range(slot->thread_base, slot->thread_count);

    memset(kernel_wqe_table + slot->thread_base * NUM_LEVEL * NUM_SCHED,
           0,
           sizeof(struct aligned_u32) * slot->thread_count * NUM_LEVEL * NUM_SCHED);
    memset(kernel_level_table + slot->app_id * NUM_LEVEL * NUM_SCHED,
           0,
           sizeof(struct aligned_u32) * NUM_LEVEL * NUM_SCHED);
    if (global_xrc_qp_num_per_srm) {
        size_t off = (size_t)slot->thread_base * NUM_LEVEL * NUM_SCHED * global_xrc_qp_num_per_srm;
        size_t len = (size_t)slot->thread_count * NUM_LEVEL * NUM_SCHED * global_xrc_qp_num_per_srm;
        memset(kernel_xrc_table + off, 0, sizeof(struct xrc_table_entry) * len);
    }

    memset(slot, 0, sizeof(*slot));
}

static long bridge_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct app_table_alloc_req req;
    int app_slot, thread_base, ret;

    if (_IOC_TYPE(cmd) != BRIDGE_IOCTL_MAGIC)
        return -ENOTTY;

    if (cmd == REG_TABLE_TO_MLX5)
        return -EOPNOTSUPP;

    if (cmd != ALLOC_APP_TABLE)
        return -ENOTTY;

    if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
        return -EFAULT;

    if (!req.app_threads || req.app_threads > KERN_MAX_USER_THREADS)
        return -EINVAL;
    if (!req.xrc_qp_num_per_srm || req.xrc_qp_num_per_srm > MAX_USER_XRC_QP_PER_SRM)
        return -EINVAL;

    mutex_lock(&table_lock);

    ret = ensure_register_to_mlx5(req.xrc_qp_num_per_srm);
    if (ret)
        goto out_unlock;

    if (req.xrc_qp_num_per_srm != global_xrc_qp_num_per_srm) {
        ret = -EINVAL;
        goto out_unlock;
    }

    app_slot = find_free_app_slot(req.app_id);
    if (app_slot < 0) {
        ret = app_slot;
        goto out_unlock;
    }

    thread_base = alloc_thread_range(req.app_threads);
    if (thread_base < 0) {
        ret = thread_base;
        goto out_unlock;
    }

    app_slots[app_slot].in_use = true;
    app_slots[app_slot].app_id = app_slot;
    app_slots[app_slot].thread_base = thread_base;
    app_slots[app_slot].thread_count = req.app_threads;
    app_slots[app_slot].owner = file;

    req.app_id = app_slot;
    req.wqe_table_offset = (__u64)thread_base * NUM_LEVEL * NUM_SCHED * sizeof(struct aligned_u32);
    req.level_table_offset = (__u64)app_slot * NUM_LEVEL * NUM_SCHED * sizeof(struct aligned_u32);
    req.xrc_table_offset = (__u64)thread_base * NUM_LEVEL * NUM_SCHED *
                           global_xrc_qp_num_per_srm * sizeof(struct xrc_table_entry);

    req.wqe_table_span = (__u64)req.app_threads * NUM_LEVEL * NUM_SCHED * sizeof(struct aligned_u32);
    req.level_table_span = (__u64)NUM_LEVEL * NUM_SCHED * sizeof(struct aligned_u32);
    req.xrc_table_span = (__u64)req.app_threads * NUM_LEVEL * NUM_SCHED *
                         global_xrc_qp_num_per_srm * sizeof(struct xrc_table_entry);

    memset((void *)kernel_wqe_table + req.wqe_table_offset, 0, req.wqe_table_span);
    memset((void *)kernel_level_table + req.level_table_offset, 0, req.level_table_span);
    memset((void *)kernel_xrc_table + req.xrc_table_offset, 0, req.xrc_table_span);

    if (copy_to_user((void __user *)arg, &req, sizeof(req))) {
        cleanup_one_slot(app_slot);
        ret = -EFAULT;
        goto out_unlock;
    }

    pr_info("bridge: alloc app_id=%u threads=%u thread_base=%d\n",
            req.app_id, req.app_threads, thread_base);
    ret = 0;

out_unlock:
    mutex_unlock(&table_lock);
    return ret;
}

static int bridge_mmap(struct file *file, struct vm_area_struct *vma)
{
    unsigned long off = (unsigned long)vma->vm_pgoff << PAGE_SHIFT;
    unsigned long map_size = vma->vm_end - vma->vm_start;
    unsigned long map_limit;
    int ret;
    void *src;
    size_t src_size;

    // pr_info("bridge: mmap offset=0x%lx size=0x%lx pgoff=%lu\n",
    //         off, map_size, vma->vm_pgoff);

    if (off == MMAP_WQE_OFFSET) {
        src = kernel_wqe_table;
        src_size = WQE_TABLE_BYTES;
    } else if (off == MMAP_LEVEL_OFFSET) {
        src = kernel_level_table;
        src_size = LEVEL_TABLE_BYTES;
    } else if (off == MMAP_XRC_OFFSET) {
        src = kernel_xrc_table;
        src_size = sizeof(struct xrc_table_entry) *
                   KERN_MAX_USER_THREADS * NUM_LEVEL * NUM_SCHED *
                   MAX_USER_XRC_QP_PER_SRM;
    } else {
        pr_err("bridge: mmap invalid offset=0x%lx\n", off);
        return -EINVAL;
    }

    map_limit = PAGE_ALIGN(src_size);
    if (map_size > map_limit) {
        pr_err("bridge: mmap size too large size=0x%lx limit=0x%lx src_size=0x%zx off=0x%lx\n",
               map_size, map_limit, src_size, off);
        return -EINVAL;
    }

    if (!src || !is_vmalloc_addr(src)) {
        pr_err("bridge: mmap invalid src=%px off=0x%lx src_size=0x%zx\n",
               src, off, src_size);
        return -EINVAL;
    }

    vma->vm_flags |= VM_DONTDUMP | VM_DONTEXPAND | VM_DONTCOPY;
    vma->vm_pgoff = 0;
    ret = remap_vmalloc_range(vma, src, 0);
    if (ret)
        pr_err("bridge: remap_vmalloc_range failed ret=%d off=0x%lx size=0x%lx src=%px src_size=0x%zx\n",
               ret, off, map_size, src, src_size);
    return ret;
}

static int bridge_open(struct inode *inode, struct file *file)
{
    return 0;
}

static int bridge_release(struct inode *inode, struct file *file)
{
    mutex_lock(&table_lock);
    cleanup_slots_by_owner(file);
    mutex_unlock(&table_lock);
    return 0;
}

static const struct file_operations bridge_fops = {
    .owner = THIS_MODULE,
    .open = bridge_open,
    .release = bridge_release,
    .mmap = bridge_mmap,
    .unlocked_ioctl = bridge_ioctl,
    .compat_ioctl = bridge_ioctl,
    .llseek = no_llseek,
};

static int __init mlx5_table_bridge_init(void)
{
    int ret;

    kernel_wqe_table = vmalloc_user(WQE_TABLE_BYTES);
    kernel_level_table = vmalloc_user(LEVEL_TABLE_BYTES);
    kernel_xrc_table = vmalloc_user(sizeof(struct xrc_table_entry) *
                                    KERN_MAX_USER_THREADS * NUM_LEVEL * NUM_SCHED *
                                    MAX_USER_XRC_QP_PER_SRM);
    if (!kernel_wqe_table || !kernel_level_table || !kernel_xrc_table) {
        ret = -ENOMEM;
        goto err_alloc;
    }

    memset(kernel_wqe_table, 0, WQE_TABLE_BYTES);
    memset(kernel_level_table, 0, LEVEL_TABLE_BYTES);
    memset(kernel_xrc_table, 0,
           sizeof(struct xrc_table_entry) *
           KERN_MAX_USER_THREADS * NUM_LEVEL * NUM_SCHED *
           MAX_USER_XRC_QP_PER_SRM);

    ret = alloc_chrdev_region(&dev_num, 0, 1, DEV_NAME);
    if (ret)
        goto err_alloc;

    cdev_init(&bridge_cdev, &bridge_fops);
    bridge_cdev.owner = THIS_MODULE;

    ret = cdev_add(&bridge_cdev, dev_num, 1);
    if (ret)
        goto err_chrdev;

    bridge_class = class_create(THIS_MODULE, DEV_NAME);
    if (IS_ERR(bridge_class)) {
        ret = PTR_ERR(bridge_class);
        goto err_cdev;
    }

    if (IS_ERR(device_create(bridge_class, NULL, dev_num, NULL, DEV_NAME))) {
        ret = -EFAULT;
        goto err_class;
    }

    pr_info("mlx5_table_bridge loaded: /dev/%s\n", DEV_NAME);
    return 0;

err_class:
    class_destroy(bridge_class);
err_cdev:
    cdev_del(&bridge_cdev);
err_chrdev:
    unregister_chrdev_region(dev_num, 1);
err_alloc:
    vfree(kernel_wqe_table);
    vfree(kernel_level_table);
    vfree(kernel_xrc_table);
    return ret;
}

static void __exit mlx5_table_bridge_exit(void)
{
    device_destroy(bridge_class, dev_num);
    class_destroy(bridge_class);
    cdev_del(&bridge_cdev);
    unregister_chrdev_region(dev_num, 1);

    vfree(kernel_wqe_table);
    vfree(kernel_level_table);
    vfree(kernel_xrc_table);

    pr_info("mlx5_table_bridge unloaded\n");
}

module_init(mlx5_table_bridge_init);
module_exit(mlx5_table_bridge_exit);
