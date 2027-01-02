/* CAM_INJECT DESABILITADO - stub para teste
 *
 * Define cam_inject_enabled como variavel estatica = 0
 * para que todos os blocos que verificam if (cam_inject_enabled)
 * sejam pulados em runtime.
 *
 * As funcoes de copia sao stubs vazios.
 */
#ifndef CAM_INJECT_STUB_H
#define CAM_INJECT_STUB_H

static int cam_inject_enabled = 0;
static inline void cam_inject_copy_frame(void *va, size_t sz) {}
static inline void cam_inject_copy_frame_safe(void *va, size_t sz) {}

#endif
