#!/usr/bin/env python3
"""Lay out the MCU build artifacts and describe what was published.

The only owner of the published file names: a matrix job runs `pack` to move its build
outputs into its artifact and record them in a manifest, and `publish` runs `describe` to
report the names the other jobs join into URLs. The artifact name is fixed; the suffix
inside the published names identifies the revision.
"""

import argparse
import json
from pathlib import Path
import shutil

# Fixed, so jobs can address an artifact; the build's identity is in its manifest.
ARTIFACT_NAME = 'mcu-{target}-{variant}'
MANIFEST_NAME = 'manifest.json'

# Role -> (output the build produces, name it is published under).
COMPONENTS = {
    'firmware': {
        'firmware_bin': ('flipperone-mcu-firmware.bin', 'flipper-one-mcu-{target}-firmware-{suffix}.bin'),
        'firmware_uf2': ('flipperone-mcu-firmware.uf2', 'flipper-one-mcu-{target}-firmware-{suffix}.uf2'),
        'firmware_elf': ('flipperone-mcu-firmware.elf', 'flipper-one-mcu-{target}-firmware-{suffix}.elf'),
        'partition_table': ('partition_table.uf2', 'flipper-one-mcu-partition-table-{suffix}.uf2'),
    },
    'recovery': {
        'recovery_uf2': ('recovery.uf2', 'flipper-one-mcu-{target}-recovery-{suffix}.uf2'),
    },
}

# What the hardware stand needs to flash a build.
SYSTEM_COMPONENTS = ('firmware_uf2', 'partition_table')


def pack(args):
    """Move a matrix job's build outputs into its artifact and describe them."""
    if args.variant not in COMPONENTS:
        raise SystemExit(f'unknown variant {args.variant!r}, expected one of {", ".join(COMPONENTS)}')

    manifest = {'target': args.target, 'variant': args.variant, 'suffix': args.suffix, 'components': {}}
    args.out.mkdir(parents=True, exist_ok=True)

    for role, (built, published) in COMPONENTS[args.variant].items():
        source = args.build_dir / built
        if not source.is_file():
            raise SystemExit(f'{args.variant} build produced no {built} in {args.build_dir}')
        name = published.format(target=args.target, suffix=args.suffix)
        shutil.move(str(source), args.out / name)
        manifest['components'][role] = name

    (args.out / MANIFEST_NAME).write_text(json.dumps(manifest, indent=2) + '\n')
    return {'artifact_name': ARTIFACT_NAME.format(target=args.target, variant=args.variant)}


def read_manifests(artifacts_dir):
    """Map every target to the published files of all of its variants."""
    targets = {}
    for path in sorted(artifacts_dir.glob(f'*/{MANIFEST_NAME}')):
        manifest = json.loads(path.read_text())
        target = manifest['target']
        components = targets.setdefault(target, {})
        for role, name in manifest['components'].items():
            file = path.parent / name
            if not file.is_file():
                raise SystemExit(f'{path.parent.name}: manifest lists {name}, which the artifact does not contain')
            if components.get(role, file) != file:
                raise SystemExit(f'{target}: {role} is published twice under different names')
            components[role] = file
    if not targets:
        raise SystemExit(f'no {MANIFEST_NAME} under {artifacts_dir}: did the matrix jobs pack their artifacts?')
    return targets


def describe(args):
    """Turn the packed manifests into the names the other jobs consume."""
    targets = read_manifests(args.artifacts_dir)

    system = targets.get(args.system_target)
    if system is None:
        raise SystemExit(f'{args.system_target} was not built; packed: {", ".join(sorted(targets))}')
    missing = [role for role in SYSTEM_COMPONENTS if role not in system]
    if missing:
        raise SystemExit(f'{args.system_target} has no {", ".join(missing)} to test')

    # One published name for every target, so a later target's upload replaces an
    # earlier one.
    tables = {components['partition_table'].name for components in targets.values() if 'partition_table' in components}
    if len(tables) != 1:
        raise SystemExit(f'the partition table name must be the same for every target, got {sorted(tables)}')
    table_targets = sorted(target for target, components in targets.items() if 'partition_table' in components)
    if len(table_targets) > 1:
        print(f'note: {", ".join(table_targets)} publish the same partition table name, the last upload wins')

    names = {
        target: {role: file.name for role, file in sorted(components.items())} for target, components in targets.items()
    }
    # One upload per published name: the partition table is one name for every target.
    by_name = {file.name: file for components in targets.values() for file in components.values()}
    for target, components in sorted(names.items()):
        print(f'{target}: {", ".join(components)}')
    # Names, not URLs: GitHub drops a job output that contains a secret-masked value, and
    # the download host is masked.
    return {
        'files': json.dumps(names, separators=(',', ':')),
        'partition_table': tables.pop(),
        'system_firmware': names[args.system_target]['firmware_uf2'],
        # Read off the packed directory, so it cannot drift from ARTIFACT_NAME.
        'system_artifact': system['firmware_uf2'].parent.name,
        'upload_files': '\n'.join(str(file) for _, file in sorted(by_name.items())),
    }


def write_outputs(outputs, path):
    if path is None:
        for name, value in outputs.items():
            print(f'{name}={value}')
        return
    with path.open('a') as stream:
        for name, value in outputs.items():
            if '\n' not in value:
                stream.write(f'{name}={value}\n')
                continue
            delimiter = 'EOF_' + name.upper()
            stream.write(f'{name}<<{delimiter}\n{value}\n{delimiter}\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    commands = parser.add_subparsers(dest='command', required=True)

    pack_parser = commands.add_parser('pack', help="move one matrix job's build outputs into its artifact")
    pack_parser.add_argument('--variant', required=True)
    pack_parser.add_argument('--target', required=True)
    pack_parser.add_argument('--suffix', required=True)
    pack_parser.add_argument('--build-dir', type=Path, required=True)
    pack_parser.add_argument('--out', type=Path, required=True)
    pack_parser.set_defaults(handler=pack)

    describe_parser = commands.add_parser('describe', help='report the published names of every packed artifact')
    describe_parser.add_argument('--artifacts-dir', type=Path, required=True)
    describe_parser.add_argument('--system-target', required=True)
    describe_parser.set_defaults(handler=describe)

    for command in (pack_parser, describe_parser):
        command.add_argument('--github-output', type=Path, help='append the outputs here instead of stdout')

    args = parser.parse_args()
    outputs = args.handler(args)
    write_outputs(outputs, args.github_output)


if __name__ == '__main__':
    main()
