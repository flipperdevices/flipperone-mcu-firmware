#!/bin/bash
# Builds one preset twice, in two directories, and compares what comes out: the same
# tree has to give the same bytes. See docs/Building.md#reproducible-builds.
#
# Usage: check_reproducible.sh <preset>
set -euo pipefail

preset=${1:?usage: check_reproducible.sh <preset>}
root=$(git rev-parse --show-toplevel)
cd "$root"

# The tree's own identity, not whatever CI variables the shell still carries.
unset COMMIT_SHA BRANCH_NAME DIST_SUFFIX

if [[ -n $(git status --porcelain --untracked-files=no) ]]; then
    echo "check_reproducible: the tree is dirty, commit or stash the changes first" >&2
    exit 1
fi

# The toolchain's own cmake and ninja when the tree pins one.
if [[ -x .toolchain/tools/cmake/bin/cmake ]]; then
    export PATH="$root/.toolchain/tools/cmake/bin:$root/.toolchain/tools/ninja/bin:$PATH"
fi

work=$(mktemp -d)
status=0
for directory in a b; do
    if ! cmake --preset "$preset" -B "$work/$directory" >"$work/$directory.log" 2>&1 \
            || ! cmake --build "$work/$directory" -j >>"$work/$directory.log" 2>&1; then
        cat "$work/$directory.log" >&2
        status=1
        break
    fi
done

[[ $status -ne 0 ]] || python3 "$root/scripts/mcu_artifacts.py" compare --left "$work/a" --right "$work/b" || status=1

# Both builds here share one install path, so a toolchain left unmapped still gives equal
# bytes: only the path inside the ELF shows it.
toolchain=${PICO_TOOLCHAIN_PATH:-${FLIPPERONE_TOOLCHAIN_ROOT:-}}
if [[ $status -eq 0 && -n $toolchain ]] && grep -qaF "$toolchain" "$work/a/flipperone-mcu-firmware.elf"; then
    echo "check_reproducible: the ELF still names the toolchain at $toolchain" >&2
    status=1
fi

if [[ $status -eq 0 ]]; then
    rm -rf "$work"
else
    echo "builds kept in $work" >&2
fi
exit $status
