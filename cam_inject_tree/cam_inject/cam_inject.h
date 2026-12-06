/*
 * cam_inject.h - Header for camera frame injection module
 *
 * Include this header in camera_isp.c to use the injection hook.
 */

#ifndef _CAM_INJECT_H_
#define _CAM_INJECT_H_

#include <linux/types.h>

/* Global flag - true when injection is enabled */
extern bool cam_inject_enabled;

/*
 * cam_inject_copy_frame - Copy injected frame to camera buffer
 *
 * @dst: Destination buffer (virtual address)
 * @max_size: Maximum size of destination buffer
 *
 * Returns: Number of bytes copied, or 0 if no injection
 *
 * Call this from ISP IRQ handler BEFORE waking up the HAL.
 * This function is safe to call in IRQ context.
 */
extern size_t cam_inject_copy_frame(void *dst, size_t max_size);

/*
 * cam_inject_copy_frame_safe - IRQ-safe variant usando probe_kernel_write.
 * Em caso de dst invalido (use-after-free apos ion free pelo userspace)
 * retorna 0 em vez de derrubar o kernel. Preferir essa no IRQ handler.
 */
extern size_t cam_inject_copy_frame_safe(void *dst, size_t max_size);

/*
 * Macro de uso no ISP IRQ handler.
 *
 * Usa a variante _safe (probe_kernel_write) por padrao — a versao
 * UNSAFE (cam_inject_copy_frame) ficou disponivel para debug mas NAO
 * deve ser chamada em runtime; ela pode derrubar o kernel em caso de
 * VA invalido (use-after-free de buffer ION liberado).
 *
 *   if (IrqStatus & SW_PASS1_DON_ST) {
 *       CAM_INJECT_HOOK(buffer_va, buffer_size);
 *       wake_up_interruptible(...);
 *   }
 */
#define CAM_INJECT_HOOK(dst, max_size)					\
	do {								\
		if (READ_ONCE(cam_inject_enabled) && (dst) &&		\
		    (max_size) != 0) {					\
			cam_inject_copy_frame_safe((dst), (max_size));	\
		}							\
	} while (0)

#endif /* _CAM_INJECT_H_ */
