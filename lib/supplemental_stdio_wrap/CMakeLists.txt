project(supplemental_stdio_wrap)

add_library(${PROJECT_NAME} INTERFACE)

set(INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}
)

file(GLOB PRINT_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/*.c"
)

target_sources(${PROJECT_NAME} INTERFACE ${PRINT_SOURCES})
target_include_directories(${PROJECT_NAME} INTERFACE ${INCLUDES})

target_link_options(${PROJECT_NAME} INTERFACE "-Wl,--wrap,fflush")
