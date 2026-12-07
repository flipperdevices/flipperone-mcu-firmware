#!/usr/bin/env python3
"""Print the CI build matrix: every visible configure preset in CMakePresets.json.

    python3 scripts/ci_presets.py --build-type debug
    # [{"preset": "f2-debug", "target": "f2", "build_type": "debug"}, ...]

The build type is "debug" for a Debug preset and "release" for the rest: CI ships the
release presets for a tag and the debug ones otherwise. Fails if a board under targets/
lacks either.
"""

import argparse
import json
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
BUILD_TYPES = ("release", "debug")


def cache_variables(presets, name):
    """A preset's cache variables, with those of the presets it inherits from."""
    preset = presets[name]
    inherits = preset.get("inherits", [])
    merged = {}
    for parent in reversed([inherits] if isinstance(inherits, str) else inherits):
        merged.update(cache_variables(presets, parent))
    merged.update(preset.get("cacheVariables", {}))
    return merged


def matrix(presets_json, targets, build_types=BUILD_TYPES):
    presets = {p["name"]: p for p in presets_json["configurePresets"]}
    entries = []
    for name, preset in presets.items():
        if preset.get("hidden"):
            continue
        variables = cache_variables(presets, name)
        kind = "debug" if variables.get("CMAKE_BUILD_TYPE") == "Debug" else "release"
        entries.append({"preset": name, "target": variables.get("FW_TARGET", "f2"), "build_type": kind})
    pairs = [(e["target"], e["build_type"]) for e in entries]
    problems = [f"several presets build {t} {b}" for t, b in sorted(set(pairs)) if pairs.count((t, b)) > 1]
    problems += [f"targets/{t} has no {b} preset" for t in targets for b in BUILD_TYPES if (t, b) not in pairs]
    if problems:
        raise ValueError("CMakePresets.json: " + "; ".join(problems))
    return [entry for entry in entries if entry["build_type"] in build_types]


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--build-type", choices=BUILD_TYPES, nargs="+",
                        help="only the presets of these types")
    args = parser.parse_args()
    targets = sorted(d.parent.name for d in (REPO / "targets").glob("*/target.cmake"))
    try:
        entries = matrix(json.loads((REPO / "CMakePresets.json").read_text()), targets,
                         args.build_type or BUILD_TYPES)
    except ValueError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    print(json.dumps(entries))
    return 0


if __name__ == "__main__":
    sys.exit(main())
