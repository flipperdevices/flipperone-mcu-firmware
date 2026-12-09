#pragma once

#include <cli_shell.h>

/**
 * @brief Setup function for the default main (top-level) shell
 */
void* cli_main_setup(CliShell* shell, void* initial_context);

#define CLI_MAIN_PROMPT "control"
