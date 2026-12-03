# Testing

## On-device unit tests

The firmware's unit tests (`applications/debug/unit_test_app`) run on a real device only, driven over its console. CI sends them to a self-hosted stand of `flipperdevices/flipperone-system-testing`, for the board in `vars.FONE_MCU_SYSTEM_TARGET`, from [build.yml](../.github/workflows/build.yml):

```shell
python3 scripts/testops.py sanity --commit <sha> --target f2   # the running build is <sha>
python3 scripts/testops.py unit-tests                          # runs the unit_tests command
```

Both need a leased stand (`FO_LEASE` or `/run/fo/lease.json`), which exists only on the runners of `flipperdevices/flipperone-system-testing`. On your own device, run `unit_tests` in the MCU console instead.

- Register every test in the suite's list; a test missing from it never runs.
- The run fails when the heap leaked, so each test frees what it allocates.
- `testops.py` matches the command's prompt and status line. Changing the command's name or output breaks CI unless the script changes with it.

### The CI stand

[build.yml](../.github/workflows/build.yml) dispatches `pr-mcu-smoke.yml` in [`flipperdevices/flipperone-system-testing`](https://github.com/flipperdevices/flipperone-system-testing) through [mcu-system-smoke.yml](../.github/workflows/mcu-system-smoke.yml), and `scripts/system_smoke.py` sends the request and waits for the run. A fork in another repository needs these settings:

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

## Host tests

These need no device and no firmware build:

| Suite | Command | Needs |
| --- | --- | --- |
| Agent tools and the `scripts/flipperone` library | `python3 -m pytest scripts/flipperone/tests scripts/agent_tools/tests scripts/tests -q` | `scripts/requirements-test.txt` |
| Toolchain scripts | `python3 -m pytest scripts/toolchain/tests -q` | pytest |
