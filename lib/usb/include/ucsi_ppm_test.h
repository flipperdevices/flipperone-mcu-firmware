/** @file
 * Entry point of the UCSI PPM core's unit suite.
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Call from a thread: the suite allocates UcsiPpm instances. Failing
 * assertions are logged with file and line.
 * @return true when every test passed. */
bool ucsi_ppm_test_run(void);

#ifdef __cplusplus
}
#endif
