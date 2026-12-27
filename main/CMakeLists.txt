idf_component_register(
    SRCS
        "epass_bmc.c"
        "app_ota.c"
        "bmc_ota.c"
        "bmc_layout.c"
        "bmc_migrate.c"
        "app_ota_wire.c"
        "bmc_power.c"
        "bmc_pm.c"
        "bmc_sleep.c"
        "bmc_time.c"
        "bmc_runtime.c"
        "bmc_hci.c"
        "bmc_lifecycle.c"
        "bmc_recovery.c"
        "bmc_link.c"
        "bmc_net_http.c"
        "bmc_tcp.c"
        "bmc_pairing.c"
        "bmc_files.c"
        "bmc_file_bench.c"
        "spl_nand.c"
        "boot_logo.c"
        "bootinfo.c"
        "puff/puff.c"
        "fast_spi_slave.c"
        "bmc_debug.c"
        "bmc_pass.c"
        "ble_debug.c"
        "ble_crypto.c"
        "ble_sec.c"
        "bmc_i2c.c"
        "bq25601.c"
        "bat_adc.c"
        "bat_load.c"
        "bat_gauge.c"
    INCLUDE_DIRS "."
    REQUIRES
        app_update
        mbedtls
        bt
        esp_http_server
        esp_http_client
        esp_netif
        lwip
        esp_event
        esp_wifi
        esp_coex
        nvs_flash
        esp_timer
        esp_pm
        esp_app_format
        bootloader_support
        spi_flash
        esp_driver_uart
        esp_driver_spi
        esp_partition
        esp_driver_gpio
        esp_driver_i2c
        esp_adc
)

# ESP-IDF's legacy NimBLE VHCI callbacks are private. Install a dispatcher
# when NimBLE registers them, so ownership can change without rebuilding GATT.
target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_vhci_host_register_callback")

if(ESP_PLATFORM)
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-u epass_layout_tag")
endif()
if(EPASS_LAYOUT_MIGRATOR)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE EPASS_LAYOUT_MIGRATOR=1)
    set(table "${CMAKE_CURRENT_BINARY_DIR}/migration-table.bin")
    add_custom_command(OUTPUT "${table}"
        COMMAND "${PYTHON}" "$ENV{IDF_PATH}/components/partition_table/gen_esp32part.py"
                --offset 0x8000 --flash-size 4MB "${CMAKE_CURRENT_LIST_DIR}/../partitions.csv" "${table}"
        DEPENDS "${CMAKE_CURRENT_LIST_DIR}/../partitions.csv"
        VERBATIM)
    target_add_binary_data(${COMPONENT_LIB} "${table}" BINARY RENAME_TO migration_table)
endif()

foreach(ext html js)
    set(page "${CMAKE_CURRENT_LIST_DIR}/../web/ota.${ext}")
    set(asset "${CMAKE_CURRENT_BINARY_DIR}/ota.${ext}.gz")
    add_custom_command(OUTPUT "${asset}" DEPENDS "${page}"
        COMMAND "${PYTHON}" -c "import gzip,pathlib,sys; pathlib.Path(sys.argv[2]).write_bytes(gzip.compress(pathlib.Path(sys.argv[1]).read_bytes(),mtime=0))" "${page}" "${asset}"
        VERBATIM)
    target_add_binary_data(${COMPONENT_LIB} "${asset}" BINARY RENAME_TO ota_${ext})
endforeach()

get_filename_component(epass_packages "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
get_filename_component(package_dir_name "${epass_packages}" NAME)
if(package_dir_name STREQUAL "packages")
    get_filename_component(epass_workspace "${epass_packages}" DIRECTORY)
elseif(package_dir_name STREQUAL "worktrees" AND NOT EXISTS "${epass_packages}/buildroot-next"
       AND EXISTS "${epass_packages}/../buildroot-next")
    get_filename_component(epass_workspace "${epass_packages}" DIRECTORY)
    set(epass_packages "${epass_workspace}/packages")
else()
    set(epass_workspace "${epass_packages}")
endif()
set(epass_output "${epass_workspace}/buildroot-next/output")
set(EPASS_SRGNBOOT_IMAGE "" CACHE FILEPATH "Normal D1s srgnboot image from Buildroot")
if(NOT EPASS_SRGNBOOT_IMAGE)
    get_filename_component(EPASS_SRGNBOOT_IMAGE
        "${epass_output}/images/srgnboot.bin" ABSOLUTE)
endif()
if(NOT EXISTS "${EPASS_SRGNBOOT_IMAGE}")
    message(FATAL_ERROR "Build srgnboot first or set EPASS_SRGNBOOT_IMAGE to srgnboot.bin")
endif()
get_filename_component(images "${EPASS_SRGNBOOT_IMAGE}" DIRECTORY)
target_add_binary_data(${COMPONENT_LIB} "${images}/ch32-touch.bin" BINARY RENAME_TO fr4)
# Keep the BootInfo version aligned with the SDK's embedded assembly.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${EPASS_SRGNBOOT_IMAGE}")
file(SHA256 "${EPASS_SRGNBOOT_IMAGE}" srgn_digest)
string(SUBSTRING "${srgn_digest}" 0 16 srgn_version)
target_compile_definitions(${COMPONENT_LIB} PRIVATE EPASS_TOUCH_PAYLOAD=1 EPASS_SRGN_VERSION="${srgn_version}")
target_add_binary_data(${COMPONENT_LIB} "${EPASS_SRGNBOOT_IMAGE}" BINARY RENAME_TO falcon_spl)
file(READ "${EPASS_SRGNBOOT_IMAGE}" srgn_format OFFSET 48 LIMIT 4 HEX)
if(srgn_format STREQUAL "53433853") # SC8S
    file(READ "${EPASS_SRGNBOOT_IMAGE}" bridge_format OFFSET 64 LIMIT 4 HEX)
    if(NOT bridge_format STREQUAL "52564231") # RVB1
        message(FATAL_ERROR "SC8S srgnboot does not include a recovery bridge")
    endif()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE EPASS_UNIFIED_SPL=1)
else()
    include("${CMAKE_CURRENT_LIST_DIR}/recovery.cmake")
    target_add_binary_data(${COMPONENT_LIB} "${recovery_spl}" BINARY RENAME_TO d1s_recovery_spl)
endif()
target_compile_definitions(${COMPONENT_LIB} PRIVATE EPASS_DISPLAY_RESCUE=1)
