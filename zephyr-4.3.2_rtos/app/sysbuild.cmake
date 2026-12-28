# Application board files. MCUboot keeps the base in mcuboot/.
set(GD32_BOARD_DIR ${CMAKE_CURRENT_LIST_DIR}/boards/gd/gd32f470vgh)
set(app_DTC_OVERLAY_FILE ${GD32_BOARD_DIR}/zephyr/board.overlay
	CACHE INTERNAL "Application devicetree overlay" FORCE)
set(app_EXTRA_CONF_FILE ${GD32_BOARD_DIR}/zephyr/board.conf
	CACHE INTERNAL "Application board Kconfig fragment" FORCE)

# OTA 是显式选择，默认构建和现有设备的引导模式不自动改变。
if(APP_ECAT_OTA_DURABLE_PROFILE)
	set(APP_ECAT_OTA_PROFILE ON)
endif()
if(APP_ECAT_OTA_PROFILE)
	set(app_EXTRA_CONF_FILE "${GD32_BOARD_DIR}/zephyr/board.conf;${CMAKE_CURRENT_LIST_DIR}/ota.conf"
		CACHE INTERNAL "OTA application configuration" FORCE)
	set(app_EXTRA_DTC_OVERLAY_FILE "${CMAKE_CURRENT_LIST_DIR}/ota.overlay"
		CACHE INTERNAL "OTA watchdog overlay" FORCE)
endif()
if(APP_ECAT_OTA_DURABLE_PROFILE)
	set(app_EXTRA_CONF_FILE "${GD32_BOARD_DIR}/zephyr/board.conf;${CMAKE_CURRENT_LIST_DIR}/ota.conf;${CMAKE_CURRENT_LIST_DIR}/ota_durable.conf"
		CACHE INTERNAL "Durable OTA configuration" FORCE)
	set(app_EXTRA_DTC_OVERLAY_FILE "${CMAKE_CURRENT_LIST_DIR}/ota.overlay;${CMAKE_CURRENT_LIST_DIR}/ota_durable.overlay"
		CACHE INTERNAL "Durable OTA layout" FORCE)
	set(mcuboot_EXTRA_DTC_OVERLAY_FILE "${CMAKE_CURRENT_LIST_DIR}/ota.overlay;${CMAKE_CURRENT_LIST_DIR}/ota_durable.overlay"
		CACHE INTERNAL "Matching durable MCUboot layout" FORCE)
	if(NOT "${mcuboot_EXTRA_CONF_FILE}" MATCHES "ota_durable_mcuboot.conf")
		set(mcuboot_EXTRA_CONF_FILE "${mcuboot_EXTRA_CONF_FILE};${CMAKE_CURRENT_LIST_DIR}/ota_durable_mcuboot.conf"
			CACHE STRING "Durable boot policy" FORCE)
	endif()
endif()

# Combine MCUboot at 0x08000000 with the signed application at 0x08020000.
set(MERGED_HEX ${CMAKE_BINARY_DIR}/merged.hex)

if(NOT APP_ECAT_OTA_PROFILE)
add_custom_target(merged_hex ALL
	COMMAND ${Python3_EXECUTABLE}
		${ZEPHYR_BASE}/scripts/build/mergehex.py
		-o ${MERGED_HEX}
		${CMAKE_BINARY_DIR}/mcuboot/zephyr/zephyr.hex
		${CMAKE_BINARY_DIR}/app/zephyr/zephyr.signed.hex
	DEPENDS mcuboot app
	BYPRODUCTS ${MERGED_HEX}
	VERBATIM
	COMMENT "Merging MCUboot and signed application into merged.hex"
)
endif()
