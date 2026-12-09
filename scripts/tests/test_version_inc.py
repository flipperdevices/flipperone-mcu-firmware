"""Tests for scripts/cmake/version_inc.cmake: the identity the build records."""

import json
import os
import re
from pathlib import Path
import shutil
import subprocess

import pytest

GENERATOR = Path(__file__).parents[2] / 'scripts' / 'cmake' / 'version_inc.cmake'
CMAKE = shutil.which('cmake')

pytestmark = pytest.mark.skipif(not (CMAKE and shutil.which('git')), reason='needs cmake and git')

IDENTITY_VARIABLES = ('COMMIT_SHA', 'BRANCH_NAME', 'DIST_SUFFIX')


def git(repository, *arguments, **environment):
    return subprocess.run(('git', *arguments), cwd=repository, check=True, capture_output=True, text=True,
                          env={**os.environ, 'GIT_AUTHOR_NAME': 'test', 'GIT_AUTHOR_EMAIL': 'test@example.com',
                               'GIT_COMMITTER_NAME': 'test', 'GIT_COMMITTER_EMAIL': 'test@example.com',
                               **environment})


@pytest.fixture
def repository(tmp_path):
    root = tmp_path / 'repo'
    root.mkdir()
    git(root, 'init', '-q', '-b', 'work')
    (root / 'tracked.txt').write_text('one\n')
    git(root, 'add', '.')
    git(root, 'commit', '-q', '-m', 'one')
    return root


def head(repository):
    return git(repository, 'rev-parse', 'HEAD').stdout.strip()


def generate(repository, tmp_path, **environment):
    """Run the generator as the build does, with only the given CI overrides set."""
    identity = tmp_path / 'generated' / 'version.json'
    inherited = {name: value for name, value in os.environ.items() if name not in IDENTITY_VARIABLES}
    result = subprocess.run(
        [CMAKE, f'-DSOURCE_DIR={repository}', f'-DOUTPUT={tmp_path}/generated/version.inc.h',
         f'-DIMAGE_OUTPUT={tmp_path}/generated/version.image.h',
         f'-DIDENTITY={identity}', '-DCONFIG=Release', '-DFIRMWARE_TARGET=2', '-DFIRMWARE_ORIGIN=Official',
         '-P', str(GENERATOR)],
        capture_output=True, text=True, env={**inherited, **environment})
    return result, identity


def image_version(tmp_path):
    """(major word, minor word, program version) from the header crt0 and binary info include."""
    text = (tmp_path / 'generated' / 'version.image.h').read_text()
    values = dict(re.findall(r'#define (\w+)\s+(.+)', text))
    return (int(values['PICO_CRT0_VERSION_MAJOR'], 0), int(values['PICO_CRT0_VERSION_MINOR'], 0),
            values['PICO_PROGRAM_VERSION_STRING'].strip('"'))


def test_identity_restates_the_tree_the_build_compiled(repository, tmp_path):
    result, identity = generate(repository, tmp_path)

    assert result.returncode == 0, result.stderr
    written = json.loads(identity.read_text())
    assert written['commit'] == head(repository)[:8]
    assert written['branch'] == 'work'
    assert written['version'] == f'work-1-g{head(repository)[:8]}'
    assert written['config'] == 'Release'
    assert written['dirty'] is False
    # The commit's date, not the day of the build: the same bytes on any day.
    assert written['date'] == git(repository, 'log', '-1', '--format=%cs').stdout.strip()
    assert image_version(tmp_path) == (0, 0, written['version'])


def test_binary_info_build_date_is_the_commit_date(repository, tmp_path):
    git(repository, 'commit', '-q', '--amend', '--no-edit', GIT_COMMITTER_DATE='2020-01-02T00:00:00Z')

    result, _ = generate(repository, tmp_path)

    assert result.returncode == 0, result.stderr
    text = (tmp_path / 'generated' / 'version.image.h').read_text()
    assert '#define PICO_PROGRAM_BUILD_DATE     "2020-01-02"' in text


def test_untagged_version_counts_the_commits(repository, tmp_path):
    (repository / 'tracked.txt').write_text('two\n')
    git(repository, 'commit', '-q', '-am', 'two')

    _, identity = generate(repository, tmp_path)

    assert json.loads(identity.read_text())['version'] == f'work-2-g{head(repository)[:8]}'


@pytest.mark.parametrize('tag, major_word, minor_word', [
    ('1.2.3', 0x0102, 0x03FF),
    ('0.2.0-rc3', 0x0002, 0x0003),
    ('255.255.255-rc254', 0xFFFF, 0xFFFE),
])
def test_a_version_tag_on_head_is_the_version(repository, tmp_path, tag, major_word, minor_word):
    git(repository, 'tag', tag)

    _, identity = generate(repository, tmp_path)

    written = json.loads(identity.read_text())
    assert (written['branch'], written['version']) == (tag, tag)
    assert image_version(tmp_path) == (major_word, minor_word, tag)


@pytest.mark.parametrize('tag', ['v1.2.3', 'nightly', '1.2'])
def test_other_tags_leave_an_untagged_version(repository, tmp_path, tag):
    git(repository, 'tag', tag)

    _, identity = generate(repository, tmp_path)

    written = json.loads(identity.read_text())
    assert written['version'].startswith('work-1-g')
    assert written['branch'] == 'work'
    assert image_version(tmp_path)[:2] == (0, 0)


def test_a_modified_tree_at_a_tag_is_an_untagged_version(repository, tmp_path):
    git(repository, 'tag', '1.2.3')
    (repository / 'tracked.txt').write_text('two\n')

    _, identity = generate(repository, tmp_path)

    written = json.loads(identity.read_text())
    assert written['dirty'] is True
    assert written['version'] == f'work-1-g{head(repository)[:8]}-dirty'
    assert written['branch'] == 'work'
    assert image_version(tmp_path)[:2] == (0, 0)


@pytest.mark.parametrize('tag', ['1.256.0', '1.2.256', '1.2.3-rc255', '0.0.1'])
def test_refuses_a_tag_the_version_item_cannot_hold(repository, tmp_path, tag):
    git(repository, 'tag', tag)

    result, _ = generate(repository, tmp_path)

    assert result.returncode != 0
    assert 'does not fit the version item' in ' '.join(result.stderr.split())


@pytest.mark.parametrize('tag', ['1.2.3-beta1', '01.2.3', '0.2.0-rc0', '1.2.3-rc01'])
def test_refuses_a_tag_that_only_looks_like_a_version(repository, tmp_path, tag):
    git(repository, 'tag', tag)

    result, _ = generate(repository, tmp_path)

    assert result.returncode != 0
    assert 'is not X.Y.Z or X.Y.Z-rcN' in ' '.join(result.stderr.split())


@pytest.mark.parametrize('modified, tag, suffix', [
    (True, '1.2.3', '1.2.3'),  # the tag, but not the tree it names
    (False, None, '1.2.3'),
    (False, '1.2.3-rc1', '1.2.3'),
])
def test_refuses_a_release_dist_suffix_the_build_is_not(repository, tmp_path, modified, tag, suffix):
    if tag:
        git(repository, 'tag', tag)
    if modified:
        (repository / 'tracked.txt').write_text('two\n')

    result, _ = generate(repository, tmp_path, DIST_SUFFIX=suffix)

    assert result.returncode != 0
    assert 'names a release' in ' '.join(result.stderr.split())


def test_takes_the_highest_of_two_version_tags_on_head(repository, tmp_path):
    git(repository, 'tag', '1.2.3')
    git(repository, 'tag', '1.2.3-rc1')

    _, identity = generate(repository, tmp_path)

    assert json.loads(identity.read_text())['version'] == '1.2.3'
    assert image_version(tmp_path) == (0x0102, 0x03FF, '1.2.3')


def test_version_without_git(tmp_path):
    source = tmp_path / 'source'
    source.mkdir()

    result, identity = generate(source, tmp_path)

    assert result.returncode == 0, result.stderr
    assert json.loads(identity.read_text())['version'] == 'unknown'


def test_identity_reports_a_modified_tracked_file(repository, tmp_path):
    (repository / 'tracked.txt').write_text('two\n')

    _, identity = generate(repository, tmp_path)

    assert json.loads(identity.read_text())['dirty'] is True


def test_identity_takes_the_ci_overrides(repository, tmp_path):
    short = head(repository)[:8]

    _, identity = generate(repository, tmp_path, COMMIT_SHA=short, BRANCH_NAME='ci/branch',
                           DIST_SUFFIX='ci-04122026-' + short)

    written = json.loads(identity.read_text())
    assert (written['commit'], written['branch'], written['version']) == (short, 'ci/branch', 'ci-04122026-' + short)


def test_a_detached_head_is_an_unknown_branch(repository, tmp_path):
    git(repository, 'switch', '-q', '--detach')

    _, identity = generate(repository, tmp_path)

    written = json.loads(identity.read_text())
    assert (written['branch'], written['version']) == ('unknown', f'unknown-1-g{head(repository)[:8]}')


def test_dist_suffix_leaves_the_image_version_alone(repository, tmp_path):
    git(repository, 'tag', '1.2.3')

    generate(repository, tmp_path, DIST_SUFFIX='1.2.3')

    assert image_version(tmp_path) == (0x0102, 0x03FF, '1.2.3')


def test_identity_stays_valid_json_for_a_branch_with_a_quote(repository, tmp_path):
    _, identity = generate(repository, tmp_path, BRANCH_NAME='weird"name')

    assert json.loads(identity.read_text())['branch'] == 'weird"name'


def test_identity_refuses_a_commit_the_checkout_does_not_have(repository, tmp_path):
    # What a merge-ref checkout would do: the image would describe another tree.
    result, identity = generate(repository, tmp_path, COMMIT_SHA='0'*8)

    assert result.returncode != 0
    assert 'is not COMMIT_SHA' in ' '.join(result.stderr.split())  # CMake wraps the message
    assert not identity.exists()
