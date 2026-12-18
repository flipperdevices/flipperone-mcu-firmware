/** @file
 * Entry point of the UCSI PPM core's unit suite.
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Runs the core's unit suite. Every failing assertion is logged with file
 * and line. Must be called from a thread: the suite allocates and frees
 * UcsiPpm instances.
 * @return true when every test passed. */
bool ucsi_ppm_test_run(void);

#ifdef __cplusplus
}
#endif
