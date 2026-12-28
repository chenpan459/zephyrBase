# SPDX-License-Identifier: Apache-2.0
if(CONFIG_MCUBOOT)
  if(NOT CONFIG_BOOT_SIGNATURE_TYPE_ECDSA_P256 OR NOT CONFIG_BOOT_SWAP_USING_SCRATCH)
    message(FATAL_ERROR "OTA requires signed ECDSA-P256 scratch-swap MCUboot")
  endif()
  if(NOT CONFIG_BOOT_IMAGE_ACCESS_HOOKS OR NOT CONFIG_BOOT_VALIDATE_SLOT0)
    message(FATAL_ERROR "OTA boot policy requires image access hooks and slot0 validation")
  endif()
  if(NOT EXISTS "${CONFIG_APP_ECAT_OTA_TRUST_HEADER}")
    message(FATAL_ERROR "Provide CONFIG_APP_ECAT_OTA_TRUST_HEADER with public board policy")
  endif()
  execute_process(COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_LIST_DIR}/../../tools/ota_package.py" check-trust
    --key "${CONFIG_BOOT_SIGNATURE_KEY_FILE}" --trust-header "${CONFIG_APP_ECAT_OTA_TRUST_HEADER}"
    --layout "${CONFIG_APP_ECAT_OTA_LAYOUT_ID}"
    RESULT_VARIABLE trust_result)
  if(NOT trust_result EQUAL 0)
    message(FATAL_ERROR "MCUboot signing key and OTA trusted public key do not match")
  endif()
  configure_file("${CONFIG_APP_ECAT_OTA_TRUST_HEADER}" "${CMAKE_CURRENT_BINARY_DIR}/ota_trust.h" COPYONLY)
  zephyr_library()
  zephyr_library_sources(boot_policy.c ../../src/ota/ecat_ota_image.c)
  zephyr_library_include_directories(../../src/ota "${CMAKE_CURRENT_BINARY_DIR}")
  zephyr_library_link_libraries(MCUBOOT_BOOTUTIL)
endif()
