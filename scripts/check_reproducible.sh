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
    cmake --preset "$preset" -B "$work/$directory" >"$work/$directory.log" 2>&1
    cmake --build "$work/$directory" -j >>"$work/$directory.log" 2>&1
    cmake --preset "$preset" -B "$work/$directory-recovery" -DFW_RECOVERY=ON >>"$work/$directory.log" 2>&1
    cmake --build "$work/$directory-recovery" -j >>"$work/$directory.log" 2>&1
done

python3 "$root/scripts/mcu_artifacts.py" compare --left "$work/a" --right "$work/b" || status=1
python3 "$root/scripts/mcu_artifacts.py" compare --left "$work/a-recovery" --right "$work/b-recovery" || status=1

if [[ $status -eq 0 ]]; then
    rm -rf "$work"
else
    echo "builds kept in $work" >&2
fi
exit $status
