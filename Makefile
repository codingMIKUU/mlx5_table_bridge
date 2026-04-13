# Makefile for mlx5_table_bridge module
obj-m += mlx5_table_bridge.o

# 内核源码路径（自动获取当前系统内核）
KERNELDIR ?= /lib/modules/$(shell uname -r)/build

# 你修改后的mlx5_ib源码中头文件所在路径（默认按仓库相对路径推导，可覆盖）
MY_MLX5_IB_HEADER ?= $(abspath ../rdma-kerndriver/drivers/infiniband/hw/mlx5)

# 添加mlx5_ib模块的Module.symvers路径（mlx5_ib编译后生成的文件）
MY_MLX5_IB_SYMBOLS ?= $(abspath ../rdma-kerndriver/Module.symvers)

# 告诉内核编译系统额外引用mlx5_ib的符号表
KBUILD_EXTRA_SYMBOLS += $(MY_MLX5_IB_SYMBOLS)

# 编译规则
all:
	make -C $(KERNELDIR) M=$(CURDIR) EXTRA_CFLAGS="-I$(MY_MLX5_IB_HEADER)" modules

# 清理编译产物
clean:
	make -C $(KERNELDIR) M=$(CURDIR) clean

# 安装模块（可选）
install:
	sudo insmod mlx5_table_bridge.ko

# 卸载模块（可选）
uninstall:
	sudo rmmod mlx5_table_bridge