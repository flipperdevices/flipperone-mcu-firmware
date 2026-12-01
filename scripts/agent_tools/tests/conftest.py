"""Make the scripts/ directory importable so tests can import `flipperone` and `agent_tools`."""

import sys
from pathlib import Path

SCRIPTS = Path(__file__).resolve().parents[2]
if str(SCRIPTS) not in sys.path:
    sys.path.insert(0, str(SCRIPTS))
