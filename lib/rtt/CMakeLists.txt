project("rtt")

add_library(${PROJECT_NAME} STATIC
   ${CMAKE_CURRENT_SOURCE_DIR}/segger_rtt/RTT/SEGGER_RTT.c
)

set(INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}/segger_rtt/RTT
    ${CMAKE_CURRENT_SOURCE_DIR}/segger_rtt/Config
)

target_include_directories(${PROJECT_NAME} PUBLIC ${INCLUDES})

# Links no pico-sdk library, so the SDK's section flags do not reach it
target_compile_options(${PROJECT_NAME} PRIVATE -ffunction-sections -fdata-sections)
