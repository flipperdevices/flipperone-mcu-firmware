project("assets")

set(PYTHON_DIR    "${CMAKE_CURRENT_SOURCE_DIR}/python")
set(NANOPB_GENERATOR "${CMAKE_CURRENT_SOURCE_DIR}/../lib/nanopb/generator/nanopb_generator.py")
set(NANOPB_PROTO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/proto")
set(NANOPB_OUTPUT_DIR "${CMAKE_BINARY_DIR}/generated/proto")
# Parallel generators must not share nanopb_pb2.py: each builds its own here
set(NANOPB_PB2_DIR "${CMAKE_CURRENT_BINARY_DIR}/nanopb_pb2")
set(ASSETS_SCRIPT "${CMAKE_SOURCE_DIR}/scripts/image_convert.py")
set(IMAGES_HEADER "${CMAKE_CURRENT_BINARY_DIR}/assets.h")

# Chosen at configure, not when the build runs; -DPython3_EXECUTABLE overrides.
find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)

set(VENV_REQUIREMENTS "${PYTHON_DIR}/requirements.txt")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${VENV_REQUIREMENTS})

# The bundle's Python has the pinned packages; any other gets a venv with them.
execute_process(
    COMMAND ${Python3_EXECUTABLE} ${PYTHON_DIR}/check_requirements.py ${VENV_REQUIREMENTS}
    OUTPUT_VARIABLE PYTHON_MISSING
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE PYTHON_HAS_REQUIREMENTS
)
if(PYTHON_HAS_REQUIREMENTS EQUAL 0)
    message(STATUS "Generators run with ${Python3_EXECUTABLE}, which has the pinned packages")
    set(ASSETS_COMMAND "${Python3_EXECUTABLE}")
    set(ASSETS_DEPENDS "${VENV_REQUIREMENTS}")
else()
    message(STATUS "Generators get a venv: ${PYTHON_MISSING} in ${Python3_EXECUTABLE}")

    # In the build tree, so a clean build starts clean and the source stays untouched.
    set(VENV_DIR "${CMAKE_CURRENT_BINARY_DIR}/.venv")
    if(CMAKE_HOST_WIN32)
        set(VENV_PYTHON "${VENV_DIR}/Scripts/python.exe")
    else()
        set(VENV_PYTHON "${VENV_DIR}/bin/python")
    endif()
    set(ASSETS_COMMAND "${VENV_PYTHON}")

    # One prerequisite step, rebuilt when the requirements or the interpreter change.
    set(VENV_STAMP "${VENV_DIR}/venv.stamp")
    set(ASSETS_DEPENDS "${VENV_STAMP}")
    set(VENV_INTERPRETER "${CMAKE_CURRENT_BINARY_DIR}/venv_interpreter.txt")
    file(GENERATE OUTPUT ${VENV_INTERPRETER} CONTENT "${Python3_EXECUTABLE}\n")
    add_custom_command(
        OUTPUT  ${VENV_STAMP}
        # --clear: another interpreter's venv is not reusable; --copies: symlinks break on macOS update
        COMMAND ${Python3_EXECUTABLE} -m venv --clear --copies ${VENV_DIR}
        COMMAND ${VENV_PYTHON} -m pip install --disable-pip-version-check -r ${VENV_REQUIREMENTS}
        COMMAND ${CMAKE_COMMAND} -E touch ${VENV_STAMP}
        DEPENDS ${VENV_REQUIREMENTS} ${VENV_INTERPRETER}
        COMMENT "Preparing Python virtual environment in ${VENV_DIR}"
        VERBATIM
    )
endif()

# Nanopb .proto -> .pb.h/.pb.c
file(GLOB PROTO_SOURCES CONFIGURE_DEPENDS "${NANOPB_PROTO_DIR}/*.proto")
foreach(PROTO_FILE ${PROTO_SOURCES})
    get_filename_component(PROTO_NAME ${PROTO_FILE} NAME_WE)
    set(PB_HEADER "${NANOPB_OUTPUT_DIR}/${PROTO_NAME}.pb.h")
    set(PB_SOURCE "${NANOPB_OUTPUT_DIR}/${PROTO_NAME}.pb.c")

    add_custom_command(
        OUTPUT  ${PB_HEADER} ${PB_SOURCE}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${NANOPB_OUTPUT_DIR} ${NANOPB_PB2_DIR}
        # -q hides the warning for unmatched .options too, so that one is an error.
        COMMAND ${CMAKE_COMMAND} -E env NANOPB_PB2_TEMP_DIR=${NANOPB_PB2_DIR}
            ${ASSETS_COMMAND} ${NANOPB_GENERATOR}
            --quiet --error-on-unmatched
            -D ${NANOPB_OUTPUT_DIR}
            -I ${NANOPB_PROTO_DIR}
            ${PROTO_FILE}
        DEPENDS
            ${PROTO_FILE}
            ${NANOPB_GENERATOR}
            ${ASSETS_DEPENDS}
        COMMENT "Generating ${PROTO_NAME}.pb.h/.pb.c from proto"
    )

    list(APPEND PROTO_GENERATED_SOURCES ${PB_SOURCE})
endforeach()

file(GLOB IMAGE_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*/*.png")

foreach(IMAGE_SOURCE ${IMAGE_SOURCES})
    get_filename_component(IMAGE_NAME ${IMAGE_SOURCE} NAME_WE)
    set(ASSETS_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/${IMAGE_NAME}.c")

    add_custom_command(
        OUTPUT  ${ASSETS_SOURCE}
        COMMAND ${ASSETS_COMMAND} ${ASSETS_SCRIPT} ${IMAGE_SOURCE} ${ASSETS_SOURCE} ${IMAGE_NAME}
        DEPENDS
            ${IMAGE_SOURCE}
            ${ASSETS_SCRIPT}
            ${ASSETS_DEPENDS}
        COMMENT "Generating ${IMAGE_NAME}.c"
    )

    list(APPEND ASSETS_SOURCES ${ASSETS_SOURCE})
    list(APPEND IMAGE_NAMES    ${IMAGE_NAME})
endforeach()

set(IMAGES_HEADER_CONTENT "#pragma once\n#include <gui/image.h>\n\n")
foreach(IMAGE ${IMAGE_NAMES})
    string(APPEND IMAGES_HEADER_CONTENT "extern const Image ${IMAGE};\n")
endforeach()
file(GENERATE OUTPUT ${IMAGES_HEADER} CONTENT "${IMAGES_HEADER_CONTENT}")

add_library(assets STATIC ${ASSETS_SOURCES} ${PROTO_GENERATED_SOURCES})
target_include_directories(assets PUBLIC
    ${CMAKE_CURRENT_BINARY_DIR}
    ${NANOPB_OUTPUT_DIR}
)
# The parent as a clean path: GCC on Windows drops a '..' from the debug info, elsewhere it keeps it
cmake_path(GET CMAKE_CURRENT_SOURCE_DIR PARENT_PATH _assets_repo)
target_include_directories(assets PRIVATE
    ${_assets_repo}/applications/services
    ${_assets_repo}/lib/nanopb
)