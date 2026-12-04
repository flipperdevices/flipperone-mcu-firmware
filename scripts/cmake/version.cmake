# Identity metadata (version.inc.h) for lib/corelibs' version.c, regenerated on every
# build: corelibs' own configure-time version goes stale. version_inc.cmake only rewrites
# the header when the content changes, so version.c recompiles exactly when it does.
#
# Expects ${PROJECT_NAME}, FIRMWARE_TARGET and FIRMWARE_ORIGIN to be defined.

include_guard(GLOBAL)

set(VERSION_INC_DIR "${CMAKE_BINARY_DIR}/generated/version")
set(VERSION_INC_H "${VERSION_INC_DIR}/version.inc.h")
set(VERSION_INC_JSON "${VERSION_INC_DIR}/version.json")

# No OUTPUT: always runs, the generator writes only on a change.
add_custom_target(version_inc
    COMMAND "${CMAKE_COMMAND}"
        "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}"
        "-DOUTPUT=${VERSION_INC_H}"
        "-DIDENTITY=${VERSION_INC_JSON}"
        "-DCONFIG=${CMAKE_BUILD_TYPE}"
        "-DFIRMWARE_TARGET=${FIRMWARE_TARGET}"
        "-DFIRMWARE_ORIGIN=${FIRMWARE_ORIGIN}"
        -P "${CMAKE_CURRENT_LIST_DIR}/version_inc.cmake"
    BYPRODUCTS "${VERSION_INC_H}" "${VERSION_INC_JSON}"
    COMMENT "Updating version.inc.h"
    VERBATIM
)
add_dependencies(${PROJECT_NAME} version_inc)

# Generated first, and only version.c includes the directory.
set(_version_c "${CMAKE_SOURCE_DIR}/lib/corelibs/lib/version/version.c")
set_source_files_properties("${_version_c}" PROPERTIES
    INCLUDE_DIRECTORIES "${VERSION_INC_DIR}"
    OBJECT_DEPENDS "${VERSION_INC_H}"
)
