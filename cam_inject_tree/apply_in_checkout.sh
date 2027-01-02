#!/usr/bin/env bash
# Aplica a tree cam_inject em cima do checkout MiCode merlin-r-oss.
#
# Uso (dentro do workflow, cwd = $GITHUB_WORKSPACE/kernel_workspace/android-kernel):
#   bash $GITHUB_WORKSPACE/cam_inject_tree/apply_in_checkout.sh
#
# Faz:
# 1. Copia drivers/misc/mediatek/cam_inject/ (modulo novo com SAFE)
# 2. Sobrescreve drivers/misc/mediatek/cameraisp/src/mt6768/camera_isp.c
#    (nossa versao com hooks defensivos + invalidacao ION_FREE + barreiras)
# 3. Adiciona `source "drivers/misc/mediatek/cam_inject/Kconfig"` ao Kconfig pai
# 4. Adiciona `obj-y += cam_inject/` ao Makefile pai
# 5. Adiciona CONFIG_CAM_INJECT=y ao defconfig (merlin_defconfig)
set -euo pipefail

TREE="${GITHUB_WORKSPACE:-$(pwd)}/cam_inject_tree"
ROOT="$(pwd)"

echo "=== apply cam_inject_tree em ${ROOT} ==="

# 1. cam_inject module
mkdir -p "${ROOT}/drivers/misc/mediatek/cam_inject"
cp -v "${TREE}/cam_inject/"* "${ROOT}/drivers/misc/mediatek/cam_inject/"

# 2. camera_isp.c (nossa versao com hooks P1)
CAMERA_ISP="${ROOT}/drivers/misc/mediatek/cameraisp/src/mt6768/camera_isp.c"
if [ ! -f "${CAMERA_ISP}" ]; then
    echo "ERRO: camera_isp.c nao encontrado em ${CAMERA_ISP}"
    exit 1
fi
cp -v "${TREE}/camera_isp.c" "${CAMERA_ISP}"

# 2b. camera_dip.c NAO e mais sobrescrito (V29).
#
# Motivo (causa raiz dos crashes/reboots da V15):
#   - O Makefile do DIP nao compila isp_50/ no MT6768 de fabrica; a V15
#     forcosamente habilitava o driver camera-dip, que tem
#     "mediatek,dip1" no of_match e passa a reivindicar o no
#     15022000.dip1.
#   - O camera_isp tambem lista "mediatek,dip1" (isp_of_ids) e antigamente
#     recebia esse no. Sem ele, o probe do camera_isp so populava 9 de 10
#     entradas em isp_devs em ORDEM DE PROBE, mas todo o driver indexa
#     isp_devs[<enum ISP_DEV_NODE_ENUM>]. Resultado: CAM_A apontava para o
#     bloco do cam3, CAM_B para camsv1, CAMSV1 para camsv3, ...,
#     CAMSV3/4 fora do vetor (garbage) -> ISR lia status zerado do bloco
#     errado (fila estourada de IRQ, WaitIrq timeout, HAL abort) e
#     READ_REGISTER em modulo alto dava Oops no ISP_ioctl.
#   - A camera_isp.c V29 agora indexa isp_devs pelo enum via compatible,
#     mas o driver camera-dip tambem nao deve ser compilado no MT6768:
#     sem ele o camera_isp volta a receber o dip1 (comportamento stock).

# 3. Kconfig pai
KCONFIG_PAI="${ROOT}/drivers/misc/mediatek/Kconfig"
if ! grep -q 'cam_inject/Kconfig' "${KCONFIG_PAI}"; then
    echo 'source "drivers/misc/mediatek/cam_inject/Kconfig"' >> "${KCONFIG_PAI}"
    echo "Kconfig pai atualizado"
fi

# 4. Makefile pai
MK_PAI="${ROOT}/drivers/misc/mediatek/Makefile"
if ! grep -q 'cam_inject/' "${MK_PAI}"; then
    echo 'obj-y += cam_inject/' >> "${MK_PAI}"
    echo "Makefile pai atualizado"
fi

# 5. defconfig
DEFCONFIG="${ROOT}/arch/arm64/configs/merlin_defconfig"
if [ -f "${DEFCONFIG}" ]; then
    if ! grep -q '^CONFIG_CAM_INJECT=y' "${DEFCONFIG}"; then
        echo 'CONFIG_CAM_INJECT=y' >> "${DEFCONFIG}"
        echo "defconfig atualizado"
    fi
fi

echo ""
echo "=== check final ==="
ls "${ROOT}/drivers/misc/mediatek/cam_inject/"
grep -c cam_inject "${KCONFIG_PAI}" "${MK_PAI}" "${DEFCONFIG}" 2>&1
grep cam_inject_copy_frame_safe "${CAMERA_ISP}" | head -3
grep -c probe_kernel_write "${ROOT}/drivers/misc/mediatek/cam_inject/cam_inject.c" 2>&1

# Check isp_devs indexado por enum (V29)
grep -n "static struct isp_device isp_devs\[" "${CAMERA_ISP}" | head -3
grep -n "idx=%d" "${CAMERA_ISP}" | head -3

echo "=== OK ==="
