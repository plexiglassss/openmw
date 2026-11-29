#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate original tiny NIF/TGA/DDS/BSA fixtures; no Bethesda assets are used."""

from pathlib import Path
import struct


def packed(fmt, *values):
    return struct.pack("<" + fmt, *values)


def string(value):
    raw = value.encode("ascii")
    return packed("I", len(raw)) + raw


def refs(values):
    return packed("I", len(values)) + b"".join(packed("i", value) for value in values)


def object_net(name):
    return string(name) + packed("ii", -1, -1)


def av_object(name, *, flags=0, position=(0, 0, 0), scale=1, properties=()):
    return (object_net(name) + packed("H3f", flags, *position)
            + packed("9f", 1, 0, 0, 0, 1, 0, 0, 0, 1)
            + packed("f3f", scale, 0, 0, 0) + refs(properties) + packed("I", 0))


def nif(*, strips=False, bad_index=False, billboard=False, cycle=False,
        alpha=False, missing_texture=False, nonfinite=False, tint=False):
    root = av_object("Root", position=(1000, 1000, 1000)) + refs([1]) + refs([])
    properties = [4, 6] + ([8] if alpha else [])
    group = (av_object("Translated parent", position=(3, 4, 2), scale=2, properties=properties)
             + refs([1] if cycle else [2, 7]) + refs([]))
    shape = av_object("Visible quad") + packed("ii", 3, -1)
    positions = [(float("nan") if nonfinite else -1, 0, -1), (1, 0, -1), (1, 0, 1), (-1, 0, 1)]
    data = packed("HI", 4, 1) + b"".join(packed("3f", *p) for p in positions)
    data += packed("I", 1) + packed("12f", *([0, -1, 0] * 4))
    data += packed("4fI", 0, 0, 0, 2, 1)
    data += packed("16f", *([0.5 if tint else 1, 1, 1, 1] * 4))
    data += packed("HI8fH", 1, 1, 0, 1, 1, 1, 1, 0, 0, 0, 2)
    if strips:
        data += packed("HH4H", 1, 4, 0, 1, 3, 2)
    else:
        data += packed("I6HH", 6, 0, 1, 2, 0, 2, 99 if bad_index else 3, 0)
    # One base texture, nearest sampling, repeat wrapping, UV set 0.
    texturing = object_net("Base texture") + packed("HII", 0, 2, 1) + packed("IiIII", 1, 5, 3, 0, 0) + bytes(6)
    # Texture descriptor's final 6 bytes are the PS2 filter settings and an unknown field.
    source = (object_net("External texture") + packed("B", 1)
              + string("Fixture/Missing.TGA" if missing_texture else "Fixture/Checker.TGA")
              + packed("IIIB", 0, 0, 0, 1))
    material = object_net("Material") + packed("H", 0)
    material += packed("14f", 1, 1, 1, 1, 0.5 if tint else 1, 1, 0, 0, 0, 0, 0, 0, 0, 1)
    hidden = av_object("Hidden quad", flags=1, position=(100, 0, 0)) + packed("ii", 3, -1)
    records = [
        ("NiNode", root), ("NiBillboardNode" if billboard else "NiNode", group),
        ("NiTriStrips" if strips else "NiTriShape", shape),
        ("NiTriStripsData" if strips else "NiTriShapeData", data),
        ("NiTexturingProperty", texturing), ("NiSourceTexture", source),
        ("NiMaterialProperty", material), ("NiTriStrips" if strips else "NiTriShape", hidden),
    ]
    if alpha:
        records.append(("NiAlphaProperty", object_net("Alpha") + packed("HB", 1, 0)))
    return (b"NetImmerse File Format, Version 4.0.0.2\n" + packed("II", 0x04000002, len(records))
            + b"".join(string(kind) + payload for kind, payload in records) + refs([0]))


COLORS = [(255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 0)]


def tga(colors=COLORS):
    header = bytearray(18)
    header[2] = 2
    header[12:16] = packed("HH", 2, 2)
    header[16] = 24
    header[17] = 0x20  # Explicit top-left origin.
    return bytes(header) + bytes(channel for r, g, b in colors for channel in (b, g, r))


def dds(colors):
    # DDS_HEADER plus a 32-bit uncompressed RGBA DDS_PIXELFORMAT.
    header = [124, 0x100F, 2, 2, 8, 0, 0] + [0] * 11
    header += [32, 0x41, 0, 32, 0xFF, 0xFF00, 0xFF0000, 0xFF000000]
    header += [0x1000, 0, 0, 0, 0]
    return b"DDS " + packed("31I", *header) + bytes(c for rgb in colors for c in (*rgb, 255))


def dxt1():
    # Four solid 4x4 S3TC blocks form an 8x8 red/green/blue/yellow image.
    header = [124, 0x81007, 8, 8, 32, 0, 0] + [0] * 11
    header += [32, 4, 0x31545844, 0, 0, 0, 0, 0]
    header += [0x1000, 0, 0, 0, 0]
    blocks = b"".join(packed("HHI", color, 0, 0) for color in [0xF800, 0x07E0, 0x001F, 0xFFE0])
    return b"DDS " + packed("31I", *header) + blocks


def bsa(files):
    names = bytearray()
    offsets = []
    data = bytearray()
    sizes = bytearray()
    for name, content in files.items():
        offsets.append(len(names))
        names.extend(name.encode("ascii") + b"\0")
        sizes.extend(packed("II", len(content), len(data)))
        data.extend(content)
    count = len(files)
    directory = sizes + packed("I" * count, *offsets) + names
    return packed("III", 0x100, len(directory), count) + directory + bytes(8 * count) + data


def generate(root: Path):
    base = root / "base"
    (base / "meshes").mkdir(parents=True, exist_ok=True)
    (base / "textures" / "fixture").mkdir(parents=True, exist_ok=True)
    (base / "textures" / "fixture" / "checker.tga").write_bytes(tga())
    names = {"fixture": {}, "strips": {"strips": True}, "bad-index": {"bad_index": True},
             "billboard": {"billboard": True}, "cycle": {"cycle": True}, "alpha": {"alpha": True},
             "missing": {"missing_texture": True}, "nonfinite": {"nonfinite": True}, "tint": {"tint": True}}
    for name, options in names.items():
        (base / "meshes" / (name + ".nif")).write_bytes(nif(**options))
    (base / "meshes" / "truncated.nif").write_bytes(nif()[:-20])
    override = root / "override" / "Textures" / "Fixture"
    override.mkdir(parents=True, exist_ok=True)
    (override / "CHECKER.TGA").write_bytes(tga([(255, 0, 255)] * 4))
    dds_root = root / "dds" / "textures" / "fixture"
    dds_root.mkdir(parents=True, exist_ok=True)
    (dds_root / "checker.dds").write_bytes(dds([(0, 255, 255)] * 4))
    compressed = root / "compressed" / "textures" / "fixture"
    compressed.mkdir(parents=True, exist_ok=True)
    (compressed / "checker.dds").write_bytes(dxt1())
    (root / "fixture.bsa").write_bytes(bsa({"meshes\\fixture.nif": nif(),
        "textures\\fixture\\checker.tga": tga()}))
    return base
