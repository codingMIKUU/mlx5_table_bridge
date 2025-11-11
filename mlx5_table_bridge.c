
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
    void *idx_table_addr[NUM_USER_THREADS][NUM_SCHED];
    void *hash_table_addr[NUM_USER_THREADS][NUM_SCHED];

    size_t level_table_size;
    size_t table_size;
    size_t idx_table_size[NUM_USER_THREADS][NUM_SCHED];
    size_t hash_table_size[NUM_USER_THREADS][NUM_SCHED];

    int hash_table_entry_num_per_bucket;
};

// 全局变量：存储映射后的内核地址（供mlx5_ib访问）
static void *kernel_table, *level_kernel_table, *idx_table[NUM_USER_THREADS][NUM_SCHED],
    *hash_table[NUM_USER_THREADS][NUM_SCHED];
static struct page **table_pages, **level_table_pages,
    **idx_table_pages[NUM_USER_THREADS][NUM_SCHED], **hash_table_pages[NUM_USER_THREADS][NUM_SCHED];
static unsigned int nr_pages, level_nr_pages, idx_nr_pages[NUM_USER_THREADS][NUM_SCHED],
    hash_nr_pages[NUM_USER_THREADS][NUM_SCHED];

// 声明mlx5_ib模块的注册函数（假设mlx5_ib导出了该符号）
// 实际需根据mlx5_ib源码确认函数原型，此处为示例
extern int mlx5_ib_register_external_table(void *table, size_t size, struct page **pages, void *level_table, size_t level_size, struct page **level_pages,
                                           void *idx_table[][NUM_SCHED], size_t idx_size, struct page **idx_pages[][NUM_SCHED],
                                           void *hash_table[][NUM_SCHED], size_t hash_size, struct page **hash_pages[][NUM_SCHED],
                                            int hash_table_entry_num_per_bucket);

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
            goto wqe_table_err0;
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
            goto wqe_table_err1;
        }

        // 5. 将物理页映射为内核连续虚拟地址
        kernel_table = vmap(table_pages, nr_pages, VM_MAP, PAGE_KERNEL);
        if (!kernel_table)
        {
            ret = -ENOMEM;
            goto wqe_table_err2;
        }

        // level table
        level_nr_pages = (info.level_table_size + PAGE_SIZE - 1) / PAGE_SIZE;
        level_table_pages = kcalloc(level_nr_pages, sizeof(struct page *), GFP_KERNEL);
        if (!level_table_pages)
        {
            ret = -ENOMEM;
            goto level_table_err0;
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
            goto level_table_err1;
        }
        level_kernel_table = vmap(level_table_pages, level_nr_pages, VM_MAP, PAGE_KERNEL);
        if (!level_kernel_table)
        {
            ret = -ENOMEM;
            goto level_table_err2;
        }

        pr_info("用户态表映射成功：内核地址=%p,大小=%zu字节,0号元素：%d\n",
                kernel_table, info.table_size, *(uint32_t *)kernel_table);

        // idx table
        for(i = 0;i<NUM_USER_THREADS;i++){
            for(j = 0;j<NUM_SCHED;j++){
                if(info.idx_table_size[i][j] == 0)continue;
                idx_nr_pages[i][j] = (info.idx_table_size[i][j]+PAGE_SIZE-1)/PAGE_SIZE;
                idx_table_pages[i][j] = kcalloc(idx_nr_pages[i][j],sizeof(struct page*),GFP_KERNEL);
                if(!idx_table_pages[i][j]){
                    ret = -ENOMEM;
                    goto idx_table_err0;
                }
            }
        }

        for(i = 0;i<NUM_USER_THREADS;i++){
            for(j = 0;j<NUM_SCHED;j++){
                if(info.idx_table_size[i][j] == 0)continue;
                ret = get_user_pages(
                    (unsigned long)info.idx_table_addr[i][j], // 用户态虚拟地址
                    idx_nr_pages[i][j],                       // 页数
                    FOLL_WRITE | FOLL_MLOCK,              // 可写+锁定内存不被换出
                    idx_table_pages[i][j],                    // 输出物理页列表
                    NULL);
                if (ret != idx_nr_pages[i][j])
                {
                    pr_err("get user pages fault for idx table\n");
                    ret = ret < 0 ? ret : -EFAULT;
                    goto idx_table_err1;
                }
            }
        }

        for(i = 0;i<NUM_USER_THREADS;i++){
            for(j = 0;j<NUM_SCHED;j++){
                if(info.idx_table_size[i][j] == 0)continue;
                idx_table[i][j] = vmap(idx_table_pages[i][j],idx_nr_pages[i][j],VM_MAP,PAGE_KERNEL);
                if (!idx_table[i][j])
                {
                    ret = -ENOMEM;
                    goto idx_table_err2;
                }
            }
        }

        //hash table
        for(i= 0;i<NUM_USER_THREADS;i++){
            for(j = 0;j<NUM_SCHED;j++){
                if(info.hash_table_size[i][j] == 0)continue;
                hash_nr_pages[i][j] = (info.hash_table_size[i][j]+PAGE_SIZE-1)/PAGE_SIZE;
                hash_table_pages[i][j] = kcalloc(hash_nr_pages[i][j],sizeof(struct page*),GFP_KERNEL);
                if(!hash_table_pages[i][j]){
                    ret = -ENOMEM;
                    goto hash_table_err0;
                }
            }
        }

        for(i = 0;i<NUM_USER_THREADS;i++){
            for(j = 0;j<NUM_SCHED;j++){
                if(info.hash_table_size[i][j] == 0)continue;
                ret = get_user_pages(
                    (unsigned long)info.hash_table_addr[i][j], // 用户态虚拟地址
                    hash_nr_pages[i][j],                       // 页数
                    FOLL_WRITE | FOLL_MLOCK,              // 可写+锁定内存不被换出
                    hash_table_pages[i][j],                    // 输出物理页列表
                    NULL);
                if (ret != hash_nr_pages[i][j])
                {
                    pr_err("get user pages fault for hash table\n");
                    ret = ret < 0 ? ret : -EFAULT;
                    goto hash_table_err1;
                }
            }
        }

        for(i = 0;i<NUM_USER_THREADS;i++){
            for(j = 0;j<NUM_SCHED;j++){
                if(info.hash_table_size[i][j] == 0)continue;
                hash_table[i][j] = vmap(hash_table_pages[i][j],hash_nr_pages[i][j],VM_MAP,PAGE_KERNEL);
                if (!hash_table[i][j])
                {
                    ret = -ENOMEM;
                    goto hash_table_err2;
                }
            }
        }

        // 6. 将表传递给mlx5_ib模块
        if (mlx5_ib_register_external_table)
        {
            ret = mlx5_ib_register_external_table(kernel_table, info.table_size, table_pages,
                                                    level_kernel_table, info.level_table_size, level_table_pages,
                                                    idx_table, info.idx_table_size[0][0], idx_table_pages,
                                                    hash_table,info.hash_table_size[0][0],hash_table_pages,
                                                    info.hash_table_entry_num_per_bucket);
            if (ret)
            {
                pr_err("向mlx5_ib注册表失败：%d\n", ret);
                goto map_err;
            }
            pr_info("表已成功传递给mlx5_ib模块\n");
        }
        else
        {
            pr_err("mlx5_ib未导出mlx5_ib_register_external_table函数\n");
            ret = -ENOSYS;
            goto map_err;
        }
        return 0;
    }

map_err:
    i = NUM_USER_THREADS-1;
    j = NUM_SCHED;

hash_table_err2:
    for(k = 0;k<=i;k++){
        for(l = 0;l<j;l++){
            if(info.hash_table_size[k][l] == 0)continue;
            vunmap(hash_table[k][l]);
        }
    }    

    i = NUM_USER_THREADS-1;
    j = NUM_SCHED;

hash_table_err1:
    for(k = 0;k<=i;k++){
        for(l = 0;l<j;l++){
            if(info.hash_table_size[k][l] == 0)continue;
            put_user_pages(hash_table_pages[k][l],hash_nr_pages[k][l]);
        }
    }    
    i = NUM_USER_THREADS-1;
    j = NUM_SCHED;   

hash_table_err0:
    for(k = 0;k<=i;k++){
        for(l = 0;l<j;l++){
            if(info.hash_table_size[k][l] == 0)continue;
            kfree(hash_table_pages[k][l]);
        }
    }
    i = NUM_USER_THREADS-1;
    j = NUM_SCHED;

idx_table_err2:
    for(k = 0;k<=i;k++){
        for(l = 0;l<j;l++){
            if(info.idx_table_size[k][l] == 0)continue;
            vunmap(idx_table[k][l]);
        }
    }    

    i = NUM_USER_THREADS-1;
    j = NUM_SCHED;

idx_table_err1:
    for(k = 0;k<=i;k++){
        for(l = 0;l<j;l++){
            if(info.idx_table_size[k][l] == 0)continue;
            put_user_pages(idx_table_pages[k][l],idx_nr_pages[k][l]);
        }
    }    
    i = NUM_USER_THREADS-1;
    j = NUM_SCHED;
idx_table_err0:
    for(k = 0;k<=i;k++){
        for(l = 0;l<j;l++){
            if(info.idx_table_size[k][l] == 0)continue;
            kfree(idx_table_pages[k][l]);
        }
    }
    vunmap(level_kernel_table);
level_table_err2:
    put_user_pages(level_table_pages, level_nr_pages);
level_table_err1:
    kfree(level_table_pages);
level_table_err0:
    vunmap(kernel_table);
wqe_table_err2:
    put_user_pages(table_pages, nr_pages);
wqe_table_err1:
    kfree(table_pages);
wqe_table_err0:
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
