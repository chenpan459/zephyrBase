# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

# Board definition lives in app/boards, outside the Zephyr tree.
set(BOARD_ROOT ${CMAKE_CURRENT_SOURCE_DIR})

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(gd32f470vgh)

target_sources_ifdef(CONFIG_APP_ECAT_GD32_TRNG app PRIVATE
	src/ethercat/ecat_entropy_gd32.c)
target_sources(app PRIVATE src/ota/ecat_ota.c src/ota/ecat_ota_image.c
	src/ota/ecat_ota_zephyr.c)
target_sources(app PRIVATE src/interfaces/ecat_motor_snapshot.c)
target_sources_ifdef(CONFIG_APP_ECAT_OTA_PERSISTENT app PRIVATE
	src/ota/ecat_ota_journal.c src/ota/ecat_ota_store.c)
target_include_directories(app PRIVATE src/ota)

target_sources(app PRIVATE
	src/main.c
	src/led.c
	src/key.c
	src/shell.c
	src/i2c.c
	src/uart1.c
	src/foc/foc_adc.c
	src/foc/foc_control.c
	src/foc/foc_position.c
	src/foc/foc_shell.c
	src/ethercat/ecat_esc.c
	src/ethercat/lan9252.c
	src/ethercat/ecat_lan9252.c
	src/ethercat/ecat_mailbox.c
	src/ethercat/ecat_dc.c
	src/ethercat/ecat_al.c
	src/ethercat/ecat_output_guard.c
	src/ethercat/ecat_sync.c
	src/ethercat/ecat_od.c
	src/ethercat/ecat_board.c
	src/ethercat/ecat_foe_store.c
	src/ethercat/ecat_eoe_net.c
	src/ethercat/ecat_cia402.c
	src/ethercat/ecat_pdo.c
	src/ethercat/ecat_drive.c
	src/ethercat/ecat_foc_bridge.c
	src/ethercat/ecat_shell.c
)
