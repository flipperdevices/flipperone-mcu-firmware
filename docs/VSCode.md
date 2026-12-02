# VSCode

## Setup

1. Set up the toolchain once with `fbtenv` ([Building.md](Building.md#toolchain)).
2. Copy the contents of `vscode_template/` to `.vscode/`, and copy them again when the template changes. The same files work on Linux, macOS and Windows.
3. Install the recommended extensions: CMake Tools, clangd, Cortex-Debug.
4. Pick a preset in the CMake Tools panel.

VSCode finds the toolchain through the tree's `.toolchain` link, with no fbtenv environment. After switching to a branch that pins another toolchain release, run `fbtenv` again. On Windows the tasks name the `.exe` tools, and `fbtenv.ps1` adds an extensionless `clangd` link for the clangd extension.

## Code navigation and formatting

The toolchain's clangd reads the compile commands in `build/current`, as `.clangd` sets, so configure a preset first. `.clangd` also matches clang's parsing to Arm GCC (enum sizes, 32-bit integer types). On save, clangd formats the changed lines of C and C++ files with `.clang-format`.

## Build, flash and debug

Ctrl+Shift+B (Cmd+Shift+B on macOS) lists the tasks:

| Task | Does |
| --- | --- |
| **Build** | Builds the preset selected in CMake Tools |
| **Build f2**, **Build f2 recovery**, **Build f2 debug**, **Build f1**, **Build f1 recovery**, **Build f1 debug** | Configures and builds that preset |
| **Flash** | Builds, then flashes `build/current` over SWD with `scripts/flash.py` ([Flashing.md](Flashing.md#over-swd)) |
| **Flash over USB (BOOTSEL)**, **Write partition table over USB (BOOTSEL)** | Build, then load into an MCU already in BOOTSEL mode with picotool |

The debug configurations:

| Configuration | Does |
| --- | --- |
| **Debug**, **Debug (FreeRTOS)** | Build, flash slot A over SWD, stop at `main` |
| **Debug Attach**, **Debug Attach (FreeRTOS)** | Attach to the running firmware, no build |

The FreeRTOS variants also list the FreeRTOS tasks as threads. Debugging details and the debugger outside VSCode: [Debugging.md](Debugging.md).

## Multi-root workspaces

VSCode ignores `clangd.path` and `clangd.arguments` in a folder's `.vscode/settings.json`: there is one clangd per window. Put both in the `.code-workspace` file, and list this folder first, because the clangd extension expands `${workspaceFolder}` to the first folder:

```jsonc
{
    "folders": [
        { "path": "flipperone-mcu-firmware" },  // first
        { "path": "some-other-project" }
    ],
    "settings": {
        "clangd.path": "${workspaceFolder}/.toolchain/tools/clangd/bin/clangd",
        "clangd.arguments": ["--query-driver=**/arm-none-eabi-*,**/ARM-NO~*/bin/*", "--header-insertion=never"]
    }
}
```

The rest of the template's settings work per folder and stay in `.vscode/settings.json`.
