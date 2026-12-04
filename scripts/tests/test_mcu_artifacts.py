"""Tests for scripts/mcu_artifacts.py: the published artifact layout."""

import argparse
import json
from pathlib import Path

import pytest

import mcu_artifacts

SUFFIX = 'feat_branch-01122026-abc12345'
IDENTITY = {'commit': 'abc12345', 'branch': 'feat/branch', 'version': SUFFIX, 'dirty': False, 'date': '2026-12-04'}

BUILD_OUTPUTS = {
    'firmware': ('flipperone-mcu-firmware.bin', 'flipperone-mcu-firmware.uf2', 'flipperone-mcu-firmware.elf', 'partition_table.uf2'),
    'recovery': ('recovery.uf2',),
}


def fake_build(directory, variant, identity=IDENTITY):
    directory.mkdir(parents=True, exist_ok=True)
    for name in BUILD_OUTPUTS[variant]:
        (directory / name).write_bytes(name.encode())
    if identity is not None:
        metadata = directory / 'generated' / 'version' / 'version.json'
        metadata.parent.mkdir(parents=True, exist_ok=True)
        metadata.write_text(json.dumps(identity))
    return directory


def pack_arguments(build_dir, out, variant='firmware', target='f2'):
    return argparse.Namespace(variant=variant, target=target, suffix=SUFFIX, build_dir=build_dir, out=out)


def describe_arguments(artifacts_dir, system_target='f2'):
    return argparse.Namespace(artifacts_dir=artifacts_dir, system_target=system_target)


def release_arguments(artifacts_dir):
    return argparse.Namespace(artifacts_dir=artifacts_dir)


def compare_arguments(left, right):
    return argparse.Namespace(left=left, right=right)


def packed(tmp_path, target, variant):
    """Pack one variant of one target the way a matrix job does."""
    build_dir = fake_build(tmp_path / f'build-{target}-{variant}', variant)
    out = tmp_path / 'artifacts' / f'mcu-{target}-{variant}'
    mcu_artifacts.pack(pack_arguments(build_dir, out, variant=variant, target=target))
    return out


def test_pack_moves_outputs_under_the_published_names(tmp_path):
    out = packed(tmp_path, 'f2', 'firmware')

    assert sorted(path.name for path in out.iterdir()) == [
        'flipper-one-mcu-f2-firmware-{}.bin'.format(SUFFIX),
        'flipper-one-mcu-f2-firmware-{}.elf'.format(SUFFIX),
        'flipper-one-mcu-f2-firmware-{}.uf2'.format(SUFFIX),
        'flipper-one-mcu-partition-table-{}.uf2'.format(SUFFIX),
        'manifest.json',
    ]


def test_pack_names_the_artifact_after_target_and_variant(tmp_path):
    build_dir = fake_build(tmp_path / 'build', 'recovery')

    outputs = mcu_artifacts.pack(pack_arguments(build_dir, tmp_path / 'artifacts' / 'mcu-f2-recovery', variant='recovery'))

    assert outputs == {'artifact_name': 'mcu-f2-recovery'}


def test_pack_records_the_manifest(tmp_path):
    out = packed(tmp_path, 'f2', 'firmware')

    manifest = json.loads((out / 'manifest.json').read_text())

    assert manifest['schema'] == 2
    assert manifest['target'] == 'f2'
    assert manifest['variant'] == 'firmware'
    assert manifest['suffix'] == SUFFIX
    assert manifest['build'] == IDENTITY
    assert manifest['release'] == ['firmware_uf2', 'firmware_elf', 'partition_table']
    assert manifest['components']['partition_table'] == f'flipper-one-mcu-partition-table-{SUFFIX}.uf2'
    assert manifest['components']['firmware_uf2'] == f'flipper-one-mcu-f2-firmware-{SUFFIX}.uf2'


def test_pack_records_the_recovery_release_file(tmp_path):
    out = packed(tmp_path, 'f2', 'recovery')

    assert json.loads((out / 'manifest.json').read_text())['release'] == ['recovery_uf2']


def test_pack_needs_the_build_identity(tmp_path):
    build_dir = fake_build(tmp_path / 'build', 'firmware', identity=None)

    with pytest.raises(SystemExit, match='has no generated/version/version.json'):
        mcu_artifacts.pack(pack_arguments(build_dir, tmp_path / 'artifacts' / 'mcu-f2-firmware'))


def test_pack_needs_every_identity_field(tmp_path):
    build_dir = fake_build(tmp_path / 'build', 'firmware', identity={'commit': 'abc12345', 'dirty': False})

    with pytest.raises(SystemExit, match='states no branch, version, date'):
        mcu_artifacts.pack(pack_arguments(build_dir, tmp_path / 'artifacts' / 'mcu-f2-firmware'))


@pytest.mark.parametrize('field,value,match', [
    ('commit', 7, "states 7 as the commit"),
    ('commit', 'abc', "states 'abc' as the commit"),
    ('dirty', 'false', "states 'false' as the dirty flag"),
])
def test_pack_needs_a_well_formed_identity(tmp_path, field, value, match):
    build_dir = fake_build(tmp_path / 'build', 'firmware', identity={**IDENTITY, field: value})

    with pytest.raises(SystemExit, match=match):
        mcu_artifacts.pack(pack_arguments(build_dir, tmp_path / 'artifacts' / 'mcu-f2-firmware'))


def test_pack_rejects_an_identity_that_is_not_json(tmp_path):
    build_dir = fake_build(tmp_path / 'build', 'firmware')
    (build_dir / 'generated' / 'version' / 'version.json').write_text('commit: abc12345')

    with pytest.raises(SystemExit, match='is not valid JSON'):
        mcu_artifacts.pack(pack_arguments(build_dir, tmp_path / 'artifacts' / 'mcu-f2-firmware'))


def test_pack_fails_loudly_when_the_build_output_is_missing(tmp_path):
    build_dir = fake_build(tmp_path / 'build', 'firmware')
    (build_dir / 'partition_table.uf2').unlink()

    with pytest.raises(SystemExit, match='produced no partition_table.uf2'):
        mcu_artifacts.pack(pack_arguments(build_dir, tmp_path / 'artifacts' / 'mcu-f2-firmware'))


def test_pack_rejects_an_unknown_variant(tmp_path):
    with pytest.raises(SystemExit, match='unknown variant'):
        mcu_artifacts.pack(pack_arguments(tmp_path, tmp_path / 'artifacts' / 'x', variant='debug'))


def test_describe_reports_the_system_build_names(tmp_path):
    packed(tmp_path, 'f2', 'firmware')
    packed(tmp_path, 'f2', 'recovery')
    packed(tmp_path, 'f1', 'firmware')

    outputs = mcu_artifacts.describe(describe_arguments(tmp_path / 'artifacts'))

    assert set(outputs) == {'files', 'partition_table', 'system_artifact', 'system_firmware', 'upload_files'}
    assert outputs['system_firmware'] == f'flipper-one-mcu-f2-firmware-{SUFFIX}.uf2'
    assert outputs['system_artifact'] == 'mcu-f2-firmware'
    # GitHub drops a job output that contains a secret-masked value, so no URL may cross.
    assert 'http' not in json.dumps(outputs)


def test_describe_uploads_a_shared_partition_table_once(tmp_path):
    packed(tmp_path, 'f2', 'firmware')
    packed(tmp_path, 'f1', 'firmware')

    outputs = mcu_artifacts.describe(describe_arguments(tmp_path / 'artifacts'))

    uploaded = [Path(path).name for path in outputs['upload_files'].splitlines()]
    assert len(uploaded) == len(set(uploaded)) == 7


def test_describe_merges_the_variants_of_one_target(tmp_path):
    packed(tmp_path, 'f2', 'firmware')
    packed(tmp_path, 'f2', 'recovery')

    files = json.loads(mcu_artifacts.describe(describe_arguments(tmp_path / 'artifacts'))['files'])

    assert set(files['f2']) == {'firmware_bin', 'firmware_elf', 'firmware_uf2', 'partition_table', 'recovery_uf2'}
    assert files['f2']['recovery_uf2'] == f'flipper-one-mcu-f2-recovery-{SUFFIX}.uf2'


def test_describe_rejects_artifacts_of_different_commits(tmp_path):
    packed(tmp_path, 'f2', 'firmware')
    build_dir = fake_build(tmp_path / 'build-stale', 'firmware', identity={**IDENTITY, 'commit': 'def67890'})
    mcu_artifacts.pack(pack_arguments(build_dir, tmp_path / 'artifacts' / 'mcu-f1-firmware', target='f1'))

    with pytest.raises(SystemExit, match='disagree on the commit: mcu-f1-firmware def67890, mcu-f2-firmware abc12345'):
        mcu_artifacts.describe(describe_arguments(tmp_path / 'artifacts'))


@pytest.mark.parametrize('manifest,match', [
    ({'target': 'f2', 'variant': 'firmware', 'suffix': SUFFIX, 'build': IDENTITY, 'components': {}},
     'manifest is not schema 2'),
    ({'schema': 2, 'target': 'f2', 'variant': 'firmware', 'suffix': SUFFIX, 'components': {}},
     'manifest is not schema 2'),
    ({'schema': 2, 'target': 'f2', 'variant': 'firmware', 'suffix': SUFFIX, 'build': [], 'components': {}},
     'manifest is not schema 2'),
    ([], 'manifest is not schema 2'),
    ({'schema': 2, 'target': 'f2', 'variant': 'firmware', 'suffix': SUFFIX, 'build': {}, 'components': {}},
     'manifest states no commit'),
])
def test_describe_rejects_a_manifest_without_a_usable_identity(tmp_path, manifest, match):
    packed(tmp_path, 'f2', 'firmware')
    (tmp_path / 'artifacts' / 'mcu-f2-firmware' / 'manifest.json').write_text(json.dumps(manifest))

    with pytest.raises(SystemExit, match=match):
        mcu_artifacts.describe(describe_arguments(tmp_path / 'artifacts'))


def test_describe_needs_the_system_target_to_be_packed(tmp_path):
    packed(tmp_path, 'f1', 'firmware')

    with pytest.raises(SystemExit, match='f2 was not built'):
        mcu_artifacts.describe(describe_arguments(tmp_path / 'artifacts'))


def test_describe_fails_when_an_artifact_lost_a_file(tmp_path):
    out = packed(tmp_path, 'f2', 'firmware')
    (out / f'flipper-one-mcu-f2-firmware-{SUFFIX}.uf2').unlink()

    with pytest.raises(SystemExit, match='which the artifact does not contain'):
        mcu_artifacts.describe(describe_arguments(tmp_path / 'artifacts'))


def test_describe_fails_when_no_manifest_was_packed(tmp_path):
    (tmp_path / 'artifacts' / 'mcu-f2-firmware').mkdir(parents=True)

    with pytest.raises(SystemExit, match='no manifest.json under'):
        mcu_artifacts.describe(describe_arguments(tmp_path / 'artifacts'))


def test_describe_keeps_one_partition_table_name(tmp_path):
    packed(tmp_path, 'f2', 'firmware')
    packed(tmp_path, 'f1', 'firmware')

    outputs = mcu_artifacts.describe(describe_arguments(tmp_path / 'artifacts'))

    assert outputs['partition_table'] == f'flipper-one-mcu-partition-table-{SUFFIX}.uf2'


def test_describe_reports_the_files_to_upload(tmp_path):
    packed(tmp_path, 'f2', 'firmware')
    packed(tmp_path, 'f2', 'recovery')

    files = mcu_artifacts.describe(describe_arguments(tmp_path / 'artifacts'))['upload_files'].splitlines()

    assert sorted(Path(file).name for file in files) == [
        f'flipper-one-mcu-f2-firmware-{SUFFIX}.bin',
        f'flipper-one-mcu-f2-firmware-{SUFFIX}.elf',
        f'flipper-one-mcu-f2-firmware-{SUFFIX}.uf2',
        f'flipper-one-mcu-f2-recovery-{SUFFIX}.uf2',
        f'flipper-one-mcu-partition-table-{SUFFIX}.uf2',
    ]
    assert all(str(tmp_path / 'artifacts') in file for file in files)


def test_write_outputs_writes_a_delimited_block_for_multiline_values(tmp_path):
    path = tmp_path / 'output'

    mcu_artifacts.write_outputs({'upload_files': 'a\nb'}, path)

    assert path.read_text() == 'upload_files<<EOF_UPLOAD_FILES\na\nb\nEOF_UPLOAD_FILES\n'


def test_write_outputs_appends_github_output_lines(tmp_path):
    path = tmp_path / 'output'
    path.write_text('previous=value\n')

    mcu_artifacts.write_outputs({'artifact_name': 'mcu-f2-firmware', 'system_firmware': 'f2.uf2'}, path)

    assert path.read_text() == 'previous=value\nartifact_name=mcu-f2-firmware\nsystem_firmware=f2.uf2\n'


def test_release_lists_every_release_file_once(tmp_path):
    packed(tmp_path, 'f2', 'firmware')
    packed(tmp_path, 'f2', 'recovery')
    packed(tmp_path, 'f1', 'firmware')

    outputs = mcu_artifacts.release(release_arguments(tmp_path / 'artifacts'))

    released = sorted(Path(path).name for path in outputs['files'].splitlines())
    assert released == [
        f'flipper-one-mcu-f1-firmware-{SUFFIX}.elf',
        f'flipper-one-mcu-f1-firmware-{SUFFIX}.uf2',
        f'flipper-one-mcu-f2-firmware-{SUFFIX}.elf',
        f'flipper-one-mcu-f2-firmware-{SUFFIX}.uf2',
        f'flipper-one-mcu-f2-recovery-{SUFFIX}.uf2',
        f'flipper-one-mcu-partition-table-{SUFFIX}.uf2',
    ]


def test_release_refuses_an_incomplete_set(tmp_path):
    packed(tmp_path, 'f2', 'firmware')

    with pytest.raises(SystemExit, match='carry no recovery_uf2'):
        mcu_artifacts.release(release_arguments(tmp_path / 'artifacts'))


def test_compare_passes_on_two_identical_builds(tmp_path):
    left = fake_build(tmp_path / 'left', 'firmware')
    right = fake_build(tmp_path / 'right', 'firmware')

    assert mcu_artifacts.compare(compare_arguments(left, right)) == {}


def test_compare_reports_the_files_that_differ(tmp_path):
    left = fake_build(tmp_path / 'left', 'firmware')
    right = fake_build(tmp_path / 'right', 'firmware')
    (right / 'flipperone-mcu-firmware.uf2').write_bytes(b'other')

    with pytest.raises(SystemExit):
        mcu_artifacts.compare(compare_arguments(left, right))


def test_compare_needs_the_same_files_on_both_sides(tmp_path):
    left = fake_build(tmp_path / 'left', 'firmware')
    right = fake_build(tmp_path / 'right', 'firmware')
    (right / 'partition_table.uf2').unlink()

    with pytest.raises(SystemExit):
        mcu_artifacts.compare(compare_arguments(left, right))


def test_compare_needs_build_outputs(tmp_path):
    left, right = tmp_path / 'left', tmp_path / 'right'
    left.mkdir()
    right.mkdir()

    with pytest.raises(SystemExit, match='no build outputs'):
        mcu_artifacts.compare(compare_arguments(left, right))
