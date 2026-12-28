"""SWD through OpenOCD: reads without halting, reset, flashing.

Every call loads debug/flipperone-mcu.cfg (SDK target plus board helpers) in
one short OpenOCD process, so it fails while a debugger holds the probe.
"""

import glob
import json
import os
import shutil

from .. import constants
from ..packets import openocd_output, picobin
from ..transport import ports, process

XIP_BASE = constants.XIP_BASE
RAW_FLASH_BASE = constants.RAW_FLASH_BASE
QMI_ATRANS0 = constants.QMI_ATRANS0
TIMER0_TIMERAWL = constants.TIMER0_TIMERAWL
DHCSR = constants.DHCSR
SECTOR = constants.SECTOR
FIRST_PARTITION_OFFSET = constants.FIRST_PARTITION_OFFSET

REPO = str(constants.REPO_ROOT)
# The SDK RP2350 target plus the board helpers; see the file.
CONFIG = str(constants.REPO_ROOT / "debug" / "flipperone-mcu.cfg")


def _bundle_tool(*parts):
    """Paths of a tool in the toolchain bundle: the one set up in this shell, else this tree's .toolchain link (scripts/toolchain/fbtenv.sh)."""
    root = os.environ.get("FLIPPERONE_TOOLCHAIN_ROOT") or os.path.join(REPO, ".toolchain")
    if not os.path.isdir(root):
        return []
    path = os.path.join(root, "tools", *parts)
    return [path, path + ".exe"]


def find_openocd():
    """Return (binary, scripts dir). Needs a build with RP2350 support: the toolchain bundle's or the Pico SDK one."""
    override = os.environ.get("F1_OPENOCD")
    candidates = [override] if override else []
    candidates += _bundle_tool("openocd", "openocd")
    candidates += sorted(glob.glob(os.path.expanduser("~/.pico-sdk/openocd/*/openocd")), reverse=True)
    candidates += sorted(glob.glob(os.path.expanduser("~/.pico-sdk/openocd/*/openocd.exe")), reverse=True)
    for binary in candidates:
        scripts = os.path.join(os.path.dirname(binary), "scripts")
        if os.path.isfile(binary) and os.path.isfile(os.path.join(scripts, "target", "rp2350.cfg")):
            return binary, scripts
    system = shutil.which("openocd")
    if system:
        return system, None
    raise RuntimeError("OpenOCD not found. Source scripts/toolchain/fbtenv.sh, or set F1_OPENOCD to the binary.")


def run(commands, timeout=120):
    """Run OpenOCD commands after `init`; return the lines printed with `echo "F1> ..."`."""
    binary, scripts = find_openocd()
    body = "; ".join(commands)
    attached = ports.probes()
    select = []
    if len(attached) > 1:
        # OpenOCD's CMSIS-DAP driver selects the probe by this serial number
        select = ["-c", f"adapter serial {ports.selected_probe()['serial']}"]
    script = "; ".join(["init", body, "shutdown"])
    args = [binary] + (["-s", scripts] if scripts else []) + ["-f", "interface/cmsis-dap.cfg", *select, "-f", CONFIG, "-c", script]
    result = process.run(args, timeout=timeout)
    output = result.stdout + result.stderr
    errors = openocd_output.error_lines(output)
    if "shutdown command invoked" not in output or errors:
        hint = openocd_output.failure_hint(output)
        raise RuntimeError("OpenOCD failed." + hint + "\n" + "\n".join(errors or output.splitlines()[-8:]))
    return openocd_output.extract_marks(output)


def read_words(requests):
    """requests: list of (address, count). Returns a list of word lists, read without halting."""
    commands = [f"f1_read {address:#x} {count} {openocd_output.MARK}" for address, count in requests]
    return [[int(word, 16) for word in line.split()] for line in run(commands)]


def _fw_partitions():
    """{slot: (offset, size)} from targets/partition_table.json."""
    with open(constants.PARTITION_TABLE) as file:
        table = json.load(file)
    found, offset = {}, FIRST_PARTITION_OFFSET
    for partition in table["partitions"]:
        size = partition["size"]
        size_bytes = int(size[:-1]) * 1024 if size.endswith("K") else int(size, 0)
        name = partition["name"]
        if name.startswith("FW "):
            found[name[3:]] = (offset, size_bytes)
        offset += size_bytes
    return found


def partitions():
    """Firmware slot offsets from targets/partition_table.json: {'A': offset, 'B': offset}."""
    return {name: offset for name, (offset, _) in _fw_partitions().items()}


def partition_bounds(slot):
    """(offset, size) of a firmware slot, in flash storage coordinates."""
    return _fw_partitions()[slot.upper()]


def status():
    """Snapshot of the MCU, read without halting it."""
    slots = partitions()
    names = sorted(slots)
    requests = [(QMI_ATRANS0, 1), (TIMER0_TIMERAWL, 1), (DHCSR, 1)]
    requests += [(RAW_FLASH_BASE + slots[name], SECTOR // 4) for name in names]
    atrans, uptime, dhcsr, *headers = read_words(requests)
    active_sector = atrans[0] & 0xFFF
    active = next((name for name in names if slots[name] // SECTOR == active_sector), None)
    slot_state = {}
    for name, header in zip(names, headers):
        def read_block(offset, size, name=name):
            words = read_words([(RAW_FLASH_BASE + slots[name] + offset, (size + 3) // 4)])[0]
            return b"".join(word.to_bytes(4, "little") for word in words)

        slot_state[name] = dict(picobin.parse_slot_header(header, read_block), offset=slots[name])
    return {
        "active_slot": active,  # None: nothing booted, the core is in the bootrom
        "uptime_s": uptime[0] / 1e6,  # low 32 bits, wraps after ~71 minutes
        "halted": bool(dhcsr[0] & (1 << 17)),
        "sleeping": bool(dhcsr[0] & (1 << 18)),
        "slots": slot_state,
    }


def reset():
    run(["reset run"])


def resume():
    """Run both cores from wherever they are; f1_resume halts them first, as OpenOCD needs."""
    run(["f1_resume"])


def where():
    """{core: (pc, lr)} after a momentary halt; a halted MCU stays halted."""
    result = {}
    for line in run([f"f1_where {openocd_output.MARK}"]):
        core, *rest = line.split()
        values = [int(word, 16) for word in rest if word.startswith("0x")]
        result[int(core)] = tuple(values[:2])
    return result


def symbolize(addresses):
    """[(address, 'function at file:line')] from the ELF in build/, or '?' without toolchain or ELF."""
    names = dict(_symbolize([address for address in addresses if address >= XIP_BASE]))
    return [(address, names.get(address, "in the bootrom" if address < 0x8000 else "?")) for address in addresses]


def find_elf():
    """The newest ELF in build/ or in a preset's build/<preset>/, or None."""
    elves = glob.glob(os.path.join(REPO, "build", "*.elf")) + glob.glob(os.path.join(REPO, "build", "*", "*.elf"))
    return max(elves, key=os.path.getmtime) if elves else None


def _symbolize(addresses):
    if not addresses:
        return []
    tool = [path for path in _bundle_tool("arm-none-eabi-gcc", "bin", "arm-none-eabi-addr2line") if os.path.isfile(path)]
    tool += [shutil.which("arm-none-eabi-addr2line")] if shutil.which("arm-none-eabi-addr2line") else []
    tool += sorted(glob.glob(os.path.expanduser("~/.pico-sdk/toolchain/*/bin/arm-none-eabi-addr2line")), reverse=True)
    elf = find_elf()
    if not tool or not elf:
        return [(address, "?") for address in addresses]
    output = process.run([tool[0], "-f", "-C", "-e", elf, *(f"{address:#x}" for address in addresses)], timeout=120).stdout.splitlines()
    return [(address, f"{output[2 * i]} at {os.path.relpath(output[2 * i + 1], REPO) if output[2 * i + 1].startswith('/') else output[2 * i + 1]}") for i, address in enumerate(addresses)]


def erase_slot_header(slot):
    """Erase the first sector of a slot, which makes its image unbootable."""
    address = XIP_BASE + partitions()[slot.upper()]
    run(["reset halt", f"flash erase_address {address:#x} {SECTOR:#x}", "reset run"])
