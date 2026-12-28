#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
cd -- "${SCRIPT_DIR}"

# 默认使用工程本地环境，其他环境可通过 VENV_DIR 指定。
VENV_DIR="${VENV_DIR:-${SCRIPT_DIR}/.venv}"
if [[ ! -f "${VENV_DIR}/bin/activate" ]]; then
	echo "缺少 Python 环境：${VENV_DIR}，准备方法见 app/doc/build_environment.md。" >&2
	exit 1
fi
source "${VENV_DIR}/bin/activate"
PYTHON_BIN="$(command -v python3)"
BUILD_DIR="${BUILD_DIR:-${SCRIPT_DIR}/build}"

if [[ -z "${ZEPHYR_SDK_INSTALL_DIR:-}" && -d "${HOME}/zephyr-sdk-0.17.4" ]]; then
	export ZEPHYR_SDK_INSTALL_DIR="${HOME}/zephyr-sdk-0.17.4"
fi
if [[ "${1:-}" == "--" ]]; then
	shift
fi
# Sysbuild 在读取应用配置前就解析板卡，必须显式传入板卡根目录。
"${PYTHON_BIN}" -m west build -d "${BUILD_DIR}" -p "${PRISTINE:-auto}" \
	-b gd32f470vgh --sysbuild app -- \
	-DBOARD_ROOT="${SCRIPT_DIR}/app" -DPython3_EXECUTABLE="${PYTHON_BIN}" "$@"

if [[ -f "${BUILD_DIR}/merged.hex" ]]; then
	IMAGE_NAME="gd32_rtos_v${APP_VERSION:-0.0.0.1}.hex"
	cp -f -- "${BUILD_DIR}/merged.hex" "${BUILD_DIR}/${IMAGE_NAME}"
	echo "Image: ${BUILD_DIR}/${IMAGE_NAME}"
else
	# OTA 配置只生成独立签名产物，不自动拼接为首次烧录镜像。
	echo "构建完成，镜像目录：${BUILD_DIR}/app/zephyr"
fi
