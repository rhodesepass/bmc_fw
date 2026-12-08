set(EPASS_UOPBRIDGE_IMAGE "" CACHE FILEPATH "Recovery image from the Buildroot uopbridge package")
if(EPASS_UOPBRIDGE_IMAGE)
    if(NOT EXISTS "${EPASS_UOPBRIDGE_IMAGE}")
        message(FATAL_ERROR "Missing uopbridge image: ${EPASS_UOPBRIDGE_IMAGE}")
    endif()
    set(recovery_spl "${EPASS_UOPBRIDGE_IMAGE}")
    return()
endif()

set(EPASS_UOPBRIDGE_SOURCE "" CACHE PATH "Buildroot uopbridge source directory")
set(EPASS_D1S_CROSS_COMPILE "" CACHE STRING "D1s cross compiler prefix")
get_filename_component(epass_workspace "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
if(EPASS_UOPBRIDGE_SOURCE)
    set(uopbridge_source "${EPASS_UOPBRIDGE_SOURCE}")
else()
    set(uopbridge_source "${epass_workspace}/buildroot-next/package/uopbridge/src")
endif()
if(NOT EXISTS "${uopbridge_source}/recovery/make_image.py")
    message(FATAL_ERROR "uopbridge recovery sources missing at ${uopbridge_source}. Set EPASS_UOPBRIDGE_SOURCE or provide EPASS_UOPBRIDGE_IMAGE.")
endif()

set(d1s_cross "${EPASS_D1S_CROSS_COMPILE}")
if(NOT d1s_cross)
    set(workspace_cross "${epass_workspace}/buildroot-next/output/host/bin/riscv64-linux-")
    if(EXISTS "${workspace_cross}gcc")
        set(d1s_cross "${workspace_cross}")
    else()
        find_program(d1s_gcc NAMES riscv64-linux-gnu-gcc riscv64-unknown-elf-gcc riscv64-linux-gcc REQUIRED)
        string(REGEX REPLACE "gcc$" "" d1s_cross "${d1s_gcc}")
    endif()
endif()
find_program(uopbridge_make NAMES gmake make REQUIRED)
idf_build_get_property(recovery_python PYTHON)
set(uopbridge_inputs Makefile start.S main.c platform.h usb.c usb.h debug.c debug.h swio.c swio.h link.ld)
list(TRANSFORM uopbridge_inputs PREPEND "${uopbridge_source}/")
file(GLOB recovery_inputs LIST_DIRECTORIES FALSE CONFIGURE_DEPENDS "${uopbridge_source}/recovery/*")
string(SHA256 recovery_key "${uopbridge_source}|${d1s_cross}")
string(SUBSTRING "${recovery_key}" 0 12 recovery_key)
set(recovery_build "${CMAKE_CURRENT_BINARY_DIR}/uopbridge-${recovery_key}")
set(recovery_spl "${recovery_build}/d1s-recovery-spl.bin")
add_custom_command(
    OUTPUT "${recovery_spl}"
    COMMAND "${uopbridge_make}" -C "${uopbridge_source}"
        "CROSS_COMPILE=${d1s_cross}" "PYTHON=${recovery_python}"
        "RECOVERY_OUT=${recovery_build}" recovery
    DEPENDS ${uopbridge_inputs} ${recovery_inputs}
    COMMENT "Building D1s recovery image from uopbridge"
    VERBATIM)
