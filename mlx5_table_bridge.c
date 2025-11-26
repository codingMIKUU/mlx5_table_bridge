
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/ioctl.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include "scheduler.h"

// 模块信息
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Bridge module to pass user tables to mlx5_ib");
MODULE_AUTHOR("Zxm");

// 设备基本信息
#define DEV_NAME "mlx5_table_bridge"
#define DEV_MAJOR 0 // 动态分配主设备号
static dev_t dev_num;
static struct cdev bridge_cdev;
static struct class *bridge_class;

// IOCTL命令定义（确保与用户态一致）
#define BRIDGE_IOCTL_MAGIC 'B'
#define REG_TABLE_TO_MLX5 _IOW(BRIDGE_IOCTL_MAGIC, 0x01, struct user_table_info)
#define NUM_USER_THREADS 17

// struct idx_table_entry {
//     uint32_t valid;
//     uint32_t wqe_idx;
//     uint32_t hash_table_idx;
//   } __cacheline_aligned;  // 对齐到多少字节？
  
// struct hash_table_entry {
// uint32_t idx_table_idx;
// uint32_t valid;
// uint8_t gid[16];
// } __cacheline_aligned;

// 用户态传递的表信息结构
struct user_table_info
{
    void *table_addr;
    void *level_table_addr;
    void *xrc_table_addr;

    size_t level_table_size;
    size_t table_size;
    size_t xrc_table_size;

    size_t xrc_qp_num_per_srm;
};

// 全局变量：存储映射后的内核地址（供mlx5_ib访问）
static void *kernel_table, *level_kernel_table, *xrc_kernel_table;
static struct page **table_pages, **level_table_pages, **xrc_table_pages;
static unsigned int nr_pages, level_nr_pages, xrc_nr_pages;

// 声明mlx5_ib模块的注册函数（假设mlx5_ib导出了该符号）
// 实际需根据mlx5_ib源码确认函数原型，此处为示例
int mlx5_ib_register_external_table(void *table, size_t size, struct page **pages, void *level_table, size_t level_size, struct page **level_pages,
                                           void *xrc_table, size_t xrc_size, struct page **xrc_pages, int xrc_qp_num_per_srm);

// IOCTL处理函数：核心逻辑实现
static long bridge_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct user_table_info info;
    int ret = -ENOTTY;
    int i,j,k,l;

    // 验证命令合法性
    if (_IOC_TYPE(cmd) != BRIDGE_IOCTL_MAGIC)
        return -ENOTTY;

    if (cmd == REG_TABLE_TO_MLX5)
    {
        // 1. 从用户态拷贝表信息
        if (copy_from_user(&info, (void __user *)arg, sizeof(info))){
            pr_err("copy from user failed\n");
            return -EFAULT;
        }
            

        // // 2. 验证表大小（必须页对齐且非空）
        // if (info.table_size == 0 || (info.table_size % PAGE_SIZE) != 0) {
        //     pr_err("表大小必须为页对齐（当前页大小：%d字节）\n", PAGE_SIZE);
        //     return -EINVAL;
        // }

        if (info.table_size == 0)
        {
            pr_err("表大小为0\n");
            return -EINVAL;
        }

        // 3. 计算页数并分配物理页数组
        nr_pages = (info.table_size + PAGE_SIZE - 1) / PAGE_SIZE;
        table_pages = kcalloc(nr_pages, sizeof(struct page *), GFP_KERNEL);
        if (!table_pages)
        {
            ret = -ENOMEM;
            goto err;
        }

        // 4. 锁定用户态内存并获取物理页（关键步骤）
        ret = get_user_pages(
            (unsigned long)info.table_addr, // 用户态虚拟地址
            nr_pages,                       // 页数
            FOLL_WRITE | FOLL_MLOCK,        // 可写+锁定内存不被换出
            table_pages,                    // 输出物理页列表
            NULL);
        if (ret != nr_pages)
        {
            ret = ret < 0 ? ret : -EFAULT;
            pr_err("get user pages fault for wqe table\n");
            goto err;
        }

        // 5. 将物理页映射为内核连续虚拟地址
        kernel_table = vmap(table_pages, nr_pages, VM_MAP, PAGE_KERNEL);
        if (!kernel_table)
        {
            ret = -ENOMEM;
            goto err;
        }

        // level table
        level_nr_pages = (info.level_table_size + PAGE_SIZE - 1) / PAGE_SIZE;
        level_table_pages = kcalloc(level_nr_pages, sizeof(struct page *), GFP_KERNEL);
        if (!level_table_pages)
        {
            ret = -ENOMEM;
            goto err;
        }

        ret = get_user_pages(
            (unsigned long)info.level_table_addr, // 用户态虚拟地址
            level_nr_pages,                       // 页数
            FOLL_WRITE | FOLL_MLOCK,              // 可写+锁定内存不被换出
            level_table_pages,                    // 输出物理页列表
            NULL);
        if (ret != level_nr_pages)
        {
            pr_err("get user pages fault for level table\n");
            ret = ret < 0 ? ret : -EFAULT;
            goto err;
        }
        level_kernel_table = vmap(level_table_pages, level_nr_pages, VM_MAP, PAGE_KERNEL);
        if (!level_kernel_table)
        {
            ret = -ENOMEM;
            goto err;
        }

        pr_info("用户态表映射成功：内核地址=%p,大小=%zu字节,0号元素：%d\n",
                kernel_table, info.table_size, *(uint32_t *)kernel_table);

        xrc_nr_pages = (info.xrc_table_size + PAGE_SIZE - 1) / PAGE_SIZE;
        xrc_table_pages = kcalloc(xrc_nr_pages, sizeof(struct page *), GFP_KERNEL);
        if(!xrc_table_pages){
            ret = -ENOMEM;
            pr_err("alloc xrc table pages failed\n");
            goto err;
        }
        ret = get_user_pages(
            (unsigned long)info.xrc_table_addr, // 用户态虚拟地址
            xrc_nr_pages,                       // 页数
            FOLL_WRITE | FOLL_MLOCK,              // 可写+锁定内存不被换出
            xrc_table_pages,                    // 输出物理页列表
            NULL);
        if (ret != xrc_nr_pages){
            pr_err("get user pages fault for xrc table\n");
            ret = ret < 0 ? ret : -EFAULT;
            goto err;
        }
        xrc_kernel_table = vmap(xrc_table_pages, xrc_nr_pages, VM_MAP, PAGE_KERNEL);
        if(!xrc_kernel_table){
            ret = -ENOMEM;
            pr_err("vmap xrc table failed\n");
            goto err;
        }

       

        // 6. 将表传递给mlx5_ib模块
        if (mlx5_ib_register_external_table)
        {
            ret = mlx5_ib_register_external_table(kernel_table, info.table_size, table_pages,
                                                    level_kernel_table, info.level_table_size, level_table_pages,
                                                    xrc_kernel_table, info.xrc_table_size, xrc_table_pages, (int)info.xrc_qp_num_per_srm);
            if (ret)
            {
                pr_err("向mlx5_ib注册表失败：%d\n", ret);
                goto err;
            }
            pr_info("表已成功传递给mlx5_ib模块\n");
        }
        else
        {
            pr_err("mlx5_ib未导出mlx5_ib_register_external_table函数\n");
            ret = -ENOSYS;
            goto err;
        }
        return 0;
    }

err:
    return ret;
}

// 文件操作结构体（定义设备支持的操作）
static const struct file_operations bridge_fops = {
    .owner = THIS_MODULE,
    .unlocked_ioctl = bridge_ioctl, // 处理64位ioctl
    .compat_ioctl = bridge_ioctl,   // 处理32位兼容ioctl
    .llseek = no_llseek,            // 禁止lseek
};

// 模块初始化：创建设备节点
static int __init mlx5_table_bridge_init(void)
{
    int ret;

    // 1. 分配设备号
    ret = alloc_chrdev_region(&dev_num, 0, 1, DEV_NAME);
    if (ret)
    {
        pr_err("分配设备号失败（错误码：%d）\n", ret);
        return ret;
    }

    // 2. 初始化字符设备
    cdev_init(&bridge_cdev, &bridge_fops);
    bridge_cdev.owner = THIS_MODULE;

    // 3. 注册字符设备到内核
    ret = cdev_add(&bridge_cdev, dev_num, 1);
    if (ret)
    {
        pr_err("注册字符设备失败（错误码：%d）\n", ret);
        unregister_chrdev_region(dev_num, 1);
        return ret;
    }

    // 4. 创建设备类（用于自动生成/dev节点）
    bridge_class = class_create(THIS_MODULE, DEV_NAME);
    if (IS_ERR(bridge_class))
    {
        ret = PTR_ERR(bridge_class);
        pr_err("创建设备类失败（错误码：%d）\n", ret);
        cdev_del(&bridge_cdev);
        unregister_chrdev_region(dev_num, 1);
        return ret;
    }

    // 5. 创建设备节点（/dev/mlx5_table_bridge）
    if (IS_ERR(device_create(bridge_class, NULL, dev_num, NULL, DEV_NAME)))
    {
        pr_err("创建设备节点失败\n");
        class_destroy(bridge_class);
        cdev_del(&bridge_cdev);
        unregister_chrdev_region(dev_num, 1);
        return -EFAULT;
    }

    pr_info("mlx5_table_bridge模块加载成功，设备节点：/dev/%s\n", DEV_NAME);
    return 0;
}

// 模块退出：清理资源
static void __exit mlx5_table_bridge_exit(void)
{
    // // 1. 解除内核映射并释放物理页
    // if (kernel_table) {
    //     vunmap(kernel_table);
    //     put_user_pages(table_pages, nr_pages);
    //     kfree(table_pages);
    // }

    // table由mlx5_ib模块管理，无需释放

    // 2. 销毁设备节点和类
    device_destroy(bridge_class, dev_num);
    class_destroy(bridge_class);

    // 3. 注销字符设备
    cdev_del(&bridge_cdev);
    unregister_chrdev_region(dev_num, 1);

    pr_info("mlx5_table_bridge模块卸载成功\n");
}

// 模块入口/出口
module_init(mlx5_table_bridge_init);
module_exit(mlx5_table_bridge_exit);
