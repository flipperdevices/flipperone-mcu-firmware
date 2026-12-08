#!/usr/bin/env python3
"""Report the commit identity of a GitHub event to the workflow that runs it.

Writes COMMIT_SHA and BRANCH_NAME to $GITHUB_ENV, which
scripts/cmake/version_inc.cmake reads back, and the artifact suffix,
branch_name and commit_sha to $GITHUB_OUTPUT, which the build job passes on.
The suffix only names the published files; the firmware's version comes from git.
The event file is the payload of the triggering event; --type only has to be
given when the payload does not identify itself.
"""

import argparse
import datetime
import json
import os
import sys
import uuid
from dataclasses import dataclass
from pathlib import Path

SHORT_SHA_LENGTH = 8
TAG_PREFIX = 'refs/tags/'
BRANCH_PREFIX = 'refs/heads/'
KINDS = ('pull', 'tag', 'other')


@dataclass(frozen=True)
class Details:
    """The identity a build publishes under."""

    branch: str
    sha: str
    suffix: str

    @classmethod
    def of(cls, event: dict, kind: str, today: datetime.date) -> "Details":
        branch, sha, is_tag = _identity(event, kind)
        sha = sha[:SHORT_SHA_LENGTH]
        suffix = _file_safe(branch) if is_tag else f'{_file_safe(branch)}-{today:%d%m%Y}-{sha}'
        return cls(branch=branch, sha=sha, suffix=suffix)


def _ref(event: dict) -> str:
    ref = event.get('ref', '')
    if not isinstance(ref, str):
        raise ValueError(f'ref {ref!r} is not a reference name')
    return ref


def _identity(event: dict, kind: str) -> tuple[str, str, bool]:
    """(branch or tag name, full commit sha, whether it is a tag) of the event."""
    if kind == 'pull':
        # A pull request names its head branch, without the refs/heads/ prefix.
        head = event['pull_request']['head']
        return head['ref'], head['sha'], False
    ref = _ref(event)
    if ref.startswith(TAG_PREFIX):
        return ref[len(TAG_PREFIX):], event['head_commit']['id'], True
    if ref.startswith(BRANCH_PREFIX):
        # A push names the ref's new head; its commit list is empty on a deletion.
        return ref[len(BRANCH_PREFIX):], event['after'], False
    raise ValueError(f'ref {ref!r} is neither a branch nor a tag')


def _file_safe(name: str) -> str:
    """Slash-free, so the name can be a file name."""
    return name.replace('/', '_')


def event_kind(event: dict) -> str:
    """Which part of the payload to read, for an event that does not say."""
    if 'pull_request' in event:
        return 'pull'
    if _ref(event).startswith(TAG_PREFIX):
        return 'tag'
    return 'other'


def write_env(stream, name: str, value: str) -> None:
    """A `$GITHUB_ENV` entry, able to carry newlines."""
    delimiter = f'EOF_{uuid.uuid4().hex}'
    print(f'{name}<<{delimiter}', file=stream)
    print(value, file=stream)
    print(delimiter, file=stream)


def write_output(stream, name: str, value: str) -> None:
    print(f'{name}={value}', file=stream)


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--event-file', '--event_file', dest='event_file', type=Path, required=True,
                        help='payload of the event that triggered the workflow')
    parser.add_argument('--type', choices=KINDS,
                        help='event kind; read from the payload when omitted')
    return parser.parse_args(argv)


def main(argv: list[str] | None = None, today: datetime.date | None = None) -> int:
    args = parse_args(argv)
    missing = [name for name in ('GITHUB_ENV', 'GITHUB_OUTPUT') if name not in os.environ]
    if missing:
        print(f'error: {", ".join(missing)} not set: run this inside a workflow step', file=sys.stderr)
        return 1
    try:
        event = json.loads(args.event_file.read_text(encoding='utf-8'))
        details = Details.of(event, args.type or event_kind(event),
                             today or datetime.datetime.now(datetime.timezone.utc).date())
    except (OSError, ValueError, KeyError) as error:
        print(f'error: {args.event_file}: {error}', file=sys.stderr)
        return 1
    with open(os.environ['GITHUB_ENV'], 'a', encoding='utf-8') as env_file, \
            open(os.environ['GITHUB_OUTPUT'], 'a', encoding='utf-8') as out_file:
        for name, value in (('COMMIT_SHA', details.sha),
                            ('BRANCH_NAME', details.branch)):
            write_env(env_file, name, value)
        for name, value in (('branch_name', details.branch),
                            ('commit_sha', details.sha),
                            ('suffix', details.suffix)):
            write_output(out_file, name, value)
    return 0


if __name__ == '__main__':
    sys.exit(main())
