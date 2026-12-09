"""Tests for scripts/release_tag_check.py: the release policy CI checks a tag against."""

import os
import shutil
import subprocess

import pytest

import release_tag_check

pytestmark = pytest.mark.skipif(not shutil.which('git'), reason='needs git')

ENVIRONMENT = {**os.environ, 'GIT_CONFIG_GLOBAL': os.devnull, 'GIT_CONFIG_NOSYSTEM': '1', 'GIT_AUTHOR_NAME': 'test', 'GIT_AUTHOR_EMAIL': 'test@example.com',
               'GIT_COMMITTER_NAME': 'test', 'GIT_COMMITTER_EMAIL': 'test@example.com'}


class Repo:
    """A scratch clone whose origin branches are local remote-tracking refs."""

    def __init__(self, path):
        self.path = path
        self.git('init', '-q', '-b', 'dev')
        (self.path / 'file.txt').write_text('one\n')
        self.git('add', '.')
        self.git('commit', '-q', '-m', 'one')
        for branch in ('release-candidate', 'release'):
            self.git('branch', branch)

    def git(self, *arguments):
        return subprocess.run(('git', *arguments), cwd=self.path, check=True, capture_output=True, text=True,
                              env=ENVIRONMENT).stdout.strip()

    def commit(self, text, branch='dev'):
        self.git('switch', '-q', branch)
        (self.path / 'file.txt').write_text(text + '\n')
        self.git('add', '.')
        self.git('commit', '-q', '-m', text)
        self.publish()

    def merge(self, source, into, *, change=None):
        """A --no-ff merge commit, as a maintainer makes locally; `change` edits the result first."""
        self.git('switch', '-q', into)
        self.git('merge', '-q', '--no-ff', '--no-commit', source)
        if change:
            (self.path / 'file.txt').write_text(change + '\n')
            self.git('add', '.')
        self.git('commit', '-q', '-m', f'Merge {source} into {into}')
        self.publish()
        return self.git('rev-parse', 'HEAD')

    def publish(self):
        for branch in ('dev', 'release-candidate', 'release'):
            self.git('update-ref', f'refs/remotes/origin/{branch}', branch)

    def tag(self, name, ref='HEAD'):
        self.git('tag', name, ref)

    def check(self, tag):
        release_tag_check.check(release_tag_check.Repository(str(self.path), 'origin'), tag)


@pytest.fixture
def repo(tmp_path):
    return Repo(tmp_path)


@pytest.fixture
def released(repo):
    """dev → release-candidate as 0.2.0-rc1 → release as 0.2.0."""
    repo.commit('two')
    repo.merge('dev', 'release-candidate')
    repo.tag('0.2.0-rc1')
    repo.merge('release-candidate', 'release')
    repo.tag('0.2.0')
    return repo


def test_accepts_the_policy_flow(released):
    released.check('0.2.0-rc1')
    released.check('0.2.0')


def test_accepts_a_cherry_pick_through_a_merge(released):
    released.commit('three')  # on dev, not for the release candidate
    (released.path / 'fix.txt').write_text('fix\n')
    released.git('add', '.')
    released.git('commit', '-q', '-m', 'fix')
    fix = released.git('rev-parse', 'HEAD')
    released.git('switch', '-q', '-c', 'fix', 'release-candidate')
    released.git('cherry-pick', fix)
    released.merge('fix', 'release-candidate')
    released.tag('0.2.1-rc1')

    released.check('0.2.1-rc1')


def test_refuses_a_tag_on_a_plain_commit(repo):
    repo.commit('two', branch='release-candidate')
    repo.tag('0.2.0-rc1')

    with pytest.raises(release_tag_check.PolicyError, match='not a merge commit'):
        repo.check('0.2.0-rc1')


def test_refuses_a_tag_on_the_wrong_branch(repo):
    repo.commit('two')
    repo.merge('dev', 'release')
    repo.tag('0.2.0-rc1')

    with pytest.raises(release_tag_check.PolicyError, match='first-parent history of release-candidate'):
        repo.check('0.2.0-rc1')


def test_refuses_a_release_without_a_release_candidate(repo):
    repo.commit('two')
    repo.merge('dev', 'release-candidate')
    repo.merge('release-candidate', 'release')
    repo.tag('0.2.0')

    with pytest.raises(release_tag_check.PolicyError, match='does not merge a commit tagged 0.2.0-rcN'):
        repo.check('0.2.0')


def test_refuses_a_release_that_changes_the_candidate(repo):
    repo.commit('two')
    repo.merge('dev', 'release-candidate')
    repo.tag('0.2.0-rc1')
    repo.merge('release-candidate', 'release', change='edited on release')
    repo.tag('0.2.0')

    with pytest.raises(release_tag_check.PolicyError, match='changes the tree of 0.2.0-rc1'):
        repo.check('0.2.0')


def test_refuses_a_version_that_is_not_higher(released):
    released.commit('three')
    released.merge('dev', 'release-candidate')
    released.tag('0.1.9-rc1')

    with pytest.raises(release_tag_check.PolicyError, match='not higher than 0.2.0-rc1'):
        released.check('0.1.9-rc1')


def test_refuses_a_release_of_a_candidate_outside_release_candidate(repo):
    repo.commit('two')
    repo.tag('0.2.0-rc1')  # on dev
    repo.merge('dev', 'release')
    repo.tag('0.2.0')

    with pytest.raises(release_tag_check.PolicyError, match='0.2.0-rc1 is not on the first-parent history of release-candidate'):
        repo.check('0.2.0')


def test_refuses_a_second_version_tag_on_a_commit(released):
    released.tag('0.2.0-rc2', '0.2.0-rc1')

    with pytest.raises(release_tag_check.PolicyError, match='also carries 0.2.0-rc1: one version tag per commit'):
        released.check('0.2.0-rc2')


def test_refuses_a_release_of_a_commit_with_two_candidates(repo):
    repo.commit('two')
    repo.merge('dev', 'release-candidate')
    repo.tag('0.2.0-rc1')
    repo.tag('0.2.0-rc2')
    repo.merge('release-candidate', 'release')
    repo.tag('0.2.0')

    with pytest.raises(release_tag_check.PolicyError, match='several version tags'):
        repo.check('0.2.0')


def test_refuses_a_release_of_an_earlier_candidate(repo):
    repo.commit('two')
    repo.merge('dev', 'release-candidate')
    repo.tag('0.2.0-rc1')
    repo.commit('three')
    repo.merge('dev', 'release-candidate')
    repo.tag('0.2.0-rc2')
    repo.merge('0.2.0-rc1', 'release')
    repo.tag('0.2.0')

    with pytest.raises(release_tag_check.PolicyError, match='merges 0.2.0-rc1, not the latest release candidate 0.2.0-rc2'):
        repo.check('0.2.0')


def test_accepts_reruns_of_every_candidate_after_the_release(repo):
    repo.commit('two')
    repo.merge('dev', 'release-candidate')
    repo.tag('0.2.0-rc1')
    repo.commit('three')
    repo.merge('dev', 'release-candidate')
    repo.tag('0.2.0-rc2')
    repo.merge('0.2.0-rc2', 'release')
    repo.tag('0.2.0')

    for tag in ('0.2.0-rc1', '0.2.0-rc2', '0.2.0'):
        repo.check(tag)


def test_refuses_a_tag_on_a_commit_older_than_a_lower_tag(repo):
    repo.commit('two')
    older = repo.merge('dev', 'release-candidate')
    repo.commit('three')
    repo.merge('dev', 'release-candidate')
    repo.git('tag', '-a', '-m', 'annotated', '0.2.0-rc1')
    repo.tag('0.2.0-rc2', older)

    with pytest.raises(release_tag_check.PolicyError, match='not lower than 0.2.0-rc1, on a later commit of release-candidate'):
        repo.check('0.2.0-rc2')
    repo.merge('0.2.0-rc2', 'release')
    repo.tag('0.2.0')
    with pytest.raises(release_tag_check.PolicyError, match='merges 0.2.0-rc2, which breaks the policy'):
        repo.check('0.2.0')


def test_refuses_a_release_candidate_of_a_released_version(released):
    released.commit('three')
    released.merge('dev', 'release-candidate')
    released.tag('0.2.0-rc2')

    with pytest.raises(release_tag_check.PolicyError, match='0.2.0 is released already'):
        released.check('0.2.0-rc2')


@pytest.mark.parametrize('tag, message', [
    ('v0.2.0', 'not X.Y.Z or X.Y.Z-rcN'),
    ('0.2.0-beta1', 'not X.Y.Z or X.Y.Z-rcN'),
    ('0.256.0', 'does not fit'),
    ('0.2.0-rc255', 'does not fit'),
    ('0.0.1', 'does not fit'),
])
def test_refuses_a_tag_the_version_item_cannot_hold(repo, tag, message):
    with pytest.raises(release_tag_check.PolicyError, match=message):
        repo.check(tag)


def test_main_reports_the_verdict(released, capsys):
    assert release_tag_check.main(['--repo', str(released.path), '0.2.0']) == 0
    released.tag('0.3.0-rc1', 'dev')
    assert release_tag_check.main(['--repo', str(released.path), '0.3.0-rc1']) == 1
    assert 'not a merge commit' in capsys.readouterr().err
