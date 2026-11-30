"""Require executed Windows tests for detached preparation and Lua setup parity."""
import argparse
from pathlib import Path
import hashlib
import json
import xml.etree.ElementTree as ET

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--root', type=Path, default=Path(__file__).resolve().parents[2])
root = parser.parse_args().root.resolve()

# Exact accepted RC1 identities plus the reviewed renderer additions.
CANONICAL_SHADER_TESTS = {
    'get_program_with_null_vertex_shader_does_not_dereference',
    'get_shader_should_expand_loop',
    'get_shader_should_fail_on_absent_template_parameter_in_multi_line_comments',
    'get_shader_should_fail_on_absent_template_parameters_in_single_line_comments',
    'get_shader_should_not_change_source_without_template_parameters',
    'get_shader_should_replace_defines',
    'get_shader_should_replace_includes_with_content',
    'get_shader_should_replace_loops_with_conditions',
    'get_shader_with_empty_content_should_succeed',
    'global_defines_invalidate_existing_compile_readiness',
    'graphics_release_and_template_changes_invalidate_compile_readiness',
    'hot_reload_invalidates_existing_compile_readiness',
}
VULKAN_SHADER_ADDITIONS = {
    'accepts_single_shader',
    'profile_include_defines_vertex_builtins',
    'profile_include_guard_wraps_every_copy',
    'reloads_without_baking_defines',
    'unified_source_appends_a_shared_module_once',
    'unified_source_appends_the_linked_modules',
    'unified_source_numbers_module_files_apart',
}
SHADER_TESTS = CANONICAL_SHADER_TESTS | VULKAN_SHADER_ADDITIONS

requirements = {
    'components-tests.xml': {'SceneInstanceCacheTest': 6, 'InstancePreparation': 3,
                             'WorkQueueCancellation': 3, 'CellPackagesTest': 4,
                             'AsyncPreparation': 17, 'LuaScriptCache': 7,
                             'StreamingLookAhead': 4, 'CompileReadiness': 3,
                             'SceneryCoverage': 6, 'NextGridPreparation': 2,
                             'CompileReadinessCache': 5, 'ShaderManagerTest': len(SHADER_TESTS),
                             'CostAwarePreload': 5},
    'cell-packages-legacy.xml': {'CellPackagesTest': 4},
    'openmw-tests.xml': {'PreloadDependenciesTest': 13},
}
files = {}
for name, expected in requirements.items():
    path = root / name
    tree = ET.parse(path)
    counts = {suite: 0 for suite in expected}
    actual_scene_manager = False
    shader_names = set()
    for case in tree.iter('testcase'):
        suite = case.get('classname')
        scene_manager = (suite == 'ResourceResourceSystem'
                         and case.get('name') == 'preparedInstanceIsConsumedOnceAndSettingsInvalidateIt')
        if suite in expected or scene_manager:
            assert case.get('status') == 'run' and case.get('result') == 'completed', case.attrib
            assert all(case.find(tag) is None for tag in ('failure', 'error', 'skipped')), case.attrib
            if suite == 'ShaderManagerTest':
                assert case.get('name') not in shader_names, 'Duplicate shader test identity'
                shader_names.add(case.get('name'))
            if suite in counts:
                counts[suite] += 1
            actual_scene_manager |= scene_manager
    assert counts == expected, (name, counts, expected)
    if name == 'components-tests.xml':
        assert actual_scene_manager, 'Missing executed SceneManager integration regression'
        assert shader_names == SHADER_TESTS, (shader_names, SHADER_TESTS)
    files[name] = {'sha256': hashlib.sha256(path.read_bytes()).hexdigest(),
                   'tests': counts, 'scene_manager_integration': actual_scene_manager, 'shader_test_identities': sorted(shader_names)}
output = {'result': 'PASS', 'files': files, 'in_game_measured': False}
(root / 'cell-streaming-tests.json').write_text(json.dumps(output, indent=2) + '\n')
print('PASS: cell preparation, ownership, cancellation, clone budget and Lua isolation/parity tests executed.')
