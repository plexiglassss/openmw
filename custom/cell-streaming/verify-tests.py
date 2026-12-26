"""Require executed Windows tests for detached preparation and Lua setup parity."""
from pathlib import Path
import hashlib
import json
import xml.etree.ElementTree as ET

root = Path(__file__).resolve().parents[2]
requirements = {
    'components-tests.xml': {'SceneInstanceCacheTest': 6, 'InstancePreparation': 3,
                             'WorkQueueCancellation': 3, 'CellPackagesTest': 4,
                             'AsyncPreparation': 17, 'LuaScriptCache': 7,
                             'StreamingLookAhead': 4, 'CompileReadiness': 3,
                             'SceneryCoverage': 6, 'NextGridPreparation': 2,
                             'CompileReadinessCache': 5, 'ShaderManagerTest': 13, 'WaterGeometry': 2, 'WaterShore': 2, 'WaterWind': 4, 'SwimWake': 12, 'SwimWakeQueue': 2,
                             'CostAwarePreload': 5, 'PreloadAdmissionTest': 5},
    'cell-packages-legacy.xml': {'CellPackagesTest': 4},
    'openmw-tests.xml': {'PreloadDependenciesTest': 19},
}
new_regressions = {
    'components-tests.xml': {('PreloadAdmissionTest', name) for name in (
        'RepeatedDoorRefreshCannotExcludeTheNextBorder',
        'KeepsNearerSamePriorityAndProtectsRequiredArrivals',
        'LowerPriorityHitsCannotRenewAnArrivalLease',
        'ExpiresOldRoutePriorityAndPreservesCostRetention',
        'InvalidOrReversedTimeCannotForceEviction',
    )},
    'openmw-tests.xml': {('PreloadDependenciesTest', name) for name in (
        'BodyPartPredictionMatchesRuntimeGenderFallback',
        'ShieldPredictionUsesWornPartThenGroundModel',
        'ShieldPredictionRejectsNonArmorNamedPart',
        'InitialSheathingUsesIndependentSettingsAndNestedGear',
        'EquippedGearSnapshotUsesSameDependencySelection',
        'SheathingPredictionRetainsCandidateBudget',
    )},
}
# Keep the complete existing shader suite, the new pairing test, and both
# native water geometry tests mandatory by identity, not just by count.
water_regressions = {
    ('ShaderManagerTest', name) for name in (
        'optional_shader_template_must_be_a_file_in_the_active_directory',
        'global_defines_invalidate_existing_compile_readiness',
        'graphics_release_and_template_changes_invalidate_compile_readiness',
        'hot_reload_invalidates_existing_compile_readiness',
        'get_program_with_null_vertex_shader_does_not_dereference',
        'get_shader_with_empty_content_should_succeed',
        'get_shader_should_not_change_source_without_template_parameters',
        'get_shader_should_replace_includes_with_content',
        'get_shader_should_replace_defines',
        'get_shader_should_expand_loop',
        'get_shader_should_replace_loops_with_conditions',
        'get_shader_should_fail_on_absent_template_parameters_in_single_line_comments',
        'get_shader_should_fail_on_absent_template_parameter_in_multi_line_comments',
    )
} | {
    ('WaterGeometry', 'OriginalFlatMeshRemainsUnchanged'),
    ('WaterGeometry', 'DisplacedMeshHasSharedSeamAndConsistentWinding'),
    ('WaterShore', 'ConservativeDepthPreservesOceanAndProtectsSharedBorders'),
    ('WaterShore', 'ShallowAndMalformedHeightsRespectTheActualWaterLevel'),
    ('WaterWind', 'CalmStormAndInvalidInputs'),
    ('WaterWind', 'FrameSubdivisionPreservesTimeAndStrength'),
    ('WaterWind', 'PausedAndInvalidDtLeaveStateUnchanged'),
    ('WaterWind', 'ChangingWindNeverReversesClock'),
    ('SwimWake', 'SwimmingProducesTwoTrailingImpulses'),
    ('SwimWake', 'StationaryAndBobbingDoNotTrail'),
    ('SwimWake', 'SubmergedAndTeleportResetTrail'),
    ('SwimWake', 'CooldownAndNonfiniteInputsAreSafe'),
    ('SwimWake', 'ExplicitCellTransitionReset'),
    ('SwimWake', 'WaterLevelGuardRejectsDifferentPlanes'),
    ('SwimWake', 'ZeroDurationCannotGenerateWake'),
    ('SwimWake', 'SteeringRetainsDirectionalInertia'),
    ('SwimWake', 'ReversalStartsLocalPacketWithoutOldHeading'),
    ('SwimWake', 'NoDelayedEmissionAfterStopping'),
    ('SwimWake', 'ImmediateTeleportAndLongFrameReset'),
    ('SwimWake', 'EmissionCadenceAndPairEncodingBounded'),
    ('SwimWakeQueue', 'PairCapacityAndStockPriority'),
    ('SwimWakeQueue', 'ClearAndInsufficientSpaceDropPendingPairs'),
}
files = {}
for name, expected in requirements.items():
    path = root / name
    tree = ET.parse(path)
    counts = {suite: 0 for suite in expected}
    actual_scene_manager = False
    executed_new = set()
    executed_water = set()
    for case in tree.iter('testcase'):
        suite = case.get('classname')
        scene_manager = (suite == 'ResourceResourceSystem'
                         and case.get('name') == 'preparedInstanceIsConsumedOnceAndSettingsInvalidateIt')
        if suite in expected or scene_manager:
            assert case.get('status') == 'run' and case.get('result') == 'completed', case.attrib
            assert all(case.find(tag) is None for tag in ('failure', 'skipped', 'error')), case.attrib
            if suite in counts:
                counts[suite] += 1
            actual_scene_manager |= scene_manager
            identity = (suite, case.get('name'))
            if name == 'components-tests.xml' and identity in water_regressions:
                assert identity not in executed_water, ('Duplicate shader/water regression', identity)
                executed_water.add(identity)
            if identity in new_regressions.get(name, set()):
                assert identity not in executed_new, ('Duplicate regression identity', identity)
                executed_new.add(identity)
    assert counts == expected, (name, counts, expected)
    assert executed_new == new_regressions.get(name, set()), (name, 'Missing exterior hitch regression', executed_new)
    if name == 'components-tests.xml':
        assert actual_scene_manager, 'Missing executed SceneManager integration regression'
        assert executed_water == water_regressions, ('Missing shader/water regression', water_regressions - executed_water)
    files[name] = {'sha256': hashlib.sha256(path.read_bytes()).hexdigest(),
                   'tests': counts, 'scene_manager_integration': actual_scene_manager,
                   'exterior_hitch_regressions': sorted('::'.join(case) for case in executed_new),
                   'shader_water_regressions': sorted('::'.join(case) for case in executed_water)}
output = {'result': 'PASS', 'files': files, 'in_game_measured': False}
(root / 'cell-streaming-tests.json').write_text(json.dumps(output, indent=2) + '\n')
print('PASS: cell preparation, ownership, cancellation, clone budget and Lua isolation/parity tests executed.')
