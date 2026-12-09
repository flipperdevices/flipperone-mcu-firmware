#include "supplemental_stdio_wrap.h"
#include <furi.h>

int __wrap_fflush(FILE* stream) {
    if(stream == stdout) furi_thread_stdout_flush();
    return 0;
}
