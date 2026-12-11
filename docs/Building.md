# Building

The commands of a first build are in the [README](../README.md#build); this page covers what they set up.

## Toolchain

Every build tool comes from one pinned release of [flipperone-mcu-toolchain](https://github.com/flipperdevices/flipperone-mcu-toolchain): Arm GCC, the Pico SDK, picotool, OpenOCD, CMake, Ninja, clangd and clang-format, and Python with the packages the generators use. [`toolchain.json`](../toolchain.json) names the release.

`fbtenv` sets it up. Source it once in every new shell:
  - `bash`, `zsh`: `source scripts/toolchain/fbtenv.sh`
  - `PowerShell`: `. .\scripts\toolchain\fbtenv.ps1`
  - `nushell`: `overlay use scripts/toolchain/fbtenv.nu`

Here's what each of the 3 scripts do:
- The first time, it downloads the archive for your machine (400–500 MB), checks its sha256 against `toolchain.json`, and unpacks it into `~/.flipper/flipperone-mcu-toolchain/<tag>/` (or `$FLIPPERONE_TOOLCHAIN_HOME/<tag>/`).
- It points the tree's `.toolchain` link at that release (a junction on Windows). Each checkout or worktree has its own link, so trees pinned to different releases work side by side. Editors and tools find the toolchain through it without fbtenv.
- Offline: download the archive yourself and point `FLIPPERONE_TOOLCHAIN_ARCHIVE` at it.

After a branch switch to another pinned release, source `fbtenv` again.

> [!WARNING]
> On Windows, `git clean -x` can follow the `.toolchain` junction and delete the release from `~/.flipper`; sourcing `fbtenv` reinstalls it. `git clean` without `-x` leaves `.toolchain` alone.

### Host requirements

Linux x86_64 and aarch64 with glibc 2.34 or newer, macOS on Apple silicon, and Windows on x64 and Arm. On Linux the toolchain needs only `libudev1`, which systemd-based distributions have, plus udev rules to use a debug probe or flash without root (see the toolchain's [README](https://github.com/flipperdevices/flipperone-mcu-toolchain#host-requirements)).

## Presets and targets

Each preset builds in its own `build/<preset>/`, so switching boards needs no rebuild:

| Preset | Builds |
| --- | --- |
| `f2-release` | f2 firmware (the default board) |
| `f2-debug` | f2 firmware, debug: `-Og`, `furi_assert` on |
| `f1-release` | f1 firmware |
| `f1-debug` | f1 firmware, debug |

`cmake --workflow --preset <name>` configures and builds in one command. CI ships the release presets for a tag and the debug ones for everything else, with the same flags. A pull request and `dev` also build the release presets and throw the output away: a release preset that stops compiling fails on the pull request that broke it, not at the next tag. Every non-fork run publishes its build to the update server: under the branch name for a branch, under the tag name for a tag, `-rcN` tags included. Without a preset, pass `-DFW_TARGET=<name>` to CMake. Boards and how to add one: [Targets.md](Targets.md).

Every build with the pinned toolchain also produces `recovery.uf2` next to it: the partition table and the same firmware in one UF2, with the try-before-you-buy bit of the image type cleared by `scripts/mcu_recovery_image.py`, so the image boots on a plain reset. It is the same tree compiled once; the bit is the only difference in the image. The UF2 also erases the header of slot B, so B cannot outrank the recovered slot A.

`build/current` links to the preset configured or built last (a junction on Windows). clangd, the VSCode configurations and `scripts/isr_ram_check.py` use it.

## Versions

The firmware's version comes from git, at build time:

- A clean tree whose HEAD carries a tag `X.Y.Z` or `X.Y.Z-rcN` is that version; with several, the highest. Major, minor and patch are 0–255 and N is 1–254, or the build fails. `0.0.x` is refused too, so a zero `major << 8 | minor` always means an untagged build.
- A tag on HEAD that starts like a version (`N.N.N`) but is neither form, such as `1.0.0-beta1` or `0.2.0-rc0`, fails the build.
- Anything else, other tags included, is `<branch>-<commit count>-g<commit>`, with `-dirty` for uncommitted changes. The branch is `unknown` on a detached HEAD, and the whole version without git. A shallow clone counts only the commits it has. CI refuses to build a tag of another shape ([Releasing.md](Releasing.md)).
- The image's picobin version item, which the bootrom compares between slots, holds `major << 8 | minor` and `patch << 8 | stage`: the stage is N for `-rcN` and `0xFF` for a release, so versions order as semver does. Untagged builds hold 0 in both, below every release: installing one over a release erases the release from the other slot once it accepts itself ([Flashing.md](Flashing.md#slots)).

`DIST_SUFFIX`, when set, replaces the version string: CI sets it to its artifact suffix, `<branch>-<DDMMYYYY>-<commit>` for a branch and the tag name for a tag. A `DIST_SUFFIX` that starts like a version must be the version of the build, a clean tree at that tag, or the build fails: a release name on an untagged image would rank below the release it claims to be. Which commits get tagged: [Releasing.md](Releasing.md).

## Reproducible builds

One commit, one identity and one toolchain release give byte-identical `.bin`, `.uf2` and `.elf` files, wherever the tree and the build directory are. The build date is the commit's own date; a dirty tree is stamped with today and is nobody's release. The identity is the commit, the branch, `VERSION`, the dirty flag and the `origin` URL: two builds of one commit checked out as different branches, in a tree with uncommitted changes, or with different `COMMIT_SHA`/`BRANCH_NAME`/`DIST_SUFFIX` overrides, differ by design. The `origin` URL loses its `.git` suffix but keeps its transport, so an SSH clone and CI's HTTPS clone still differ — rebuild a release from an HTTPS clone to match it.

The bytes do not depend on the platform either: every toolchain bundle carries the same `arm-none-eabi` libraries, and `-fno-ident` drops the compiler's ident, which names its host architecture (the `.comment` left comes from those libraries). A build on macOS, Linux or Windows matches CI's of the same identity: for a branch build, export CI's identity from its artifacts' `manifest.json`: `COMMIT_SHA` from `build.commit`, `BRANCH_NAME` from `build.branch`, `DIST_SUFFIX` from `suffix`.

`scripts/check_reproducible.sh <preset>` builds the preset twice in temporary directories and compares the results; it refuses a dirty tree, and an ELF that still names the toolchain's install directory — both of its builds share that path, so equal bytes alone would not prove the paths are gone. Tag builds do the same in CI before anything is released.

Sources are recorded as `/src`, build outputs as `/build`, the toolchain's SDK as `/sdk` and the compiler as `/toolchain`, so a debugger needs the reverse mapping: see [Debugging.md](Debugging.md#source-paths).

## Toolchain check

Configuring checks the tools against `toolchain.json`: with the toolchain, that it is the pinned release; without it, that the Pico SDK and GCC versions match. A mismatch stops the configuration with a hint. `-DFW_TOOLCHAIN_CHECK=WARN` builds anyway, `OFF` skips the check. Only the toolchain release reproduces CI's binaries exactly.

## Other setups

The [Raspberry Pi Pico extension](https://marketplace.visualstudio.com/items?itemName=raspberry-pi.raspberry-pi-pico) installs its own Pico SDK and Arm GCC, at the versions on the `sdkVersion`, `toolchainVersion` and `picotoolVersion` lines of `CMakeLists.txt`, which match `toolchain.json`. A new build directory uses them only when the pinned toolchain is neither set up with `fbtenv` nor installed; an existing one keeps the SDK it was configured with.

An installed toolchain also wins over a global `PICO_SDK_PATH`. Pass `-DPICO_SDK_PATH=<SDK>` to use another SDK.

## Updating the toolchain

- Pin a new release with `python3 scripts/toolchain/toolchain.py update --tag v<N>` (the newest without `--tag`). It reads the release's `release.json` and also rewrites the version lines at the top of `CMakeLists.txt`. Do not edit either by hand.
- A change to the build's Python packages (`assets/python/requirements.txt`) needs a toolchain release with them first; pin it in the same pull request. Otherwise the build ignores the toolchain's Python packages and installs its own from PyPI.
