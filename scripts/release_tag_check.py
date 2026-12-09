#!/usr/bin/env python3
"""Check that a version tag follows the release policy before CI builds it.

    python3 scripts/release_tag_check.py 0.2.0-rc1

Release candidates are tagged `X.Y.Z-rcN` on merge commits of `release-candidate`,
releases `X.Y.Z` on merge commits of `release`, and a release merges in the commit
tagged as one of its release candidates without changing its tree. Each tag is the only
version tag on its commit, higher than every version tag in its history and lower than
every one on a later commit of its branch. A release merges the latest release candidate
of its version, which passes these checks too, and no release candidate follows it. Reads
the branches as `origin/<name>`, so it needs a full clone. docs/Releasing.md has the flow.
"""

import argparse
import re
import subprocess
import sys

RC_BRANCH = 'release-candidate'
RELEASE_BRANCH = 'release'
# The numbers the picobin version item can hold: scripts/cmake/version_inc.cmake.
VERSION_TAG = re.compile(r'^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(?:-rc([1-9][0-9]*))?$')
STAGE_RELEASE = 0xFF


class PolicyError(ValueError):
    """The tag breaks the release policy."""


def parse(tag: str) -> tuple[int, int, int, int] | None:
    """(major, minor, patch, stage) of a version tag, stage N for -rcN and 0xFF for a release."""
    match = VERSION_TAG.match(tag)
    if not match:
        return None
    major, minor, patch = (int(part) for part in match.group(1, 2, 3))
    rc = int(match.group(4)) if match.group(4) else None
    if max(major, minor, patch) > 255 or (rc is not None and rc > 254) or (major, minor) == (0, 0):
        raise PolicyError(f'{tag} does not fit the version item (major, minor, patch 0-255, rc 1-254, not 0.0.x)')
    return major, minor, patch, STAGE_RELEASE if rc is None else rc


class Repository:
    def __init__(self, path: str, remote: str):
        self.path = path
        self.remote = remote

    def git(self, *arguments: str) -> str:
        result = subprocess.run(('git', '-C', self.path, *arguments), capture_output=True, text=True)
        if result.returncode:
            raise PolicyError(f'git {" ".join(arguments)}: {result.stderr.strip()}')
        return result.stdout.strip()

    def commit(self, ref: str) -> str:
        return self.git('rev-parse', '--verify', f'{ref}^{{commit}}')

    def parents(self, commit: str) -> list[str]:
        return self.git('rev-list', '--parents', '-n', '1', commit).split()[1:]

    def tree(self, commit: str) -> str:
        return self.git('rev-parse', f'{commit}^{{tree}}')

    def first_parent_history(self, branch: str) -> list[str]:
        """The branch's first-parent commits, newest first."""
        return self.git('rev-list', '--first-parent', f'{self.remote}/{branch}').split()

    def tags_by_commit(self) -> dict[str, list[str]]:
        tags: dict[str, list[str]] = {}
        for line in self.git('for-each-ref', '--format=%(objectname) %(*objectname) %(refname:short)', 'refs/tags').splitlines():
            *objects, name = line.split()
            tags.setdefault(objects[-1], []).append(name)  # an annotated tag's commit comes second
        return tags

    def version_tags(self, merged_into: str | None = None) -> dict[str, tuple[int, int, int, int]]:
        arguments = ['tag', '--list'] + (['--merged', merged_into] if merged_into else [])
        tags = {}
        for tag in self.git(*arguments).splitlines():
            try:
                version = parse(tag)
            except PolicyError:
                continue  # not one this policy made
            if version:
                tags[tag] = version
        return tags

    def is_ancestor(self, ancestor: str, descendant: str) -> bool:
        result = subprocess.run(('git', '-C', self.path, 'merge-base', '--is-ancestor', ancestor, descendant),
                                capture_output=True, text=True)
        if result.returncode not in (0, 1):
            raise PolicyError(f'git merge-base --is-ancestor {ancestor} {descendant}: {result.stderr.strip()}')
        return result.returncode == 0

    def release_candidates(self, release_commit: str, version: tuple[int, int, int, int]) -> list[str]:
        """The release candidate tags of `version` on the commits a release merge brings in."""
        tags = self.version_tags()
        return [tag for parent in self.parents(release_commit)[1:] for tag in self.tags_at(parent)
                if tag in tags and tags[tag][:3] == version[:3] and tags[tag][3] != STAGE_RELEASE]

    def tags_at(self, commit: str) -> list[str]:
        return self.git('tag', '--points-at', commit).splitlines()


def check(repository: Repository, tag: str) -> None:
    version = parse(tag)
    if version is None:
        raise PolicyError(f'{tag} is not X.Y.Z or X.Y.Z-rcN')
    is_rc = version[3] != STAGE_RELEASE
    branch = RC_BRANCH if is_rc else RELEASE_BRANCH

    commit = repository.commit(tag)
    parents = repository.parents(commit)
    if len(parents) < 2:
        raise PolicyError(f'{tag} is on {commit[:8]}, which is not a merge commit')
    history = repository.first_parent_history(branch)
    if commit not in history:
        raise PolicyError(f'{tag} is not on the first-parent history of {branch}')
    tags = repository.version_tags()
    aliases = [other for other in repository.tags_at(commit) if other in tags and other != tag]
    if aliases:
        raise PolicyError(f'{commit[:8]} also carries {", ".join(aliases)}: one version tag per commit')

    for other, other_version in repository.version_tags(merged_into=commit).items():
        if other != tag and other_version >= version:
            raise PolicyError(f'{tag} is not higher than {other}, which it contains')
    by_commit = repository.tags_by_commit()
    for later in history[:history.index(commit)]:
        for other in by_commit.get(later, []):
            if other in tags and tags[other] <= version:
                raise PolicyError(f'{tag} is not lower than {other}, on a later commit of {branch}')

    release = '.'.join(str(part) for part in version[:3])
    if is_rc:
        # Once released, only the candidate it shipped and earlier ones pass: CI re-runs them.
        if release in tags:
            released = repository.release_candidates(repository.commit(release), version)
            if not released or version[3] > max(tags[other][3] for other in released):
                raise PolicyError(f'{release} is released already: tag a later version')
        return

    candidate_tags = repository.release_candidates(commit, version)
    if not candidate_tags:
        raise PolicyError(f'{tag} does not merge a commit tagged {release}-rcN')
    if len(candidate_tags) > 1:
        raise PolicyError(f'{tag} merges a commit with several version tags: {", ".join(candidate_tags)}')
    latest = max((other for other, other_version in tags.items()
                  if other_version[:3] == version[:3] and other_version[3] != STAGE_RELEASE),
                 key=lambda other: tags[other])
    if latest not in candidate_tags:
        raise PolicyError(f'{tag} merges {candidate_tags[0]}, not the latest release candidate {latest}')
    candidate = repository.commit(candidate_tags[0])
    if candidate not in repository.first_parent_history(RC_BRANCH):
        raise PolicyError(f'{candidate_tags[0]} is not on the first-parent history of {RC_BRANCH}')
    if repository.tree(candidate) != repository.tree(commit):
        raise PolicyError(f'{tag} changes the tree of {candidate_tags[0]}')
    try:
        check(repository, candidate_tags[0])
    except PolicyError as error:
        raise PolicyError(f'{tag} merges {candidate_tags[0]}, which breaks the policy: {error}') from error


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('tag', help='the version tag to check')
    parser.add_argument('--repo', default='.', help='the clone to read (default: .)')
    parser.add_argument('--remote', default='origin', help='remote holding the branches (default: origin)')
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        check(Repository(args.repo, args.remote), args.tag)
    except PolicyError as error:
        print(f'error: {error}', file=sys.stderr)
        return 1
    print(f'{args.tag} follows the release policy')
    return 0


if __name__ == '__main__':
    sys.exit(main())
