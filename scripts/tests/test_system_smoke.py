"""Tests for scripts/system_smoke.py: the request sent to the system tests repository."""

import json

import pytest

import system_smoke

PR_NUMBER = 289
HEAD_SHA = 'a41233a4'
RUN_ID = '47176989784'


@pytest.fixture
def smoke_env(tmp_path, monkeypatch):
    event = tmp_path / 'event.json'
    event.write_text(json.dumps({'pull_request': {'number': PR_NUMBER, 'head': {'sha': HEAD_SHA}}}))
    for name, value in {
        'GITHUB_EVENT_PATH': str(event),
        'GITHUB_RUN_ID': RUN_ID,
        'GITHUB_RUN_ATTEMPT': '1',
        'GITHUB_SHA': 'merge-sha',
        'MCU_FIRMWARE_URL': 'https://example.test/branch/firmware.uf2',
        'MCU_TABLE_URL': 'https://example.test/branch/table.uf2',
        'MCU_ARTIFACT': 'mcu-f2-firmware',
    }.items():
        monkeypatch.setenv(name, value)
    for name in ('FONE_MCU_LINUX_BUILD', 'FONE_MCU_LINUX_CHANNEL'):
        monkeypatch.delenv(name, raising=False)


def test_request_describes_the_pr_and_the_build(smoke_env):
    assert system_smoke.build_test_request() == {
        'schema': 3,
        'request_id': f'mcu-{RUN_ID}-1',
        'run_id': int(RUN_ID),
        'run_attempt': 1,
        'pr_number': PR_NUMBER,
        'firmware_commit': HEAD_SHA,
        'source_sha': 'merge-sha',
        'artifact': 'mcu-f2-firmware',
        'uf2_url': 'https://example.test/branch/firmware.uf2',
        'table_url': 'https://example.test/branch/table.uf2',
        'linux_build_number': None,
        'linux_channel': 'nightly',
    }


def test_request_pins_the_linux_build_when_asked(smoke_env, monkeypatch):
    monkeypatch.setenv('FONE_MCU_LINUX_BUILD', '1234')
    monkeypatch.setenv('FONE_MCU_LINUX_CHANNEL', 'release')

    request = system_smoke.build_test_request()

    assert request['linux_build_number'] == 1234
    assert request['linux_channel'] == 'release'


def test_request_names_the_missing_setting(smoke_env, monkeypatch):
    monkeypatch.delenv('MCU_TABLE_URL')

    with pytest.raises(ValueError, match='MCU_TABLE_URL is not set'):
        system_smoke.build_test_request()


def test_request_needs_a_pull_request_event(smoke_env, monkeypatch, tmp_path):
    event = tmp_path / 'push.json'
    event.write_text('{}')
    monkeypatch.setenv('GITHUB_EVENT_PATH', str(event))

    with pytest.raises(ValueError, match='pull_request'):
        system_smoke.build_test_request()


def test_dispatch_sends_the_request_under_the_workflow_input(monkeypatch):
    sent = {}

    def fake_api(path, body=None, **_kwargs):
        sent['path'], sent['body'] = path, body
        return {'workflow_run_id': 42}

    monkeypatch.setattr(system_smoke, 'system_tests_api', fake_api)
    monkeypatch.setenv('FONE_SYSTEM_TESTS_WORKFLOW', 'pr-mcu-smoke.yml')
    monkeypatch.setenv('FONE_SYSTEM_TESTS_REF', 'dev')

    assert system_smoke.start_remote_run({'schema': 3}) == 42
    assert sent['path'] == '/actions/workflows/pr-mcu-smoke.yml/dispatches'
    assert sent['body'] == {'ref': 'dev', 'inputs': {'request': '{"schema": 3}'}, 'return_run_details': True}


def test_dispatch_rejects_a_workflow_that_takes_no_request(monkeypatch):
    monkeypatch.setenv('FONE_SYSTEM_TESTS_WORKFLOW', 'other.yml')

    with pytest.raises(ValueError, match='Unsupported'):
        system_smoke.start_remote_run({'schema': 3})


def test_dispatch_without_a_run_id_fails(monkeypatch):
    monkeypatch.setenv('FONE_SYSTEM_TESTS_WORKFLOW', 'pr-mcu-smoke.yml')
    monkeypatch.setattr(system_smoke, 'system_tests_api', lambda *_args, **_kwargs: {})

    with pytest.raises(ValueError, match='no run ID'):
        system_smoke.start_remote_run({'schema': 3})


def test_main_reports_the_failure_in_the_summary(tmp_path, monkeypatch):
    summary = tmp_path / 'summary.md'
    monkeypatch.setenv('GITHUB_STEP_SUMMARY', str(summary))

    def failing_test_firmware():
        raise ValueError('MCU tests did not pass')

    monkeypatch.setattr(system_smoke, 'test_firmware', failing_test_firmware)

    assert system_smoke.main() == 1
    assert 'MCU tests failed: MCU tests did not pass' in summary.read_text()


def test_summary_without_the_variable_only_prints(monkeypatch, capsys):
    monkeypatch.delenv('GITHUB_STEP_SUMMARY', raising=False)

    system_smoke.write_summary('MCU tests failed: no stand')

    assert capsys.readouterr().out == 'MCU tests failed: no stand\n'


def test_cancel_survives_a_missing_setting(monkeypatch):
    monkeypatch.delenv('FONE_SYSTEM_TESTS_REPOSITORY', raising=False)

    system_smoke.cancel_remote_run(1)
