#!/usr/bin/env python3
"""Reviewed, deterministic 7-file RC2 merge resolution. Never use as a generic merge strategy."""
from pathlib import Path
import re

MARKER = re.compile(r'^<<<<<<< HEAD\n(.*?)^=======\n(.*?)^>>>>>>> [^\n]+\n', re.M | re.S)

def resolve(path, decisions, post=None):
    file = Path(path)
    source = file.read_text(encoding="utf-8")
    matches = list(MARKER.finditer(source))
    assert len(matches) == len(decisions), f"{path}: expected {len(decisions)} conflicts; got {len(matches)}"
    i = iter(decisions)
    def replace(match):
        return next(i)(match.group(1), match.group(2))
    result = MARKER.sub(replace, source)
    if post is not None:
        result = post(result)
    assert "<<<<<<< HEAD" not in result and ">>>>>>> 6faeafe" not in result, path
    file.write_text(result, encoding="utf-8")
    print(f"Resolved {path}: {len(matches)} conflicts")

def includes(ours, theirs):
    assert "#include <cstdlib>" in ours and "#include <fstream>" in theirs
    return ours + theirs

def engine_vfs(ours, theirs):
    assert "mStartupScreen" in ours and "VFS::registerArchives" in theirs
    # Keep our immediate startup overlay; don't layer a second RC2 overlay over it.
    # RC2 has an optional Loading::Listener which is null for our parallel scanner.
    return ours.replace("mEncoder.get()->getStatelessEncoder());",
                        "mEncoder.get()->getStatelessEncoder(), nullptr);")

def create_api(ours, theirs):
    assert "deferUntilAttached" in ours and "uiResourceManager()" in theirs
    return ours.replace("LuaUi::Element::make(layout, menu, options)",
                        "LuaUi::Element::make(layout, menu, options, luaManager->uiResourceManager())")

def element_signatures(ours, theirs):
    assert "bool retain" in ours and "ResourceManager* resources" in theirs
    return """        WidgetExtension* createWidget(
            const sol::table& layout, bool isRoot, uint64_t depth, bool menu, ResourceManager* resources);
        void updateWidget(WidgetExtension* ext, const sol::table& layout, uint64_t depth, bool retain);

        std::vector<WidgetExtension*> updateContent(const std::vector<WidgetExtension*>& children,
            const sol::object& contentObj, uint64_t depth, bool retain, bool menu, ResourceManager* resources)
"""

def template_content(ours, theirs):
    assert "setTemplateChildren" in ours and "resourceManager()" in theirs
    return """            ext->setTemplateChildren(updateContent(ext->templateChildren(), content, depth, retain,
                ext->isMenu(), ext->resourceManager()), retain);
"""

def children_content(ours, theirs):
    assert "keptAttached" in ours and "resourceManager()" in theirs
    return """            ext->setChildren(updateContent(ext->children(), layout.get<sol::object>(LayoutKeys::content),
                depth, retain, ext->isMenu(), ext->resourceManager()), keptAttached);
"""

def element_fields(ours, theirs):
    assert "mChangedLayouts" in ours and "mResources" in theirs
    return """        std::vector<sol::main_table> mChangedLayouts;
        bool mRetryFullUpdate = false;
        Element(sol::table layout, bool menu, sol::optional<sol::table> options, ResourceManager* resources);
        bool mMenu;
        ResourceManager* mResources;
"""

def widget_header(ours, theirs):
    assert "LayoutUpdateScope" in ours and "ResourceManager" in theirs
    return theirs + ours

def cursor(ours, theirs):
    assert "legacyPointer" in ours and "updateCursor()" in theirs
    # RC2's updateCursor handles both registered cursors and old pointer property.
    return theirs

def data_dir(ours, theirs):
    assert "uniqueDirs.push_back" in ours and "FileSystemArchive" in theirs
    return ours

def vfs_scan(content):
    old = """            std::vector<std::unique_ptr<FileSystemArchive>> scanned(uniqueDirs.size());
            // Bound disk pressure and memory use; never mutate the VFS from workers.
            const auto workers = std::min(4u, std::max(1u, std::thread::hardware_concurrency()));
            Misc::parallelFor(uniqueDirs.size(), workers,
                [&](std::size_t i) { scanned[i] = std::make_unique<FileSystemArchive>(uniqueDirs[i]); });
            // Completion order must not change which mod wins an asset conflict.
            for (auto& archive : scanned)
                vfs->addArchive(std::move(archive));"""
    assert content.count(old) == 1
    new = """            if (listener)
            {
                // Preserve RC2's per-file progress on the UI thread.
                for (const auto& dataDir : uniqueDirs)
                    vfs->addArchive(std::make_unique<FileSystemArchive>(dataDir, listener));
            }
            else
            {
                // Preserve the custom parallel scanner with deterministic archive priority.
                std::vector<std::unique_ptr<FileSystemArchive>> scanned(uniqueDirs.size());
                const auto workers = std::min(4u, std::max(1u, std::thread::hardware_concurrency()));
                Misc::parallelFor(uniqueDirs.size(), workers,
                    [&](std::size_t i) { scanned[i] = std::make_unique<FileSystemArchive>(uniqueDirs[i]); });
                for (auto& archive : scanned)
                    vfs->addArchive(std::move(archive));
            }"""
    return content.replace(old, new)

resolve("apps/openmw/engine.cpp", [includes, engine_vfs])
resolve("apps/openmw/mwlua/uibindings.cpp", [create_api])
resolve("components/lua_ui/element.cpp", [element_signatures, template_content, children_content])
resolve("components/lua_ui/element.hpp", [element_fields])
resolve("components/lua_ui/widget.cpp", [cursor])
resolve("components/lua_ui/widget.hpp", [widget_header])
resolve("components/vfs/registerarchives.cpp", [data_dir], vfs_scan)
