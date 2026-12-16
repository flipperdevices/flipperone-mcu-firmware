#pragma once

#include <furi.h>

#ifdef __cplusplus
extern "C" {
#endif

int32_t cli_uart_srv(void* p);
int32_t cli_vcp_srv(void* p);

#ifdef __cplusplus
}
#endif
