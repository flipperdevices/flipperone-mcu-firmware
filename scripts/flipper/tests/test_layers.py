"""Architecture test for the flipper package: packets -> stdlib only, transport
may use packets, logic may use both; nothing in it imports the scripts built on it
(agent_tools and the others). Run with pytest.
"""

import ast
import os
import sys
from pathlib import Path

PACKAGE = Path(__file__).resolve().parents[1]

ALLOWED = {
    "packets": {"constants", "errors", "packets"},
    "transport": {"constants", "errors", "transport"},
    "logic": {"constants", "errors", "packets", "transport", "logic"},
}


def imported_modules(path):
    """Internal flipper modules (dotted, relative to the package) imported by a file."""
    tree = ast.parse(path.read_text(), filename=str(path))
    package_parts = list(path.relative_to(PACKAGE).parts[:-1])
    found = set()

    def resolve(module, level):
        if level == 0:
            parts = (module or "").split(".")
            if parts[0] == "agent_tools":
                return "agent_tools"
            return ".".join(parts[1:]) if parts[0] == "flipper" else None
        base = package_parts
        for _ in range(level - 1):
            base = base[:-1]
        return base, module

    for node in ast.walk(tree):
        if isinstance(node, ast.ImportFrom):
            target = resolve(node.module, node.level or 0)
            if target is None:
                continue
            if isinstance(target, tuple):
                base, module = target
                if module:
                    found.add(".".join([*base, *module.split(".")]) if base else module)
                else:
                    for alias in node.names:
                        found.add(".".join([*base, alias.name]) if base else alias.name)
            elif target:
                found.add(target)
        elif isinstance(node, ast.Import):
            for alias in node.names:
                if alias.name.split(".")[0] == "agent_tools":
                    found.add("agent_tools")
                elif alias.name.startswith("flipper."):
                    found.add(alias.name[len("flipper.") :])
    return found


def test_layer_direction():
    violations = []
    for path in PACKAGE.rglob("*.py"):
        parts = path.relative_to(PACKAGE).parts
        if parts[0] in {"tests", "__pycache__"} or len(parts) == 1:
            continue  # tests and package-root modules (constants, errors, app)
        layer = parts[0]
        if layer not in ALLOWED:
            violations.append(f"{path.relative_to(PACKAGE)}: unknown layer '{layer}'")
            continue
        for imported in imported_modules(path):
            top = imported.split(".")[0]
            if top not in ALLOWED[layer]:
                violations.append(f"{path.relative_to(PACKAGE)}: {layer} may not import {imported}")
    assert not violations, "\n".join(violations)


def test_package_imports():
    import flipper.logic.console  # noqa: F401
    import flipper.logic.device  # noqa: F401
    import flipper.logic.flash  # noqa: F401
    import flipper.logic.linux  # noqa: F401
    import flipper.logic.rpc  # noqa: F401
    import flipper.logic.swd  # noqa: F401
    import flipper.packets.picobin  # noqa: F401
    import flipper.packets.rpc  # noqa: F401
    import flipper.packets.uf2  # noqa: F401
    import flipper.transport.ports  # noqa: F401


if __name__ == "__main__":
    sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
    test_layer_direction()
    test_package_imports()
    print("layer checks passed")
