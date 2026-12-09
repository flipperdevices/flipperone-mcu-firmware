/**
 * @file supplemental_stdio_wrap.h
 * @brief Additional wrappers for standard input-output functions
 * 
 * Wrappers for other such functions are already provided by the Pico SDK.
 * `fflush` is not wrapped for some reason, so we do it ourselves.
 */

#pragma once

#include <stdio.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The linker intercepts all calls to `fflush` and calls `__wrap_fflush`
 * instead.
 */
int __wrap_fflush(FILE* stream);

#ifdef __cplusplus
}
#endif
