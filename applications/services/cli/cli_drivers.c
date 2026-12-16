#include "cli_drivers.h"

#include <cli_uart.h>
#include <cli_vcp.h>

int32_t cli_uart_srv(void* p) {
    UNUSED(p);
    cli_uart_run(FuriHalSerialIdUart1, 1500000ul);
}

int32_t cli_vcp_srv(void* p) {
    UNUSED(p);
    cli_vcp_run(0);
}
