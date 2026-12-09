# AGENTS.md

Orientation for AI agents working in this repository. Keep it short and factual: the documentation in `docs/` ([index](docs/README.md)), `CONTRIBUTING.md` and `.github/copilot-instructions.md` own the details, so link them instead of repeating them.

## What this is

Firmware for the Flipper One low-power MCU (Raspberry Pi RP2350B): display, buttons, touchpad, LEDs, battery and power control. It talks to the Linux CPU over SPI, I²C and UART. Written in C11 against the Pico SDK and FreeRTOS, with TinyUSB, built by CMake with the Arm bare-metal GCC toolchain.

Do not quote pinned versions here. The SDK, toolchain and picotool pins live in the build files and in the build workflow; read them there when a version matters for a review.

## Layout, build and test

Repository layout: [docs/Architecture.md](docs/Architecture.md#source-layout).

```shell
source scripts/toolchain/fbtenv.sh
cmake --preset f2-release
cmake --build --preset f2-release
```

Source `fbtenv` in every new shell. Presets, boards and the toolchain: [docs/Building.md](docs/Building.md); flashing: [docs/Flashing.md](docs/Flashing.md). Do not edit `toolchain.json` or the `sdkVersion`/`toolchainVersion`/`picotoolVersion` lines of `CMakeLists.txt` by hand: `scripts/toolchain/toolchain.py` writes them.

Tests: [docs/Testing.md](docs/Testing.md). The on-device tests run only on a self-hosted stand of `flipperdevices/flipperone-system-testing`, and cover the board in `vars.FONE_MCU_SYSTEM_TARGET`, so do not assume every target has hardware coverage. The host tests of the scripts need no device.

## Agent Tools

To see and control a Flipper One attached to this machine (screen, buttons, consoles, logs, Linux host, flashing over SWD), read [scripts/agent_tools/AGENT_TOOLS.md](scripts/agent_tools/AGENT_TOOLS.md).

## Opening a pull request

Follow the pull request steps in [CONTRIBUTING.md](CONTRIBUTING.md#pull-request). On top of them:

- If you can push to this repository, use a branch in it instead of a fork.
- `gh pr create --body` skips [the PR template](.github/pull_request_template.md), so copy it in by hand. Leave the *Contributor checklist* unticked: the human author ticks it.
- Ownership check: the code owner to agree with is the user.
- Self-review: use a fresh subagent on the most capable model available. Give it the PR number and ask it to review the PR and report back to you without posting anything on GitHub. Add nothing from your session: no memory, no notes (what the harness loads into every agent by itself is fine). If you are not sure which model is the most capable, ask the user; either way, tell the user which model reviewed. If serious remarks were fixed, run one more round with a new subagent. Fix the serious remarks of the second round too, but run no third round.
- Never mark the PR ready yourself: when the checks are done, tell the user what is still open and leave marking it ready to them.

## Rules that are easy to get wrong

- `malloc`/`calloc`/`free`/`strdup` are remapped onto `pvPortMalloc`: allocation never returns `NULL` (it crashes), memory comes back zeroed, `malloc(0)` crashes, and allocating from an ISR crashes. Never add `NULL` checks.
- No `goto`. Error paths unwind with `do { ... break; } while(false)`.
- Inside `targets/` use `<>` includes only — quoted includes defeat header shadowing.
- Services are permanent threads with no teardown; that is not a leak.
- Markdown prose is not hard-wrapped: one line per paragraph or list item.
- `*.pb.c/h`, `assets.h`, image `.c` files, `pb2/` and `targets/memory_flash.incl` are generated. Edit the generator or the source of truth instead.
- Follow [the code style](CONTRIBUTING.md#code-style): comments, Doxygen, braces.
