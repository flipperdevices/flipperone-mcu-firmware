#!/usr/bin/env python3
"""Test the MCU firmware of the current PR on the hardware stand.

Starts the test workflow in the system tests repository for the firmware this
build has published, waits for that run and fails unless it succeeded.
Configuration comes from the environment, see .github/workflows/mcu-system-smoke.yml.
"""

import json
import os
from pathlib import Path
import signal
import time
from urllib.error import HTTPError
from urllib.parse import quote
from urllib.request import Request, urlopen

# Name of the workflow input that carries the test request, per receiving workflow.
REQUEST_INPUT_BY_WORKFLOW = {'pr-mcu-smoke.yml': 'request', 'nightly-mcu.yml': 'mcu_request'}
# The job's timeout-minutes in mcu-system-smoke.yml must stay above this.
REMOTE_RUN_TIMEOUT_S = 3 * 60 * 60
POLL_INTERVAL_S = 20
READ_ATTEMPTS = 3
RETRYABLE_HTTP_STATUSES = (404, 429, 500, 502, 503, 504)


def required_env(name):
    value = os.environ.get(name)
    if not value:
        raise ValueError(name + ' is not set')
    return value


def system_tests_api(path, body=None, *, timeout=30):
    """Call the GitHub API of the system tests repository: GET without a body, POST with one."""
    request = Request(
        f"https://api.github.com/repos/{required_env('FONE_SYSTEM_TESTS_REPOSITORY')}{path}",
        data=json.dumps(body).encode() if body is not None else None,
        headers={
            'Authorization': 'Bearer ' + required_env('MCU_PR_TEST_TOKEN'),
            'Accept': 'application/vnd.github+json',
            'Content-Type': 'application/json',
            'X-GitHub-Api-Version': '2022-11-28',
        },
    )
    # Only reads are retried: a start or a cancellation must not be sent twice.
    attempts = READ_ATTEMPTS if body is None else 1
    for attempt in range(1, attempts + 1):
        try:
            with urlopen(request, timeout=timeout) as response:
                raw = response.read()
            return json.loads(raw) if raw else None
        except OSError as error:
            permanent = isinstance(error, HTTPError) and error.code not in RETRYABLE_HTTP_STATUSES
            if permanent or attempt == attempts:
                raise
            time.sleep(attempt)


def write_summary(text):
    print(text, flush=True)
    with Path(os.environ['GITHUB_STEP_SUMMARY']).open('a') as stream:
        stream.write(text + '\n\n')


def published_firmware_urls(branch):
    """Where the build job of this workflow run has uploaded the firmware and its partition table."""
    directory = required_env('FONE_MCU_FIRMWARE_URL').rstrip('/') + '/' + quote(branch, safe='/') + '/'
    suffix = quote(required_env('MCU_SUFFIX')) + '.uf2'
    return (directory + 'flipper-one-mcu-f2-firmware-' + suffix,
            directory + 'flipper-one-mcu-partition-table-' + suffix)


def build_test_request():
    """Describe what to test. The receiving workflow checks every field against this PR and build."""
    pull_request = json.loads(Path(os.environ['GITHUB_EVENT_PATH']).read_text())['pull_request']
    uf2_url, table_url = published_firmware_urls(pull_request['head']['ref'])
    run_id, run_attempt = os.environ['GITHUB_RUN_ID'], os.environ['GITHUB_RUN_ATTEMPT']
    linux_build = os.environ.get('FONE_MCU_LINUX_BUILD')
    return {
        'schema': 3,
        'request_id': f'mcu-{run_id}-{run_attempt}',
        'run_id': int(run_id),
        'run_attempt': int(run_attempt),
        'pr_number': pull_request['number'],
        'firmware_commit': pull_request['head']['sha'],
        'source_sha': os.environ['GITHUB_SHA'],
        'uf2_url': uf2_url,
        'table_url': table_url,
        # Without a pinned build the stand keeps the Linux it already has.
        'linux_build_number': int(linux_build) if linux_build else None,
        'linux_channel': os.environ.get('FONE_MCU_LINUX_CHANNEL') or 'nightly',
    }


def start_remote_run(test_request):
    """Start the test workflow and return the ID of its run."""
    workflow = required_env('FONE_SYSTEM_TESTS_WORKFLOW')
    if workflow not in REQUEST_INPUT_BY_WORKFLOW:
        raise ValueError('Unsupported FONE_SYSTEM_TESTS_WORKFLOW')
    response = system_tests_api(f'/actions/workflows/{workflow}/dispatches', {
        'ref': os.environ.get('FONE_SYSTEM_TESTS_REF') or 'main',
        'inputs': {REQUEST_INPUT_BY_WORKFLOW[workflow]: json.dumps(test_request)},
        'return_run_details': True,
    })
    run_id = response.get('workflow_run_id') if isinstance(response, dict) else None
    if type(run_id) is not int:
        raise ValueError('Dispatch returned no run ID')
    return run_id


def wait_for_remote_run(run_id):
    """Poll the run until it completes and return its final description."""
    deadline = time.monotonic() + REMOTE_RUN_TIMEOUT_S
    while True:
        remote_run = system_tests_api(f'/actions/runs/{run_id}')
        if remote_run['status'] == 'completed':
            return remote_run
        if time.monotonic() >= deadline:
            raise TimeoutError('Timed out waiting for the MCU tests')
        time.sleep(POLL_INTERVAL_S)


def cancel_remote_run(run_id):
    try:
        system_tests_api(f'/actions/runs/{run_id}/cancel', {}, timeout=2)
    except OSError:
        write_summary('Remote cancellation could not be confirmed; the system job has its own timeout.')


def test_firmware():
    test_request = build_test_request()
    write_summary(f"MCU tests requested for PR #{test_request['pr_number']}, `{test_request['firmware_commit']}`")
    run_id = start_remote_run(test_request)
    run_url = f"https://github.com/{required_env('FONE_SYSTEM_TESTS_REPOSITORY')}/actions/runs/{run_id}"
    write_summary(f'[System test run]({run_url}) · [Reports and diagnostics]({run_url}#artifacts)')
    try:
        remote_run = wait_for_remote_run(run_id)
    except BaseException:
        # Timeout, lost connection or a cancelled job: free the stand.
        cancel_remote_run(run_id)
        raise
    reports_url = required_env('FONE_SYSTEM_TESTS_REPORTS_URL').rstrip('/')
    write_summary(f"MCU tests: **{remote_run['conclusion']}** — [run]({run_url}) · "
                  f"[Allure report]({reports_url}/{run_id}/{remote_run['run_attempt']}/index.html)")
    # The remote run succeeds only if every selected system and unit test passed.
    if remote_run['conclusion'] != 'success':
        raise ValueError('MCU tests did not pass')


def exit_on_signal(signum, _frame):
    # Raised inside test_firmware(), so a cancelled job still cancels the remote run.
    raise SystemExit(128 + signum)


def main():
    signal.signal(signal.SIGTERM, exit_on_signal)
    try:
        test_firmware()
        return 0
    except (OSError, ValueError) as error:
        write_summary('MCU tests failed: ' + str(error))
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
