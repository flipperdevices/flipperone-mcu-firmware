/** @file
 * Entry point of the PD service's unit suite.
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Failing assertions are logged with file and line.
 * @return true when every test passed. */
bool usb_pd_test_run(void);

#ifdef __cplusplus
}
#endif
