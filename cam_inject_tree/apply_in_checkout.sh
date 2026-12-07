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

# 2b. camera_dip.c (V15: hooks P2/DIP para injecao no output do processador)
CAMERA_DIP="${ROOT}/drivers/misc/mediatek/cameraisp/dip/isp_50/camera_dip.c"
DIP_MAKEFILE="${ROOT}/drivers/misc/mediatek/cameraisp/dip/Makefile"

# IMPORTANTE: O Makefile do DIP so compila isp_50/ para alguns chips.
# MT6768 (merlin) NAO esta na lista original. Precisamos adicionar.
if [ -f "${DIP_MAKEFILE}" ]; then
    if ! grep -q 'CONFIG_MACH_MT6768' "${DIP_MAKEFILE}"; then
        # Adicionar suporte a MT6768 logo antes da definicao de subdir-ccflags
        sed -i '/^subdir-ccflags-y/i \
ifeq ($(CONFIG_MACH_MT6768),y)\
  obj-y += $(subst ",,isp_50)/\
endif\
' "${DIP_MAKEFILE}"
        echo "DIP Makefile atualizado para MT6768"
    fi
fi

if [ -f "${CAMERA_DIP}" ]; then
    cp -v "${TREE}/camera_dip.c" "${CAMERA_DIP}"
    echo "camera_dip.c atualizado com hooks V15"
else
    echo "AVISO: camera_dip.c nao encontrado em ${CAMERA_DIP} - pulando V15"
fi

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

# Check V15 (P2/DIP)
if [ -f "${CAMERA_DIP}" ]; then
    echo "V15 camera_dip.c:"
    grep -c "CAM_INJECT_DIP" "${CAMERA_DIP}" 2>&1 || true
fi

echo "=== OK ==="
