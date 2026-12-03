# Testing

## On-device unit tests

The firmware's unit tests (`applications/debug/unit_test_app`) run on a real device only, driven over its console. CI does not drive them from this repository: it asks a stand in `flipperdevices/flipperone-system-testing` to run them, as [The CI stand](#the-ci-stand) describes.

On your own device, run `unit_tests` in the MCU console. A leased stand (they exist only on the system tests' runners) can be driven from here, with `scripts/testops.py`:

```shell
python3 scripts/testops.py sanity --commit <sha> --target <target>   # the running build is <sha>
python3 scripts/testops.py unit-tests                                # runs the unit_tests command
```

- Register every test in the suite's list; a test missing from it never runs.
- The run fails when the heap leaked, so each test frees what it allocates.
- `testops.py` matches the command's prompt and status line: renaming the command or changing its output breaks the script until it changes too.

### The CI stand

[build.yml](../.github/workflows/build.yml) dispatches `pr-mcu-smoke.yml` in [`flipperdevices/flipperone-system-testing`](https://github.com/flipperdevices/flipperone-system-testing) through [mcu-system-smoke.yml](../.github/workflows/mcu-system-smoke.yml), and `scripts/system_smoke.py` sends the request and waits for the run. The request names both the run's firmware artifact and the published download URLs: the artifact is the reliable source, the URLs are what the stand fetches until it reads artifacts. `MCU_PR_TEST_TOKEN` needs Actions read on this repository for either. A fork in another repository needs these settings:

| Name | Kind | Value |
| --- | --- | --- |
| `FONE_MCU_SYSTEM_TARGET` | variable | Board the stand has; `f2` when unset |
| `FONE_MCU_FIRMWARE_URL` | variable | Root the build is published under, without the branch; the public update server when unset |
| `FONE_SYSTEM_TESTS_REPOSITORY` | variable | `owner/repo` of the system tests; no default |
| `FONE_SYSTEM_TESTS_REPORTS_URL` | variable | Root of the Allure reports; no default |
| `FONE_SYSTEM_TESTS_WORKFLOW` | variable | `pr-mcu-smoke.yml` or `nightly-mcu.yml`; no default |
| `FONE_SYSTEM_TESTS_REF` | variable | Ref of the system tests to run; `main` when unset |
| `FONE_MCU_LINUX_BUILD` | variable | Linux build to pin; the stand keeps its own when unset |
| `FONE_MCU_LINUX_CHANNEL` | variable | Linux channel; `nightly` when unset |
| `MCU_PR_TEST_TOKEN` | secret | Dispatches the run and reads it back |

Without them the required `build` check fails on every pull request, because the smoke job cannot dispatch.

Because the stand downloads the build from the update server, that server gates the check as well: an upload the indexer rejects, or a download that is not served yet, fails the pull request for a reason outside it. The published name carries the commit, so the stand never tests a stale file silently.

## Host tests

These need no device and no firmware build:

| Suite | Command | Needs |
| --- | --- | --- |
| Agent tools and the `scripts/flipperone` library | `python3 -m pytest scripts/flipperone/tests scripts/agent_tools/tests scripts/tests -q` | `scripts/requirements-test.txt` |
| Toolchain scripts | `python3 -m pytest scripts/toolchain/tests -q` | pytest |
