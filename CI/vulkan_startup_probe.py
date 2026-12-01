"""Active but unplaced records must not cause global model loads at startup."""

import math
import re
import struct
from pathlib import Path


PLUGIN = 'startup-unplaced-models.omwaddon'
MODEL_COUNT = 256


def write_fixture(root: Path):
    models = root / 'meshes' / 'startup-unplaced-probe'
    models.mkdir(parents=True, exist_ok=False)

    def subrecord(name, data):
        return struct.pack('<4sI', name, len(data)) + data

    def record(name, data):
        return struct.pack('<4sIII', name, len(data), 0, 0) + data

    header = struct.pack('<fI32s256sI', 1.3, 0, b'OpenMW regression',
                         b'Unplaced records must not load their invalid model assets.', MODEL_COUNT)
    records = [record(b'TES3', subrecord(b'HEDR', header))]
    paths = []
    for index in range(MODEL_COUNT):
        path = models / f'probe-{index:04d}.nif'
        # These deliberately invalid assets must stay unread. An eager scan
        # of effective record models will load them and emit model errors.
        path.write_bytes(b'INVALID UNPLACED STARTUP PROBE\n' + str(index).encode('ascii'))
        paths.append(path)
        records.append(record(b'STAT',
            subrecord(b'NAME', f'__startup_unplaced_probe_{index:04d}\0'.encode('ascii'))
            + subrecord(b'MODL', f'startup-unplaced-probe\\probe-{index:04d}.nif\0'.encode('ascii'))))
    plugin = root / PLUGIN
    plugin.write_bytes(b''.join(records))
    return [plugin, *paths]


def inspect_log(stdout):
    errors = []
    if f'Loading content file {PLUGIN}' not in stdout:
        errors.append('Active unplaced-model regression plugin was not loaded')
    if re.search(r'(?:meshes[/\\])?startup-unplaced-probe[/\\]probe-\d+\.nif', stdout):
        errors.append('A deliberately invalid unplaced model was requested')
    if re.search(r'(?:Scanned \d+ models|Prepared \d+ models|Material discovery reused|Replayed \d+ material pipelines)', stdout):
        errors.append('Exhaustive model discovery or global catalog replay ran during gameplay startup')
    phases = []
    for line in stdout.splitlines():
        if 'Vulkan startup preparation:' not in line:
            continue
        m = re.search(r'Vulkan startup preparation: modelsScanned=(\d+) pipelines=(\d+) elapsedMs=([0-9.eE+-]+)', line)
        try:
            elapsed = float(m.group(3)) if m else -1
        except ValueError:
            elapsed = -1
        if not m or not math.isfinite(elapsed) or elapsed < 0:
            errors.append('Invalid Vulkan startup timing record')
            continue
        phases.append(dict(models_scanned=int(m.group(1)), pipelines=int(m.group(2)), elapsed_ms=elapsed))
    if not phases or any(phase['models_scanned'] != 0 for phase in phases):
        errors.append('Bounded Vulkan startup preparation did not finish')
    return errors, {'active_unplaced_records': MODEL_COUNT, 'invalid_unplaced_assets': MODEL_COUNT,
                    'startup_phases': phases,
                    'scope': 'Real active plugin with deliberately invalid, unplaced models; '
                             'game movement/save/load and visible scene checks are recorded separately.'}


def observed_timings(stdout):
    """Log-clock intervals, separately from process wall time and GPU timings."""
    first = None
    result = {}
    markers = {'Vulkan host first player update': 'boot_to_first_player_update_ms',
               'Vulkan host movement passed:': 'boot_to_verified_movement_ms',
               'Vulkan host save/load passed': 'boot_to_verified_save_load_ms'}
    for line in stdout.splitlines():
        stamp = re.match(r'\[(\d{2}):(\d{2}):(\d{2})\.(\d{3}) ', line)
        if not stamp:
            continue
        hour, minute, second, millisecond = map(int, stamp.groups())
        current = ((hour * 60 + minute) * 60 + second) * 1000 + millisecond
        if first is None:
            first = current
        elapsed = current - first
        if elapsed < -12 * 60 * 60 * 1000:
            elapsed += 24 * 60 * 60 * 1000
        for marker, key in markers.items():
            if marker in line and key not in result:
                result[key] = elapsed
    return result
