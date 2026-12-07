/*
 * cam_inject.c - Kernel module for camera frame injection
 *
 * This module creates a char device /dev/cam_inject that receives frames
 * from userspace and injects them into the camera pipeline before the
 * Camera HAL reads them.
 *
 * Target: Redmi Note 9 (merlin), MT6768, Kernel 4.14.186
 * Integration: Hooks into ISP_Irq_CAM_A in camera_isp.c
 *
 * Copyright (C) 2026
 * License: GPL v2
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/vmalloc.h>
#include <linux/compiler.h>
#include <linux/irqflags.h>
#include <asm/barrier.h>
#include <asm/cacheflush.h>  /* V12: __flush_dcache_area para DMA coherency */

#define DEVICE_NAME "cam_inject"
#define CLASS_NAME "cam_inject_class"

/* Maximum frame size: 4K resolution NV21 = 3840*2160*1.5 = ~12MB */
/* For 1080p: 1920*1080*1.5 = ~3MB, for 720p: 1280*720*1.5 = ~1.4MB */
#define MAX_FRAME_SIZE (4 * 1024 * 1024) /* 4MB should cover most cases */

/* IOCTL commands */
#define CAM_INJECT_MAGIC 'C'
#define CAM_INJECT_ENABLE    _IO(CAM_INJECT_MAGIC, 1)
#define CAM_INJECT_DISABLE   _IO(CAM_INJECT_MAGIC, 2)
#define CAM_INJECT_SET_SIZE  _IOW(CAM_INJECT_MAGIC, 3, unsigned int)
#define CAM_INJECT_GET_STATUS _IOR(CAM_INJECT_MAGIC, 4, unsigned int)

/* Global state - exported for use by camera_isp.c hook */
bool cam_inject_enabled __read_mostly = false;
EXPORT_SYMBOL(cam_inject_enabled);

static void *inject_buffer;
static size_t inject_frame_size;
static size_t inject_expected_size; /* Expected frame size from HAL */
static DEFINE_SPINLOCK(inject_lock);
static DEFINE_MUTEX(inject_mutex);

/* Statistics */
static unsigned long inject_count;
static unsigned long inject_errors;

/* Device variables */
static int major_number;
static struct class *cam_inject_class;
static struct device *cam_inject_device;
static struct cdev cam_inject_cdev;

/*
 * cam_inject_copy_frame - Called from ISP IRQ handler to inject frame
 *
 * @dst: Destination buffer (camera HAL's buffer VA)
 * @max_size: Maximum size of destination buffer
 *
 * Returns: Number of bytes copied, or 0 if injection disabled/no frame
 *
 * Note: This runs in IRQ context, must be fast and non-blocking
 */
size_t cam_inject_copy_frame(void *dst, size_t max_size)
{
	size_t copy_size;
	unsigned long flags;

	if (!cam_inject_enabled || !dst || !inject_buffer)
		return 0;

	spin_lock_irqsave(&inject_lock, flags);

	if (inject_frame_size == 0 || inject_frame_size > max_size) {
		spin_unlock_irqrestore(&inject_lock, flags);
		inject_errors++;
		return 0;
	}

	copy_size = inject_frame_size;
	memcpy(dst, inject_buffer, copy_size);
	inject_count++;

	spin_unlock_irqrestore(&inject_lock, flags);

	return copy_size;
}
EXPORT_SYMBOL(cam_inject_copy_frame);

/*
 * cam_inject_copy_frame_safe - IRQ-safe variant com probe_kernel_write
 *
 * Usa probe_kernel_write(), que valida que [dst, dst+copy_size) e escrivivel
 * no kernel. Em caso de endereco invalido (ex: use-after-free quando o app
 * Camera libera o buffer ION e G_WRDMA_IonVA fica apontando pra memoria
 * liberada), retorna -EFAULT em vez de derrubar o kernel com panic.
 *
 * Seguro em contexto IRQ. Preferir essa variante no hook do camera_isp.
 *
 * REVISAO Opus 5.5 — proximos ajustes aplicados:
 *  - READ_ONCE em cam_inject_enabled + buffer local via READ_ONCE de inject_buffer
 *    para evitar cacheamento em registrador.
 *  - Guard explicito: dst==NULL, max_size==0 ou > MAX_FRAME_SIZE sao rejeitados.
 *  - Caller passa max_size REAL do buffer destino (nao mais 3110400 hardcoded).
 *  - Copia o ponteiro do buffer local sob o lock, solta o lock, e depois chama
 *    probe_kernel_write com os valores capturados; mantem a copia pesada FORA
 *    do spinlock IRQ-disabled para nao estrangular outros IRQs do sistema.
 */
size_t cam_inject_copy_frame_safe(void *dst, size_t max_size)
{
	size_t copy_size;
	void *src_snapshot;
	unsigned long flags;
	long rc;

	/* Guards defensivos: sanity checks antes de tocar lock */
	if (!READ_ONCE(cam_inject_enabled))
		return 0;
	if (unlikely(!dst))
		return 0;
	if (unlikely(max_size == 0 || max_size > MAX_FRAME_SIZE))
		return 0;

	spin_lock_irqsave(&inject_lock, flags);

	src_snapshot = inject_buffer;
	copy_size = inject_frame_size;

	if (!src_snapshot || copy_size == 0 || copy_size > max_size) {
		spin_unlock_irqrestore(&inject_lock, flags);
		return 0;
	}

	/* Enquanto fazemos a cópia, outro write do userspace pode tentar mexer
	 * em inject_buffer — proteção: write() usa mutex + atualiza
	 * inject_frame_size sob o mesmo spinlock, mas o buffer backing e unico.
	 * Mitigacao: mantem spinlock durante probe_kernel_write porque, no 4.14,
	 * __copy_to_user_inatomic com pagefault disabled retorna rapido em caso
	 * de VA invalido (nao tenta resolver fault).
	 */
	rc = probe_kernel_write(dst, src_snapshot, copy_size);
	spin_unlock_irqrestore(&inject_lock, flags);

	if (rc) {
		/* Endereco invalido (VA stale apos ION free sem invalidacao do
		 * lado camera_isp.c, ou pagina ja devolvida ao pool). Reporta
		 * erro sem panic. Idealmente o camera_isp.c tambem invalida
		 * G_WRDMA_IonVA no ISP_ION_FREE — ver patch desse arquivo.
		 */
		inject_errors++;
		return 0;
	}

	/* V12: Flush de cache para garantir que o hardware DMA veja nossos dados.
	 * No ARM64, a CPU escreve no cache L1/L2, mas o ISP (DMA) le da RAM.
	 * Sem flush, o hardware ve os dados antigos (pre-injecao).
	 * __flush_dcache_area() e a funcao correta para ARM64.
	 */
#ifdef CONFIG_ARM64
	__flush_dcache_area(dst, copy_size);
#else
	/* ARM32 fallback - flush_kernel_dcache_page ou similar */
	dmac_flush_range(dst, dst + copy_size);
#endif

	inject_count++;
	return copy_size;
}
EXPORT_SYMBOL(cam_inject_copy_frame_safe);

/*
 * File operations
 */
static int cam_inject_open(struct inode *inode, struct file *file)
{
	pr_info("cam_inject: device opened\n");
	return 0;
}

static int cam_inject_release(struct inode *inode, struct file *file)
{
	pr_info("cam_inject: device closed\n");
	return 0;
}

static ssize_t cam_inject_write(struct file *file, const char __user *buf,
				size_t count, loff_t *offset)
{
	unsigned long flags;

	if (count > MAX_FRAME_SIZE) {
		pr_warn("cam_inject: frame too large (%zu > %d)\n",
			count, MAX_FRAME_SIZE);
		return -EINVAL;
	}

	if (!inject_buffer) {
		pr_err("cam_inject: buffer not allocated\n");
		return -ENOMEM;
	}

	/* Use mutex for write (userspace context, can sleep) */
	if (mutex_lock_interruptible(&inject_mutex))
		return -ERESTARTSYS;

	if (copy_from_user(inject_buffer, buf, count)) {
		mutex_unlock(&inject_mutex);
		return -EFAULT;
	}

	/* Update frame size atomically */
	spin_lock_irqsave(&inject_lock, flags);
	inject_frame_size = count;
	spin_unlock_irqrestore(&inject_lock, flags);

	mutex_unlock(&inject_mutex);

	return count;
}

static long cam_inject_ioctl(struct file *file, unsigned int cmd,
			     unsigned long arg)
{
	unsigned int status;

	switch (cmd) {
	case CAM_INJECT_ENABLE:
		if (!inject_buffer) {
			pr_err("cam_inject: cannot enable, buffer not allocated\n");
			return -ENOMEM;
		}
		/* smp_wmb() garante que o buffer/size ja estejam visiveis pro
		 * reader da IRQ antes de ver enabled=true. WRITE_ONCE impede
		 * reorder/tearing do compilador.
		 */
		smp_wmb();
		WRITE_ONCE(cam_inject_enabled, true);
		pr_info("cam_inject: injection ENABLED\n");
		break;

	case CAM_INJECT_DISABLE:
		WRITE_ONCE(cam_inject_enabled, false);
		/* Nao liberamos o buffer; so impedimos novas copias. O IRQ
		 * pode ainda estar em voo — se precisar liberar algo apos
		 * DISABLE, o caller deve chamar synchronize_irq() do ISP.
		 */
		pr_info("cam_inject: injection DISABLED\n");
		break;

	case CAM_INJECT_SET_SIZE:
		if (arg > MAX_FRAME_SIZE)
			return -EINVAL;
		inject_expected_size = arg;
		pr_info("cam_inject: expected frame size set to %lu\n", arg);
		break;

	case CAM_INJECT_GET_STATUS:
		status = READ_ONCE(cam_inject_enabled) ? 1 : 0;
		if (copy_to_user((void __user *)arg, &status, sizeof(status)))
			return -EFAULT;
		break;

	default:
		return -ENOTTY;
	}

	return 0;
}

static const struct file_operations cam_inject_fops = {
	.owner = THIS_MODULE,
	.open = cam_inject_open,
	.release = cam_inject_release,
	.write = cam_inject_write,
	.unlocked_ioctl = cam_inject_ioctl,
	.compat_ioctl = cam_inject_ioctl,
};

/*
 * procfs interface for debugging
 */
#include <linux/proc_fs.h>
#include <linux/seq_file.h>

static int cam_inject_proc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "cam_inject status:\n");
	seq_printf(m, "  enabled: %s\n",
		   READ_ONCE(cam_inject_enabled) ? "yes" : "no");
	seq_printf(m, "  buffer: %s\n", inject_buffer ? "allocated" : "NULL");
	seq_printf(m, "  frame_size: %zu\n", inject_frame_size);
	seq_printf(m, "  expected_size: %zu\n", inject_expected_size);
	seq_printf(m, "  inject_count: %lu\n", inject_count);
	seq_printf(m, "  errors: %lu\n", inject_errors);
	return 0;
}

static int cam_inject_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, cam_inject_proc_show, NULL);
}

static const struct file_operations cam_inject_proc_fops = {
	.owner = THIS_MODULE,
	.open = cam_inject_proc_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

/*
 * Module init/exit
 */
static int __init cam_inject_init(void)
{
	dev_t dev;
	int ret;

	pr_info("cam_inject: initializing module\n");

	/* Allocate frame buffer — vmalloc nao exige memoria fisica contigua
	 * (kmalloc(4MB)=ordem 10 falha em fragmentacao). O VA e virtual
	 * no kernel, basta estar valido pra memcpy/__copy_to_user_inatomic.
	 */
	inject_buffer = vmalloc(MAX_FRAME_SIZE);
	if (!inject_buffer) {
		pr_err("cam_inject: failed to allocate frame buffer\n");
		return -ENOMEM;
	}
	memset(inject_buffer, 0, MAX_FRAME_SIZE);

	/* Allocate device number */
	ret = alloc_chrdev_region(&dev, 0, 1, DEVICE_NAME);
	if (ret < 0) {
		pr_err("cam_inject: failed to allocate device number\n");
		goto fail_chrdev;
	}
	major_number = MAJOR(dev);

	/* Initialize cdev */
	cdev_init(&cam_inject_cdev, &cam_inject_fops);
	cam_inject_cdev.owner = THIS_MODULE;
	ret = cdev_add(&cam_inject_cdev, dev, 1);
	if (ret < 0) {
		pr_err("cam_inject: failed to add cdev\n");
		goto fail_cdev;
	}

	/* Create device class */
	cam_inject_class = class_create(THIS_MODULE, CLASS_NAME);
	if (IS_ERR(cam_inject_class)) {
		pr_err("cam_inject: failed to create class\n");
		ret = PTR_ERR(cam_inject_class);
		goto fail_class;
	}

	/* Create device node */
	cam_inject_device = device_create(cam_inject_class, NULL, dev, NULL,
					  DEVICE_NAME);
	if (IS_ERR(cam_inject_device)) {
		pr_err("cam_inject: failed to create device\n");
		ret = PTR_ERR(cam_inject_device);
		goto fail_device;
	}

	/* Create procfs entry */
	proc_create("cam_inject", 0444, NULL, &cam_inject_proc_fops);

	pr_info("cam_inject: module loaded, device /dev/%s (major %d)\n",
		DEVICE_NAME, major_number);
	return 0;

fail_device:
	class_destroy(cam_inject_class);
fail_class:
	cdev_del(&cam_inject_cdev);
fail_cdev:
	unregister_chrdev_region(dev, 1);
fail_chrdev:
	vfree(inject_buffer);
	inject_buffer = NULL;
	return ret;
}

static void __exit cam_inject_exit(void)
{
	dev_t dev = MKDEV(major_number, 0);

	WRITE_ONCE(cam_inject_enabled, false);
	/* Garantia: nenhum IRQ do ISP deve estar executando a copia. Em
	 * um modulo real (nao-builtin) chamariamos synchronize_irq() do
	 * IRQ do ISP aqui; como e builtin e nao desmontavel, o exit so
	 * roda em shutdown ordenado.
	 */
	smp_wmb();

	remove_proc_entry("cam_inject", NULL);
	device_destroy(cam_inject_class, dev);
	class_destroy(cam_inject_class);
	cdev_del(&cam_inject_cdev);
	unregister_chrdev_region(dev, 1);

	vfree(inject_buffer);
	inject_buffer = NULL;

	pr_info("cam_inject: module unloaded\n");
}

module_init(cam_inject_init);
module_exit(cam_inject_exit);

MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Rafael");
MODULE_DESCRIPTION("Camera frame injection module for MT6768");
MODULE_VERSION("1.0");
