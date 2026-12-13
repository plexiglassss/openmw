"""Compare native menu XML with its accepted pre-grouping reference."""
from copy import deepcopy
from pathlib import Path
import hashlib
import json
import subprocess
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[2]
LAYOUT = "files/data/mygui/openmw_settings_window.layout"
REFERENCE = "82dcf5a82f442c78affe08f78dac300c8d160f4a"
STOCK = "4ff261bf7c0d42a6cc06dd1ebc5d451802cff055"
# Immutable, reviewed insertion of exactly three water widgets into Video.
WATER_REFERENCE = "e5e79a872bbbc08e249fb49ecf9e793afe3f05c7"
NATIVE = ("Preferences", "Audio", "Controls", "Video", "Scripts", "Language")


def revision_bytes(revision):
    return subprocess.check_output(["git", "show", revision + ":" + LAYOUT], cwd=ROOT)


def parse(data):
    # RC1 has this redundant identical attribute; the accepted custom reference
    # already removed it. Normalize only that known parser defect for comparison.
    text = data.decode("utf-8-sig").replace(
        'name="ScriptBox" type="Widget" align="Stretch" name="ScriptBox"',
        'name="ScriptBox" type="Widget" align="Stretch"')
    return ET.fromstring(text).find("./Widget")


def canonical(node):
    return (node.tag, tuple(sorted(node.attrib.items())),
            (node.text or "").strip(), tuple(canonical(child) for child in node))


def pages(window):
    result = {}
    for page in window.find('./Widget[@name="SettingsTab"]').findall('./Widget[@type="TabItem"]'):
        caption = page.find('./Property[@key="Caption"]').get('value').strip()
        for name in NATIVE:
            if caption == "#{OMWEngine:" + name + "}":
                if name in result:
                    raise ValueError("Duplicate native page: " + name)
                result[name] = page
    if tuple(result) != NATIVE:
        raise ValueError("Native pages were removed, renamed or reordered")
    return result


def approved_video(reference, water_video):
    """Verify that the pinned extension adds only the reviewed water controls."""
    stripped = deepcopy(water_video)
    locations = [(parent, i) for parent in stripped.iter()
                 for i, child in enumerate(parent)
                 if child.get("name") == "WaterWaveHeightLabel"]
    if len(locations) != 1:
        raise ValueError("Approved water label is missing or duplicated")
    parent, i = locations[0]
    controls = list(parent)[i:i + 3]
    if (i == 0 or len(controls) != 3
            or parent[i - 1].find('./Widget[@name="WobblyShoresButton"]') is None
            or controls[0].get("type") != "AutoSizedTextBox"
            or controls[1].get("name") != "WaterWaveHeightSlider"
            or controls[1].get("type") != "ScrollBar"
            or controls[1].find('./UserString[@key="SettingName"][@value="wave height"]') is None
            or controls[2].get("type") != "HBox"
            or controls[2].find('./Widget/UserString[@key="SettingName"][@value="wave weather"]') is None):
        raise ValueError("Approved water controls have unexpected placement or bindings")
    for control in controls:
        parent.remove(control)
    if canonical(stripped) != canonical(reference):
        raise ValueError("Reviewed water extension changes pre-existing Video controls")
    # Compare candidate against the complete pinned subtree, including exact
    # control properties, placement and bindings. Nothing is stripped from it.
    return water_video


def approved_wind_video(expected_video, candidate_video):
    """Accept only the exact wind checkbox immediately after the old rain control."""
    stripped = deepcopy(candidate_video)
    matches = [(parent, i) for parent in stripped.iter()
               for i, child in enumerate(parent)
               if child.find('./Widget/UserString[@key="SettingName"][@value="wave wind"]') is not None]
    if len(matches) != 1:
        raise ValueError("Wind control is missing or duplicated")
    parent, i = matches[0]
    if i == 0 or parent[i - 1].find('./Widget/UserString[@key="SettingName"][@value="wave weather"]') is None:
        raise ValueError("Wind control is not after the rain control")
    expected = deepcopy(parent[i - 1])
    expected.find('./Widget/UserString[@key="SettingName"]').set("value", "wave wind")
    expected.find('./Widget/Property[@key="Caption"]').set("value", "#{OMWEngine:WaterWaveWind}")
    if canonical(parent[i]) != canonical(expected):
        raise ValueError("Unexpected wind control properties")
    parent.remove(parent[i])
    if canonical(stripped) != canonical(expected_video):
        raise ValueError("Wind extension changes existing Video controls")
    return candidate_video


def main():
    actual_bytes = (ROOT / LAYOUT).read_bytes()
    reference_bytes, stock_bytes = revision_bytes(REFERENCE), revision_bytes(STOCK)
    actual, reference, stock = map(parse, (actual_bytes, reference_bytes, stock_bytes))
    current_pages, reference_pages, stock_pages = map(pages, (actual, reference, stock))
    water_bytes = revision_bytes(WATER_REFERENCE)
    expected_video = approved_video(reference_pages["Video"], pages(parse(water_bytes))["Video"])
    expected_video = approved_wind_video(expected_video, current_pages["Video"])
    for name in NATIVE:
        expected = expected_video if name == "Video" else reference_pages[name]
        if canonical(current_pages[name]) != canonical(expected):
            raise ValueError("Native page differs from accepted pre-grouping layout: " + name)
        if current_pages[name].find('./UserString[@key="CustomSettingsPage"]') is not None:
            raise ValueError("Native page opted into custom grouping: " + name)
    if actual.attrib != reference.attrib:
        raise ValueError("Stock outer window attributes changed")
    actual_tabs = actual.find('./Widget[@name="SettingsTab"]')
    reference_tabs = reference.find('./Widget[@name="SettingsTab"]')
    if (actual_tabs.attrib != reference_tabs.attrib
            or [canonical(child) for child in actual_tabs if child.tag != "Widget"]
            != [canonical(child) for child in reference_tabs if child.tag != "Widget"]):
        raise ValueError("Stock tab container geometry or properties changed")
    for path in ('./Property[@key="MinSize"]', './Widget[@name="OkButton"]'):
        if canonical(actual.find(path)) != canonical(reference.find(path)):
            raise ValueError("Stock window minimum or OK control changed: " + path)
    markers = [node.get('value') for node in actual.findall('.//UserString[@key="CustomSettingsPage"]')]
    if markers != ["Gameplay", "Journal"]:
        raise ValueError("Unexpected layout pages eligible for custom grouping")
    differences = [name for name in NATIVE if canonical(reference_pages[name]) != canonical(stock_pages[name])]
    if differences != ["Controls", "Video"]:
        raise ValueError("Unexpected pre-existing stock extensions: " + repr(differences))
    report = {
        "result": "PASS", "reference": REFERENCE, "upstream_rc1": STOCK,
        "native_pages_unchanged": [name for name in NATIVE if name != "Video"],
        "approved_video_extension": {"reference": WATER_REFERENCE, "controls": ["wave height", "wave weather", "wave wind"]},
        "retained_preexisting_extensions": {"Controls": "Mod Keybindings", "Video": "Location rendering profiles"},
        "custom_layout_pages": markers,
        "sha256": {"candidate": hashlib.sha256(actual_bytes).hexdigest(),
                   "reference": hashlib.sha256(reference_bytes).hexdigest(),
                   "stock": hashlib.sha256(stock_bytes).hexdigest(),
                   "approved_water": hashlib.sha256(water_bytes).hexdigest()},
        "scope": "Source XML comparison only; native runtime tests are required separately.",
    }
    (ROOT / "stock-menu-layout.json").write_text(json.dumps(report, indent=2) + "\n")
    print("PASS: native menus, tab container, outer window and OK control preserve the accepted layout plus the exact reviewed water controls")


if __name__ == "__main__":
    main()
