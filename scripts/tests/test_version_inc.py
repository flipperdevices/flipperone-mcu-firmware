"""Tests for scripts/cmake/version_inc.cmake: the identity the build records."""

import json
import os
from pathlib import Path
import shutil
import subprocess

import pytest

GENERATOR = Path(__file__).parents[2] / 'scripts' / 'cmake' / 'version_inc.cmake'
CMAKE = shutil.which('cmake')

pytestmark = pytest.mark.skipif(not (CMAKE and shutil.which('git')), reason='needs cmake and git')

IDENTITY_VARIABLES = ('COMMIT_SHA', 'BRANCH_NAME', 'DIST_SUFFIX')


def git(repository, *arguments):
    return subprocess.run(('git', *arguments), cwd=repository, check=True, capture_output=True, text=True,
                          env={**os.environ, 'GIT_AUTHOR_NAME': 'test', 'GIT_AUTHOR_EMAIL': 'test@example.com',
                               'GIT_COMMITTER_NAME': 'test', 'GIT_COMMITTER_EMAIL': 'test@example.com'})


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
         f'-DIDENTITY={identity}', '-DCONFIG=Release', '-DFIRMWARE_TARGET=2', '-DFIRMWARE_ORIGIN=Official',
         '-P', str(GENERATOR)],
        capture_output=True, text=True, env={**inherited, **environment})
    return result, identity


def test_identity_restates_the_tree_the_build_compiled(repository, tmp_path):
    result, identity = generate(repository, tmp_path)

    assert result.returncode == 0, result.stderr
    written = json.loads(identity.read_text())
    assert written['commit'] == head(repository)[:8]
    assert written['branch'] == 'work'
    assert written['version'] == 'r1'
    assert written['config'] == 'Release'
    assert written['dirty'] is False
    # The commit's date, not the day of the build: the same bytes on any day.
    assert written['date'] == git(repository, 'log', '-1', '--format=%cs').stdout.strip()


def test_identity_names_the_tag(repository, tmp_path):
    git(repository, 'tag', '1.2.3')

    _, identity = generate(repository, tmp_path)

    written = json.loads(identity.read_text())
    assert (written['branch'], written['version']) == ('1.2.3', '1.2.3')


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


def test_identity_stays_valid_json_for_a_branch_with_a_quote(repository, tmp_path):
    _, identity = generate(repository, tmp_path, BRANCH_NAME='weird"name')

    assert json.loads(identity.read_text())['branch'] == 'weird"name'


def test_identity_refuses_a_commit_the_checkout_does_not_have(repository, tmp_path):
    # What a merge-ref checkout would do: the image would describe another tree.
    result, identity = generate(repository, tmp_path, COMMIT_SHA='0'*8)

    assert result.returncode != 0
    assert 'is not COMMIT_SHA' in ' '.join(result.stderr.split())  # CMake wraps the message
    assert not identity.exists()
