# SPDX-License-Identifier: Apache-2.0

# SEGGER has no GD32F470VGH device. GD32F450VG matches this part's
# Cortex-M4F core, LQFP100 package and 1024 KB flash.
board_runner_args(jlink "--device=GD32F450VG" "--speed=4000")

include(${ZEPHYR_BASE}/boards/common/openocd.board.cmake)
include(${ZEPHYR_BASE}/boards/common/jlink.board.cmake)
