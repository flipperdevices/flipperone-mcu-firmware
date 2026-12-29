"""Host test for applications/services/power/power_policy.h: USB input power stops power off."""

import shutil
import subprocess
from pathlib import Path

import pytest

POWER_DIR = Path(__file__).resolve().parents[2] / 'applications' / 'services' / 'power'

HARNESS = r'''
#include <power_policy.h>

int main(void) {
    if(power_off_action(PowerOffSourceMenu, false) != PowerOffActionProceed) return 1;
    if(power_off_action(PowerOffSourceMenu, true) != PowerOffActionAskDisconnectUsb) return 2;
    if(power_off_action(PowerOffSourceAutoOff, false) != PowerOffActionProceed) return 3;
    if(power_off_action(PowerOffSourceAutoOff, true) != PowerOffActionSkip) return 4;
    return 0;
}
'''


def test_power_off_action_with_usb_input_power(tmp_path):
    compiler = shutil.which('cc')
    if compiler is None:
        pytest.skip('no C compiler')

    source = tmp_path / 'harness.c'
    source.write_text(HARNESS)
    executable = tmp_path / 'harness'
    subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', str(POWER_DIR), str(source), '-o', str(executable)],
                   check=True)
    subprocess.run([str(executable)], check=True)
