"""Tests for scripts/get_env.py: the commit identity a build publishes under."""

import datetime
import json

import pytest

import get_env

TODAY = datetime.date(2026, 12, 7)
SHA = '0123456789abcdef0123456789abcdef01234567'


def pull_event(ref='hedger/reproducible-builds', sha=SHA):
    return {'pull_request': {'head': {'ref': ref, 'sha': sha}, 'number': 336}}


def tag_event(tag='0.3.0-rc1', sha=SHA):
    return {'ref': f'refs/tags/{tag}', 'head_commit': {'id': sha}}


def push_event(branch='dev', sha=SHA, commits=None):
    return {'ref': f'refs/heads/{branch}', 'after': sha,
            'commits': commits if commits is not None else [{'id': sha}]}


def details(event, kind):
    return get_env.Details.of(event, kind, TODAY)


def test_a_pull_request_publishes_under_its_branch():
    assert details(pull_event(), 'pull') == get_env.Details(
        branch='hedger/reproducible-builds', sha=SHA[:8],
        suffix='hedger_reproducible-builds-07122026-01234567')


def test_a_tag_publishes_under_the_tag():
    assert details(tag_event(), 'tag') == get_env.Details(
        branch='0.3.0-rc1', sha=SHA[:8], suffix='0.3.0-rc1')


def test_a_push_publishes_under_its_branch():
    assert details(push_event(), 'other') == get_env.Details(
        branch='dev', sha=SHA[:8], suffix='dev-07122026-01234567')


def test_a_push_survives_an_empty_commit_list():
    """A branch deletion carries no commits; the identity still comes from the ref."""
    assert details(push_event(commits=[]), 'other').sha == SHA[:8]


def test_a_slash_inside_the_branch_is_not_mistaken_for_a_prefix():
    event = push_event(branch='refs/heads/nested')

    assert details(event, 'other').branch == 'refs/heads/nested'
    assert details(event, 'other').suffix.startswith('refs_heads_nested-')


@pytest.mark.parametrize('event,kind', [
    (pull_event(), 'pull'),
    (tag_event(), 'tag'),
    (push_event(), 'other'),
])
def test_the_kind_is_read_from_the_payload(event, kind):
    assert get_env.event_kind(event) == kind


def test_an_unknown_ref_is_an_error():
    with pytest.raises(ValueError, match='neither a branch nor a tag'):
        get_env.Details.of({'ref': 'refs/notes/x'}, 'other', TODAY)


def test_an_env_entry_keeps_its_newlines_and_uses_a_unique_delimiter(tmp_path):
    stream = (tmp_path / 'env').open('w', encoding='utf-8')
    get_env.write_env(stream, 'COMMIT_MSG', 'subject\n\nbody with EOF_DELIMITER')
    stream.close()

    lines = (tmp_path / 'env').read_text(encoding='utf-8').splitlines()
    assert lines[0].startswith('COMMIT_MSG<<EOF_')
    assert lines[0].removeprefix('COMMIT_MSG<<') == lines[-1]
    assert lines[1:-1] == ['subject', '', 'body with EOF_DELIMITER']


def test_main_writes_the_environment_and_the_outputs(tmp_path, monkeypatch):
    event_file = tmp_path / 'event.json'
    event_file.write_text(json.dumps(pull_event()), encoding='utf-8')
    monkeypatch.setenv('GITHUB_ENV', str(tmp_path / 'env'))
    monkeypatch.setenv('GITHUB_OUTPUT', str(tmp_path / 'out'))

    assert get_env.main(['--event_file', str(event_file), '--type', 'pull'], today=TODAY) == 0

    environment = (tmp_path / 'env').read_text(encoding='utf-8')
    assert 'COMMIT_SHA<<' in environment and SHA[:8] in environment
    assert 'BRANCH_NAME<<' in environment and 'hedger/reproducible-builds' in environment
    assert 'DIST_SUFFIX' not in environment  # it only names the published files
    outputs = (tmp_path / 'out').read_text(encoding='utf-8').splitlines()
    assert outputs == ['branch_name=hedger/reproducible-builds', f'commit_sha={SHA[:8]}',
                       'suffix=hedger_reproducible-builds-07122026-01234567']


def test_main_detects_the_kind_without_the_option(tmp_path, monkeypatch):
    event_file = tmp_path / 'event.json'
    event_file.write_text(json.dumps(tag_event()), encoding='utf-8')
    monkeypatch.setenv('GITHUB_ENV', str(tmp_path / 'env'))
    monkeypatch.setenv('GITHUB_OUTPUT', str(tmp_path / 'out'))

    assert get_env.main(['--event-file', str(event_file)]) == 0

    assert 'branch_name=0.3.0-rc1' in (tmp_path / 'out').read_text(encoding='utf-8')


def test_main_needs_a_workflow_environment(tmp_path, monkeypatch, capsys):
    event_file = tmp_path / 'event.json'
    event_file.write_text(json.dumps(push_event()), encoding='utf-8')
    monkeypatch.delenv('GITHUB_ENV', raising=False)
    monkeypatch.delenv('GITHUB_OUTPUT', raising=False)

    assert get_env.main(['--event-file', str(event_file)]) == 1
    assert 'not set' in capsys.readouterr().err


def test_main_reports_a_broken_payload(tmp_path, monkeypatch, capsys):
    event_file = tmp_path / 'event.json'
    event_file.write_text('{"ref": 42}', encoding='utf-8')
    monkeypatch.setenv('GITHUB_ENV', str(tmp_path / 'env'))
    monkeypatch.setenv('GITHUB_OUTPUT', str(tmp_path / 'out'))

    assert get_env.main(['--event-file', str(event_file)]) == 1
    assert 'error:' in capsys.readouterr().err
