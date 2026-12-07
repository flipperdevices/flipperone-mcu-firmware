"""Tests for scripts/ci_presets.py: the CI build matrix."""

import pytest

import ci_presets


def presets(*entries):
    return {'configurePresets': [
        {'name': 'base', 'hidden': True, 'cacheVariables': {'CMAKE_BUILD_TYPE': 'Release'}},
        *[{'name': name, 'inherits': 'base', 'cacheVariables': variables} for name, variables in entries]]}


def test_the_matrix_names_the_build_type_of_every_preset():
    entries = ci_presets.matrix(presets(('f2-release', {'FW_TARGET': 'f2'}),
                                        ('f2-debug', {'FW_TARGET': 'f2', 'CMAKE_BUILD_TYPE': 'Debug'})), ['f2'])

    assert entries == [{'preset': 'f2-release', 'target': 'f2', 'build_type': 'release'},
                       {'preset': 'f2-debug', 'target': 'f2', 'build_type': 'debug'}]


def test_every_target_needs_both_build_types():
    with pytest.raises(ValueError, match='targets/f1 has no debug preset'):
        ci_presets.matrix(presets(('f2-release', {'FW_TARGET': 'f2'}), ('f2-debug', {'FW_TARGET': 'f2',
                                                                                    'CMAKE_BUILD_TYPE': 'Debug'}),
                                  ('f1-release', {'FW_TARGET': 'f1'})), ['f1', 'f2'])


def test_two_presets_for_one_target_and_type_fail():
    with pytest.raises(ValueError, match='several presets build f2 release'):
        ci_presets.matrix(presets(('a', {'FW_TARGET': 'f2'}), ('b', {'FW_TARGET': 'f2'}),
                                  ('f2-debug', {'FW_TARGET': 'f2', 'CMAKE_BUILD_TYPE': 'Debug'})), ['f2'])


def test_only_the_requested_build_types_are_listed():
    everything = presets(('f2-release', {'FW_TARGET': 'f2'}),
                         ('f2-debug', {'FW_TARGET': 'f2', 'CMAKE_BUILD_TYPE': 'Debug'}))

    # A branch builds both: the release one is thrown away, it only has to compile.
    assert [e['preset'] for e in ci_presets.matrix(everything, ['f2'], ['debug', 'release'])] == \
        ['f2-release', 'f2-debug']
    assert [e['preset'] for e in ci_presets.matrix(everything, ['f2'], ['release'])] == ['f2-release']
