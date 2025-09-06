#include <linux/build-salt.h>
#include <linux/module.h>
#include <linux/vermagic.h>
#include <linux/compiler.h>

BUILD_SALT;

MODULE_INFO(vermagic, VERMAGIC_STRING);
MODULE_INFO(name, KBUILD_MODNAME);

__visible struct module __this_module
__section(.gnu.linkonce.this_module) = {
	.name = KBUILD_MODNAME,
	.init = init_module,
#ifdef CONFIG_MODULE_UNLOAD
	.exit = cleanup_module,
#endif
	.arch = MODULE_ARCH_INIT,
};

#ifdef CONFIG_RETPOLINE
MODULE_INFO(retpoline, "Y");
#endif

static const struct modversion_info ____versions[]
__used __section(__versions) = {
	{ 0xa4b86400, "module_layout" },
	{ 0xdfffad6, "no_llseek" },
	{ 0xf6cb2bfb, "device_destroy" },
	{ 0x74007fb7, "class_destroy" },
	{ 0x8b58c8f8, "device_create" },
	{ 0x725a8218, "cdev_del" },
	{ 0xcaed4f8, "__class_create" },
	{ 0x6091b333, "unregister_chrdev_region" },
	{ 0xd2198226, "cdev_add" },
	{ 0xb5739c63, "cdev_init" },
	{ 0xe3ec2f2b, "alloc_chrdev_region" },
	{ 0xfc613e95, "mlx5_ib_register_external_table" },
	{ 0xc5850110, "printk" },
	{ 0xdecd0b29, "__stack_chk_fail" },
	{ 0x94961283, "vunmap" },
	{ 0xb4de9a31, "vmap" },
	{ 0xd38cd261, "__default_kernel_pte_mask" },
	{ 0x8a35b432, "sme_me_mask" },
	{ 0x3316f112, "put_user_pages" },
	{ 0x37a0cba, "kfree" },
	{ 0x465ee3c5, "get_user_pages" },
	{ 0x362ef408, "_copy_from_user" },
	{ 0xbdfb6dbb, "__fentry__" },
	{ 0xeb233a45, "__kmalloc" },
};

MODULE_INFO(depends, "mlx5_ib");


MODULE_INFO(srcversion, "DAC3957C525258FAC705FAC");
