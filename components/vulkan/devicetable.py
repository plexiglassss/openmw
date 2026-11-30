"""Writes devicetable.cpp from a Vulkan registry: devicetable.py vk.xml out."""

import sys
import xml.etree.ElementTree as ET

# Queried structs in chain order, with the extension adding each.
STRUCTS = [
    ("VkPhysicalDeviceFeatures", ""),
    ("VkPhysicalDeviceVulkan11Features", ""),
    ("VkPhysicalDeviceVulkan12Features", ""),
    ("VkPhysicalDeviceVulkan13Features", ""),
    ("VkPhysicalDeviceVulkan14Features", ""),
    ("VkPhysicalDeviceMaintenance5Features", "VK_KHR_maintenance5"),
    ("VkPhysicalDeviceHostImageCopyFeatures", "VK_EXT_host_image_copy"),
    ("VkPhysicalDeviceDynamicRenderingLocalReadFeatures", "VK_KHR_dynamic_rendering_local_read"),
    ("VkPhysicalDeviceVertexAttributeDivisorFeatures", "VK_EXT_vertex_attribute_divisor"),
    ("VkPhysicalDeviceFaultFeaturesEXT", "VK_EXT_device_fault"),
    ("VkPhysicalDevicePresentIdFeaturesKHR", "VK_KHR_present_id"),
    ("VkPhysicalDevicePresentWaitFeaturesKHR", "VK_KHR_present_wait"),
    ("VkPhysicalDeviceProperties", ""),
    ("VkPhysicalDeviceVulkan11Properties", ""),
    ("VkPhysicalDeviceVulkan12Properties", ""),
    ("VkPhysicalDeviceVulkan13Properties", ""),
    ("VkPhysicalDeviceVulkan14Properties", ""),
    ("VkPhysicalDeviceMaintenance5Properties", "VK_KHR_maintenance5"),
    ("VkPhysicalDevicePushDescriptorProperties", "VK_KHR_push_descriptor"),
    ("VkPhysicalDeviceHostImageCopyProperties", "VK_EXT_host_image_copy"),
    ("VkPhysicalDeviceVertexAttributeDivisorProperties", "VK_KHR_vertex_attribute_divisor"),
]
# Vulkan 1.0 structs are members of their query struct.
ROOTS = {"VkPhysicalDeviceFeatures": "features", "VkPhysicalDeviceProperties": "properties"}
SCALARS = {
    "VkBool32": "Bool",
    "uint8_t": "Uint8",
    "char": "Text",
    "uint32_t": "Uint32",
    "int32_t": "Int32",
    "uint64_t": "Uint64",
    "VkDeviceSize": "Uint64",
    "size_t": "Size",
    "float": "Float",
}


def vulkan(element, attribute="api"):
    value = element.get(attribute)
    return value is None or "vulkan" in value.split(",")


def need(value, what):
    if value is None:
        sys.exit(f"{sys.argv[1]} lacks {what}, which the device tables read")
    return value


registry = ET.parse(sys.argv[1]).getroot()
types = {t.get("name") or t.findtext("name"): t for t in registry.iter("type") if t.get("category") and vulkan(t)}
blocks = [(f, f.get("number")) for f in registry.findall("feature") if vulkan(f)]
blocks += [(e, None) for e in registry.findall("extensions/extension") if vulkan(e, "supported")]
tables = []


def values(enum):
    found = {}
    for element in registry.findall(f"enums[@name='{enum}']/enum"):
        if vulkan(element):
            found[element.get("name")] = element
    for block, _ in blocks:
        for require in block.iter("require"):
            for element in require.iter("enum"):
                if element.get("extends") == enum and vulkan(require) and vulkan(element):
                    found.setdefault(element.get("name"), (element, block.get("number")))
    result = []
    for name, entry in found.items():
        element, number = entry if isinstance(entry, tuple) else (entry, None)
        if element.get("alias"):
            continue
        if element.get("bitpos") is not None:
            value = 1 << int(element.get("bitpos"))
        elif element.get("offset") is not None:
            value = 1000000000 + (int(element.get("extnumber") or number) - 1) * 1000 + int(element.get("offset"))
        else:
            value = int(element.get("value"), 0)
        result.append((value, name))
    return sorted(result)


def names(enum, flags):
    entries = [(v, n) for v, n in values(enum) if not flags or (v != 0 and v & (v - 1) == 0)]
    need(entries or None, enum)
    tables.append((f"s{enum}", "NamedValue", [f'{{ {hex(v)}, "{n}" }}' for v, n in entries]))
    return f"s{enum}"


def fields(struct, query, path):
    entries = []
    members = need(types.get(struct), struct).findall("member")
    for member in members:
        name, kind = member.findtext("name"), member.findtext("type")
        if name in ("sType", "pNext") or not vulkan(member):
            continue
        need(types.get(kind) if kind not in SCALARS else kind, f"{struct}.{name}'s type {kind}")
        tail = (member.find("name").tail or "").strip()
        count = member.findtext("enum") or tail.strip("[]") or "1"
        at = f"offsetof({query}, {path}{name})"
        category = types[kind].get("category") if kind in types else None
        if (member.find("type").tail or "").strip() == "*":
            need(member.get("len") in [m.findtext("name") for m in members] or None, f"{struct}.{member.get('len')}")
            length = f"offsetof({query}, {path}{member.get('len')})"
            entries.append(f'{{ "{name}", {at}, Layouts, 1, {{}}, {names(kind, False)}, {length} }}')
        elif category == "struct":
            nested = fields(kind, query, f"{path}{name}.")
            entries.append(f'{{ "{name}", 0, Nested, 1, {nested} }}')
        elif kind in SCALARS:
            entries.append(f'{{ "{name}", {at}, {SCALARS[kind]}, {count} }}')
        elif category == "bitmask":
            bits = types[kind].get("requires") or types[kind].get("bitvalues")
            entries.append(f'{{ "{name}", {at}, Flags, 1, {{}}, {names(bits, True)} }}')
        else:
            entries.append(f'{{ "{name}", {at}, Enum, 1, {{}}, {names(kind, False)} }}')
    table = f"s{query}_{path.replace('.', '_')}"
    tables.append((table, "Field", entries))
    return table


def version(struct):
    numbers = [n for b, n in blocks if n for t in b.iter("type") if t.get("name") == struct]
    return f"VK_API_VERSION_{min(numbers).replace('.', '_')}" if numbers else "0"


infos = []
for struct, extension in STRUCTS:
    query = struct + "2" if struct in ROOTS else struct
    path = ROOTS[struct] + "." if struct in ROOTS else ""
    if struct in ROOTS:
        roots = [m.findtext("name") for m in need(types.get(query), query).findall("member")]
        need(ROOTS[struct] in roots or None, f"{query}.{ROOTS[struct]}")
    stype = need(need(types.get(query), query).find("member").get("values"), f"{query}.sType")
    features = "VkPhysicalDeviceFeatures2" in f"{query},{types[query].get('structextends')}".split(",")
    core, promoted = (version(struct), "0") if not extension else ("0", version(struct))
    infos.append(
        f'{{ "{struct}", {stype}, sizeof({query}), {fields(struct, query, path)}, {str(features).lower()}, '
        f'{core}, "{extension}", {promoted} }}'
    )
tables.append(("sStructs", "StructInfo", infos))
format1 = names("VkFormatFeatureFlagBits", True)
format2 = names("VkFormatFeatureFlagBits2", True)
extensions = sorted(e.get("name") for e, n in blocks if n is None and e.get("type") == "device")
tables.append(("sExtensions", "std::string_view", [f'"{e}"' for e in extensions]))

with open(sys.argv[2], "w") as out:
    out.write("#include <components/vulkan/devicetable.hpp>\n\n#include <array>\n#include <cstddef>\n\n")
    out.write("namespace Vulkan\n{\n    namespace\n    {\n        using enum FieldType;\n")
    written = set()
    for name, kind, entries in tables:
        if name not in written:
            written.add(name)
            out.write(f"        constexpr auto {name} = std::to_array<{kind}>({{\n")
            out.write("".join(f"            {e},\n" for e in entries) + "        });\n")
    out.write("    }\n")
    for function, kind, table in (
        ("deviceStructs", "StructInfo", "sStructs"),
        ("formatFeatureNames", "NamedValue", format1),
        ("formatFeatureNames2", "NamedValue", format2),
        ("deviceExtensionNames", "std::string_view", "sExtensions"),
    ):
        out.write(f"    std::span<const {kind}> {function}()\n    {{\n        return {table};\n    }}\n")
    out.write("}\n")
