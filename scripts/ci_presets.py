#!/usr/bin/env python3
"""Print the CI build matrix: every visible configure preset in CMakePresets.json.

    python3 scripts/ci_presets.py   # [{"preset": "f2-release", "target": "f2", "variant": "firmware"}, ...]

The variant is "debug" for a Debug build, "recovery" for FW_RECOVERY=ON, else
"firmware". Fails if a board under targets/ has no firmware preset.
"""

import json
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]


def cache_variables(presets, name):
    """A preset's cache variables, with those of the presets it inherits from."""
    preset = presets[name]
    inherits = preset.get("inherits", [])
    merged = {}
    for parent in reversed([inherits] if isinstance(inherits, str) else inherits):
        merged.update(cache_variables(presets, parent))
    merged.update(preset.get("cacheVariables", {}))
    return merged


def matrix(presets_json, targets):
    presets = {p["name"]: p for p in presets_json["configurePresets"]}
    entries = []
    for name, preset in presets.items():
        if preset.get("hidden"):
            continue
        variables = cache_variables(presets, name)
        if variables.get("CMAKE_BUILD_TYPE") == "Debug":
            variant = "debug"
        elif variables.get("FW_RECOVERY") == "ON":
            variant = "recovery"
        else:
            variant = "firmware"
        entries.append({"preset": name, "target": variables.get("FW_TARGET", "f2"), "variant": variant})
    pairs = [(e["target"], e["variant"]) for e in entries]
    problems = [f"several presets build {t} {v}" for t, v in sorted(set(pairs)) if pairs.count((t, v)) > 1]
    problems += [f"targets/{t} has no firmware preset" for t in targets if (t, "firmware") not in pairs]
    if problems:
        raise ValueError("CMakePresets.json: " + "; ".join(problems))
    return entries


def main():
    targets = sorted(d.parent.name for d in (REPO / "targets").glob("*/target.cmake"))
    try:
        entries = matrix(json.loads((REPO / "CMakePresets.json").read_text()), targets)
    except ValueError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    print(json.dumps(entries))
    return 0


if __name__ == "__main__":
    sys.exit(main())
