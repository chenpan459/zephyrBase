cmake_minimum_required(VERSION 3.20)
project(ethercat_protocol_tests C)
find_package(Threads REQUIRED)
find_package(Python3 COMPONENTS Interpreter REQUIRED)
enable_testing()
set(ECAT ${CMAKE_CURRENT_SOURCE_DIR}/../src/ethercat)
add_executable(ethercat_protocol_test ethercat_protocol_test.c
    ${ECAT}/ecat_mailbox.c ${ECAT}/ecat_dc.c ${ECAT}/ecat_al.c ${ECAT}/ecat_drive.c
    ${ECAT}/ecat_cia402.c ${ECAT}/ecat_pdo.c ${ECAT}/ecat_esc.c
    ${ECAT}/ecat_output_guard.c ${ECAT}/ecat_sync.c ${ECAT}/ecat_od.c)
target_include_directories(ethercat_protocol_test PRIVATE ${ECAT})
target_compile_options(ethercat_protocol_test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME ethercat_protocol COMMAND ethercat_protocol_test)

add_executable(ethercat_runtime_test ethercat_runtime_test.c
    ${ECAT}/ecat_output_guard.c ${ECAT}/ecat_sync.c ${ECAT}/ecat_od.c
    ${ECAT}/ecat_foe_store.c
    ${ECAT}/ecat_drive.c ${ECAT}/ecat_cia402.c ${ECAT}/ecat_pdo.c ${ECAT}/ecat_esc.c
    ${ECAT}/ecat_foc_bridge.c ${ECAT}/../foc/foc_control.c ${ECAT}/../foc/foc_position.c)
target_include_directories(ethercat_runtime_test PRIVATE ${ECAT})
target_compile_options(ethercat_runtime_test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
target_link_libraries(ethercat_runtime_test PRIVATE m Threads::Threads)
add_test(NAME ethercat_runtime COMMAND ethercat_runtime_test)
add_test(NAME ethercat_esi COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/test_generate_esi.py)

add_executable(foc_algorithm_test foc_algorithm_test.c
    ${ECAT}/../foc/foc_adc.c ${ECAT}/../foc/foc_control.c
    ${ECAT}/../foc/foc_position.c)
target_include_directories(foc_algorithm_test PRIVATE ${ECAT}/../foc)
target_compile_options(foc_algorithm_test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
target_link_libraries(foc_algorithm_test PRIVATE m)
add_test(NAME foc_algorithm COMMAND foc_algorithm_test)
set_tests_properties(foc_algorithm PROPERTIES TIMEOUT 15)

add_executable(motor_snapshot_test motor_snapshot_test.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/interfaces/ecat_motor_snapshot.c)
target_include_directories(motor_snapshot_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/interfaces)
target_compile_options(motor_snapshot_test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME motor_snapshot COMMAND motor_snapshot_test)

add_test(NAME architecture COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/test_architecture.py)
set_tests_properties(architecture PROPERTIES TIMEOUT 10)

find_package(OpenSSL REQUIRED COMPONENTS Crypto)
add_executable(ota_test ota_test.c ${ECAT}/../ota/ecat_ota.c
    ${ECAT}/../ota/ecat_ota_image.c ${ECAT}/ecat_mailbox.c ${ECAT}/ecat_od.c
    ${ECAT}/ecat_drive.c ${ECAT}/ecat_cia402.c ${ECAT}/ecat_pdo.c ${ECAT}/ecat_esc.c)
target_include_directories(ota_test PRIVATE ${ECAT} ${ECAT}/../ota)
target_compile_options(ota_test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
target_link_libraries(ota_test PRIVATE OpenSSL::Crypto)
add_test(NAME ota COMMAND ota_test)
set_tests_properties(ota PROPERTIES TIMEOUT 30)
add_test(NAME ota_package COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/test_ota_package.py $<TARGET_FILE:ota_test>
    $<TARGET_FILE:ota_persistence_test>)
set_tests_properties(ota_package PROPERTIES TIMEOUT 60)

add_executable(ota_persistence_test ota_persistence_test.c
    ${ECAT}/../ota/ecat_ota_journal.c ${ECAT}/../ota/ecat_ota_store.c ${ECAT}/../ota/ecat_ota.c)
target_include_directories(ota_persistence_test PRIVATE ${ECAT}/../ota)
target_compile_options(ota_persistence_test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
target_link_libraries(ota_persistence_test PRIVATE OpenSSL::Crypto)
add_test(NAME ota_persistence COMMAND ota_persistence_test)
set_tests_properties(ota_persistence PROPERTIES TIMEOUT 60)
