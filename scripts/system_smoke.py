#!/usr/bin/env python3
"""Run Nightly MCU for the current firmware PR."""

import json
import os
from pathlib import Path
import signal
import time
from urllib.error import HTTPError
from urllib.parse import quote
from urllib.request import Request, urlopen

# Addresses come from repository variables, see .github/workflows/mcu-system-smoke.yml.
# The receiving workflow decides the name of the input that carries the request.
REQUEST_INPUTS = {'pr-mcu-smoke.yml': 'request', 'nightly-mcu.yml': 'mcu_request'}
# The job's timeout-minutes in mcu-system-smoke.yml must stay above this.
RUN_TIMEOUT_S = 3 * 60 * 60
POLL_INTERVAL_S = 20


def setting(name):
    value = os.environ.get(name)
    if not value:
        raise ValueError(name + ' is not set')
    return value


def github(path, data=None, *, timeout=30, attempts=3):
    request = Request(
        f"https://api.github.com/repos/{setting('FONE_SYSTEM_TESTS_REPOSITORY')}{path}",
        data=json.dumps(data).encode() if data is not None else None,
        headers={
            'Authorization': 'Bearer ' + setting('MCU_PR_TEST_TOKEN'),
            'Accept': 'application/vnd.github+json',
            'Content-Type': 'application/json',
            'X-GitHub-Api-Version': '2022-11-28',
        },
    )
    if data is not None:
        attempts = 1  # Dispatch and cancellation must not be sent twice.
    for attempt in range(attempts):
        try:
            with urlopen(request, timeout=timeout) as response:
                raw = response.read()
            return json.loads(raw) if raw else None
        except OSError as error:
            retryable = not isinstance(error, HTTPError) or error.code in (404, 429, 500, 502, 503, 504)
            if not retryable or attempt + 1 == attempts:
                raise
            time.sleep(attempt + 1)


def summary(text):
    print(text, flush=True)
    with Path(os.environ['GITHUB_STEP_SUMMARY']).open('a') as stream:
        stream.write(text + '\n\n')


def make_request():
    # The receiver validates every field against the source PR and build.
    pr = json.loads(Path(os.environ['GITHUB_EVENT_PATH']).read_text())['pull_request']
    build = os.environ.get('FONE_MCU_LINUX_BUILD')
    base = setting('FONE_MCU_FIRMWARE_URL').rstrip('/') + '/' + quote(pr['head']['ref'], safe='/') + '/'
    suffix = quote(setting('MCU_SUFFIX')) + '.uf2'
    return {
        'uf2_url': base + 'flipper-one-mcu-f2-firmware-' + suffix,
        'table_url': base + 'flipper-one-mcu-partition-table-' + suffix,
        'schema': 3,
        'request_id': f"mcu-{os.environ['GITHUB_RUN_ID']}-{os.environ['GITHUB_RUN_ATTEMPT']}",
        'run_id': int(os.environ['GITHUB_RUN_ID']),
        'run_attempt': int(os.environ['GITHUB_RUN_ATTEMPT']),
        'pr_number': pr['number'],
        'firmware_commit': pr['head']['sha'],
        'source_sha': os.environ['GITHUB_SHA'],
        # Without a pinned build the stand keeps the Linux it already has.
        'linux_build_number': int(build) if build else None,
        'linux_channel': os.environ.get('FONE_MCU_LINUX_CHANNEL') or 'nightly',
    }


def run(request):
    workflow = setting('FONE_SYSTEM_TESTS_WORKFLOW')
    if workflow not in REQUEST_INPUTS:
        raise ValueError('Unsupported FONE_SYSTEM_TESTS_WORKFLOW')
    repository = setting('FONE_SYSTEM_TESTS_REPOSITORY')
    reports = setting('FONE_SYSTEM_TESTS_REPORTS_URL').rstrip('/')
    deadline = time.monotonic() + RUN_TIMEOUT_S
    summary(f"MCU system qualification requested for PR #{request['pr_number']}, `{request['firmware_commit']}`")
    response = github(f'/actions/workflows/{workflow}/dispatches', {
        'ref': os.environ.get('FONE_SYSTEM_TESTS_REF') or 'main',
        'inputs': {REQUEST_INPUTS[workflow]: json.dumps(request)}, 'return_run_details': True})
    run_id = response.get('workflow_run_id') if isinstance(response, dict) else None
    if type(run_id) is not int:
        raise ValueError('Dispatch returned no run ID')
    url = f'https://github.com/{repository}/actions/runs/{run_id}'
    summary(f'[System test run]({url}) · [Reports and diagnostics]({url}#artifacts)')
    try:
        while True:
            remote = github(f'/actions/runs/{run_id}')
            if remote['status'] == 'completed':
                break
            if time.monotonic() >= deadline:
                raise TimeoutError('Timed out waiting for MCU system qualification')
            time.sleep(POLL_INTERVAL_S)
    except BaseException:
        # Timeout, lost connection or a cancelled job: free the stand.
        try:
            github(f'/actions/runs/{run_id}/cancel', {}, timeout=2)
        except OSError:
            summary('Remote cancellation could not be confirmed; the system job has its own timeout.')
        raise
    summary(f"MCU system qualification: **{remote['conclusion']}** — [run]({url}) · "
            f"[Allure report]({reports}/{run_id}/{remote['run_attempt']}/index.html)")
    # The receiving job fails unless every selected system and unit test passed.
    if remote['conclusion'] != 'success':
        raise ValueError('MCU system qualification did not pass')


def main():
    def interrupted(signum, _frame):
        raise SystemExit(128 + signum)
    signal.signal(signal.SIGTERM, interrupted)
    try:
        run(make_request())
        return 0
    except (OSError, ValueError) as error:
        summary('MCU system qualification failed: ' + str(error))
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
