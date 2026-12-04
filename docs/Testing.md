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

[build.yml](../.github/workflows/build.yml) dispatches `pr-mcu-smoke.yml` in [`flipperdevices/flipperone-system-testing`](https://github.com/flipperdevices/flipperone-system-testing) through [mcu-system-smoke.yml](../.github/workflows/mcu-system-smoke.yml), and `scripts/system_smoke.py` sends the request and waits for the run. The request names the run's firmware artifact, which is where the stand takes the images from, and the published download URL, which binds that artifact to the branch and commit. The artifact's manifest states the commit, branch, version, build type and dirty flag its build compiled in, so the stand checks the commit it is about to test against the pull request instead of reading it back out of the image; firmware from before that contract states no identity and the stand reads the commit out of the image instead. A pull request and `dev` build the debug presets, a tag builds the release ones. `MCU_PR_TEST_TOKEN` needs Actions read on this repository. These settings are what the workflows read:

| Name | Kind | Value |
| --- | --- | --- |
| `FONE_MCU_SYSTEM_TARGET` | variable | Board the stand has |
| `FONE_MCU_FIRMWARE_URL` | variable | Root the build is published under, without the branch |
| `FONE_SYSTEM_TESTS_REPOSITORY` | variable | `owner/repo` of the system tests |
| `FONE_SYSTEM_TESTS_REPORTS_URL` | variable | Root of the Allure reports |
| `FONE_SYSTEM_TESTS_WORKFLOW` | variable | Receiving workflow: `nightly-mcu.yml` until `pr-mcu-smoke.yml` is registered on the default branch |
| `FONE_SYSTEM_TESTS_REF` | variable | Ref of the system tests to run; `main` when unset |
| `FONE_MCU_LINUX_BUILD` | variable | Linux build to pin; leave it unset to keep the Linux the stand already has |
| `FONE_MCU_LINUX_CHANNEL` | variable | Linux channel; `nightly` when unset |
| `MCU_PR_TEST_TOKEN` | secret | Dispatches the run and reads it back |

The workflows read them without fallbacks, so an unset one fails the smoke job instead of quietly using another value; only the two marked "when unset" default, and they default inside `scripts/system_smoke.py`. Without them the required `build` check fails on every pull request, because the smoke job cannot dispatch.

Because the stand reads the artifact and not the update server, an indexer or CDN problem cannot fail or delay the check: a rejected upload, or a download that is not served yet, no longer reaches the stand. The artifact's `manifest.json` carries the commit, so the stand never tests a stale build.

## Host tests

These need no device and no firmware build:

| Suite | Command | Needs |
| --- | --- | --- |
| Agent tools and the `scripts/flipperone` library | `python3 -m pytest scripts/flipperone/tests scripts/agent_tools/tests scripts/tests -q` | `scripts/requirements-test.txt` |
| Toolchain scripts | `python3 -m pytest scripts/toolchain/tests -q` | pytest |
