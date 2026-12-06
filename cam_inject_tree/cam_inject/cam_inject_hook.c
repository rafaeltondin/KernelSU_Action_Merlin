/*
 * cam_inject_hook.c - Hook integration for camera_isp.c
 *
 * This file contains the code that needs to be added to camera_isp.c
 * to enable frame injection.
 *
 * INTEGRATION INSTRUCTIONS:
 * =========================
 *
 * 1. Add at the top of camera_isp.c (after includes):
 *
 *    #include "../cam_inject/cam_inject.h"
 *
 * 2. Add these variables after the existing static variables (~line 760):
 *
 *    // CAM_INJECT: Pre-mapped VA for injection
 *    static void *cam_inject_imgo_va[2] = {NULL, NULL};  // CAM_A, CAM_B
 *    static void *cam_inject_rrzo_va[2] = {NULL, NULL};
 *    static size_t cam_inject_imgo_size[2] = {0, 0};
 *    static size_t cam_inject_rrzo_size[2] = {0, 0};
 *
 * 3. In ISP_ION_IMPORT case (~line 8606), after the handle is stored,
 *    add code to map the VA:
 *
 *    // CAM_INJECT: Map VA for injection
 *    if (IonNode.dmaPort == _imgo_ || IonNode.dmaPort == _rrzo_) {
 *        void *va = ion_map_kernel(pIon_client, handle);
 *        if (va) {
 *            if (IonNode.dmaPort == _imgo_) {
 *                cam_inject_imgo_va[IonNode.devNode] = va;
 *            } else {
 *                cam_inject_rrzo_va[IonNode.devNode] = va;
 *            }
 *            pr_info("cam_inject: mapped dma %d va %pK\n", IonNode.dmaPort, va);
 *        }
 *    }
 *
 * 4. In ISP_Irq_CAM_A (~line 14817), BEFORE wake_up_interruptible,
 *    add the injection hook:
 *
 *    // CAM_INJECT: Inject frame before waking HAL
 *    if (cam_inject_enabled && cam_inject_rrzo_va[0]) {
 *        cam_inject_copy_frame(cam_inject_rrzo_va[0], cam_inject_rrzo_size[0]);
 *    }
 *
 * 5. Similar change in ISP_Irq_CAM_B for the second camera
 *
 * 6. In Makefile, add cam_inject to compilation:
 *    obj-y += cam_inject/
 */

/*
 * Alternative approach: Use workqueue for safer injection
 *
 * The problem with injecting in IRQ context:
 * - memcpy of large frame (1-4MB) can take too long
 * - ion_map_kernel cannot be called in IRQ
 *
 * Solution: Use a high-priority workqueue
 *
 * In camera_isp.c, instead of calling cam_inject_copy_frame directly:
 *
 * 1. Set a flag and buffer index
 * 2. Schedule a workqueue
 * 3. Workqueue does the actual copy
 * 4. Workqueue wakes up HAL
 *
 * This adds ~1-2ms latency but is much safer.
 */

#ifdef CONFIG_CAM_INJECT_WORKQUEUE
#include <linux/workqueue.h>

static struct workqueue_struct *cam_inject_wq;
static DECLARE_WORK(cam_inject_work, cam_inject_work_handler);
static int pending_module = -1;

static void cam_inject_work_handler(struct work_struct *work)
{
    int module = pending_module;
    void *dst;
    size_t size;

    if (module < 0 || module > 1)
        return;

    dst = cam_inject_rrzo_va[module];
    size = cam_inject_rrzo_size[module];

    if (dst && size > 0) {
        cam_inject_copy_frame(dst, size);
    }

    /* Wake up HAL */
    wake_up_interruptible(&IspInfo.WaitQHeadCam
        [ISP_GetWaitQCamIndex(module)]
        [ISP_WAITQ_HEAD_IRQ_SW_P1_DONE]);

    pending_module = -1;
}

/* Call this from ISP_Irq_CAM_A instead of direct wake_up */
static void cam_inject_schedule(int module)
{
    if (cam_inject_enabled) {
        pending_module = module;
        queue_work(cam_inject_wq, &cam_inject_work);
    } else {
        /* No injection, wake up directly */
        wake_up_interruptible(&IspInfo.WaitQHeadCam
            [ISP_GetWaitQCamIndex(module)]
            [ISP_WAITQ_HEAD_IRQ_SW_P1_DONE]);
    }
}
#endif /* CONFIG_CAM_INJECT_WORKQUEUE */

/*
 * ACTUAL PATCH TO APPLY:
 * ======================
 *
 * File: drivers/misc/mediatek/cameraisp/src/mt6768/camera_isp.c
 *
 * The easiest integration is to add the hook directly in the IRQ handler.
 * Since we can't use ion_map_kernel in IRQ context, we need to know the
 * buffer VA beforehand.
 *
 * APPROACH: Store the PHYSICAL address from the register and use ioremap_cached
 * to get a virtual address. This is simpler than tracking ION handles.
 *
 * In ISP_Irq_CAM_A, around line 14817:
 *
 * BEFORE:
 *   if (IrqStatus & SW_PASS1_DON_ST) {
 *       wake_up_interruptible(&IspInfo.WaitQHeadCam
 *           [ISP_GetWaitQCamIndex(module)]
 *           [ISP_WAITQ_HEAD_IRQ_SW_P1_DONE]);
 *   }
 *
 * AFTER:
 *   if (IrqStatus & SW_PASS1_DON_ST) {
 *       // CAM_INJECT: Get buffer physical address from register
 *       if (cam_inject_enabled) {
 *           unsigned int rrzo_pa = ISP_RD32(CAM_REG_RRZO_BASE_ADDR(reg_module));
 *           void *rrzo_va = phys_to_virt(rrzo_pa);  // May not work for ION buffers
 *           if (rrzo_va) {
 *               cam_inject_copy_frame(rrzo_va, 1920*1080*3/2);  // NV21 1080p
 *           }
 *       }
 *       wake_up_interruptible(&IspInfo.WaitQHeadCam
 *           [ISP_GetWaitQCamIndex(module)]
 *           [ISP_WAITQ_HEAD_IRQ_SW_P1_DONE]);
 *   }
 *
 * NOTE: phys_to_virt may not work for ION DMA buffers because they may not
 * be in the kernel's direct-mapped region. A proper solution requires either:
 * 1. Pre-mapping the ION buffers when they're imported
 * 2. Using DMA APIs (dma_map_single, etc.)
 * 3. Modifying the HAL to use our buffer instead
 */
