# Identity metadata (version.inc.h) for lib/corelibs' version.c and the image version
# (version.image.h) for the SDK's crt0 and binary info, regenerated on every build:
# anything set at configure time goes stale. version_inc.cmake only rewrites a header
# when its content changes, so its users recompile exactly when it does.
#
# Expects ${PROJECT_NAME}, FIRMWARE_TARGET and FIRMWARE_ORIGIN to be defined.

include_guard(GLOBAL)

set(VERSION_INC_DIR "${CMAKE_BINARY_DIR}/generated/version")
set(VERSION_INC_H "${VERSION_INC_DIR}/version.inc.h")
set(VERSION_IMAGE_H "${VERSION_INC_DIR}/version.image.h")
set(VERSION_INC_JSON "${VERSION_INC_DIR}/version.json")

# No OUTPUT: always runs, the generator writes only on a change.
add_custom_target(version_inc
    COMMAND "${CMAKE_COMMAND}"
        "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}"
        "-DOUTPUT=${VERSION_INC_H}"
        "-DIMAGE_OUTPUT=${VERSION_IMAGE_H}"
        "-DIDENTITY=${VERSION_INC_JSON}"
        "-DCONFIG=${CMAKE_BUILD_TYPE}"
        "-DFIRMWARE_TARGET=${FIRMWARE_TARGET}"
        "-DFIRMWARE_ORIGIN=${FIRMWARE_ORIGIN}"
        -P "${CMAKE_CURRENT_LIST_DIR}/version_inc.cmake"
    BYPRODUCTS "${VERSION_INC_H}" "${VERSION_IMAGE_H}" "${VERSION_INC_JSON}"
    COMMENT "Updating the version headers"
    VERBATIM
)
add_dependencies(${PROJECT_NAME} version_inc)

# Generated first, and only version.c includes the directory.
set(_version_c "${CMAKE_SOURCE_DIR}/lib/corelibs/lib/version/version.c")
set_source_files_properties("${_version_c}" PROPERTIES
    INCLUDE_DIRECTORIES "${VERSION_INC_DIR}"
    OBJECT_DEPENDS "${VERSION_INC_H}"
)

# The SDK takes these from configure-time definitions; force-include them instead.
get_target_property(_crt0_sources pico_crt0 INTERFACE_SOURCES)
list(FILTER _crt0_sources INCLUDE REGEX "/crt0\\.S$")
get_target_property(_binary_info_sources pico_standard_binary_info INTERFACE_SOURCES)
list(FILTER _binary_info_sources INCLUDE REGEX "/standard_binary_info\\.c$")
if(NOT _crt0_sources OR NOT _binary_info_sources)
    message(FATAL_ERROR "version.cmake: crt0.S or standard_binary_info.c not found in the SDK")
endif()
set_source_files_properties(${_crt0_sources} ${_binary_info_sources} PROPERTIES
    COMPILE_OPTIONS "-include;${VERSION_IMAGE_H}"
    OBJECT_DEPENDS "${VERSION_IMAGE_H}"
)
