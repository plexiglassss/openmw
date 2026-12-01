#ifndef OPENMW_ASSETAUDIT_USAGE_H
#define OPENMW_ASSETAUDIT_USAGE_H

// Read-only, native-format usage evidence. This is intentionally not a script interpreter.
#include <components/esm3/loadcell.hpp>
#include <components/esm3/loadcont.hpp>
#include <components/esm3/loadscpt.hpp>
#include <components/esm3/loadlevlist.hpp>
#include <components/esm3/effectlist.hpp>
#include <components/esm3/loadmgef.hpp>
#include <components/esm3/readerscache.hpp>
#include <components/lua/configuration.hpp>
#include <functional>

namespace AssetAudit
{
    struct Usage
    {
        using Json = Diagnostics::Json;
        using Links = std::vector<std::tuple<std::string, std::string, std::string>>;
        std::ofstream stream;
        ESM::ReadersCache readers{ 16 }, groundReaders{ 16 };
        int nextIndex = 0, nextGroundIndex = 0;
        std::size_t records = 0, references = 0, failures = 0;
        ToUTF8::Utf8Encoder& encoder;
        std::map<std::string, std::string> hashes;
        explicit Usage(const std::filesystem::path& path, ToUTF8::Utf8Encoder& e) : encoder(e)
        {
            stream.open(path, std::ios::binary);
            stream.exceptions(std::ios::failbit | std::ios::badbit);
            emit(Json().beginObject().pair("event", "header").pair("schema", "openmw-asset-usage-1").endObject());
        }
        void emit(const Json& j) { stream << j.text() << '\n'; }
        static std::string lower(std::string s) { return Misc::StringUtils::lowerCase(s); }
        void gap(const std::string& source, const std::string& reason)
        {
            ++failures;
            emit(Json().beginObject().pair("event", "gap").pair("source", source).pair("reason", reason).endObject());
        }
        void record(const std::string& type, const std::string& id, const std::string& source,
            const std::string& plugin, const std::string& space, bool deleted, const Links& links,
            const std::string& text = {}, const std::string& dialogue = {}, std::uint64_t offset = 0)
        {
            ++records;
            Json j;
            j.beginObject().pair("event", "record").pair("type", type).pair("id", lower(id))
                .pair("source", source).pair("plugin", plugin).pair("space", space).pair("deleted", deleted)
                .pair("hidden_marker", Misc::ResourceHelpers::isHiddenMarker(ESM::RefId::stringRefId(id)))
                .pair("dialogue", lower(dialogue)).key("offset").integer(offset).pair("text", text).key("links").beginArray();
            for (const auto& [kind, target, via] : links)
                if (!target.empty())
                    j.beginObject().pair("kind", kind).pair("id", lower(target)).pair("via", via).endObject();
            emit(j.endArray().endObject());
        }
        void luaConfig(const ESM::LuaScriptsCfg& cfg, const std::string& source)
        {
            for (const auto& script : cfg.mScripts)
                emit(Json().beginObject().pair("event", "lua_root").pair("source", source)
                    .pair("path", script.mScriptPath.value()).key("flags").integer(static_cast<std::uint64_t>(script.mFlags))
                    .pair("scope", "Configured script; attachment and conditions are not executed").endObject());
        }
        static std::string readText(std::istream& in)
        {
            std::ostringstream out;
            out << in.rdbuf();
            if (in.bad()) throw std::runtime_error("Input read failed");
            return out.str();
        }
        void cell(ESM::ESMReader& r, const std::string& source, const std::string& space)
        {
            ESM::Cell c;
            bool deleted = false;
            c.loadNameAndData(r, deleted);
            c.loadCell(r, false);
            const std::string cellKey = c.isExterior() ? "exterior:" + std::to_string(c.mData.mX) + "," + std::to_string(c.mData.mY)
                : "interior:" + lower(c.mName);
            emit(Json().beginObject().pair("event", "cell").pair("cell", cellKey).pair("name", c.mName)
                .pair("space", space).pair("deleted", deleted).pair("source", source)
                .pair("region", c.mRegion.toString()).endObject());
            ESM::CellRef ref;
            ESM::MovedCellRef movedRef{};
            bool refDeleted = false, moved = false;
            while (ESM::Cell::getNextRef(r, ref, refDeleted, movedRef, moved, ESM::Cell::GetNextRefMode::LoadAll))
            {
                ++references;
                const std::string destination = moved
                    ? "exterior:" + std::to_string(movedRef.mTarget[0]) + "," + std::to_string(movedRef.mTarget[1]) : cellKey;
                const std::string identity = space + ":" + std::to_string(ref.mRefNum.mContentFile) + ":" + std::to_string(ref.mRefNum.mIndex);
                emit(Json().beginObject().pair("event", "reference").pair("ref", identity).pair("id", ref.mRefID.toString())
                    .pair("cell", destination).pair("original_cell", cellKey).pair("source", source).pair("space", space)
                    .pair("deleted", refDeleted || ref.mCount == 0).pair("moved", moved)
                    .pair("key", ref.mKey.toString()).pair("trap", ref.mTrap.toString()).endObject());
            }
            if (r.hasMoreSubs()) { gap(source, "Unconsumed CELL reference fields in " + cellKey); r.skipRecord(); }
        }
        void definitions(ESM::ESMReader& r, const std::string& source, const std::string& name, const std::string& space)
        {
            std::string dialogue;
            while (r.hasMoreRecs())
            {
                auto offset = r.getFileOffset();
                const std::string type = r.getRecName().toString();
                r.getRecHeader();
                if (r.getRecordFlags() & ESM::FLAG_Ignored) { r.skipRecord(); continue; }
                if (type == "CELL") { cell(r, source, space); continue; }
                if (type == "LUAL") { ESM::LuaScriptsCfg cfg; cfg.load(r); luaConfig(cfg, source); continue; }
                if (type == "SCPT")
                {
                    ESM::Script script; bool deleted;
                    script.load(r, deleted);
                    record(type, script.mId.toString(), source, name, space, deleted, {}, script.mScriptText, {}, offset);
                    if (!deleted && script.mScriptText.empty()) gap(source, "Script source unavailable: " + script.mId.toString());
                    continue;
                }
                if (type == "LEVI" || type == "LEVC")
                {
                    ESM::LevelledListBase list; bool deleted;
                    list.load(r, type == "LEVI" ? ESM::NAME("INAM") : ESM::NAME("CNAM"), deleted);
                    Links links;
                    for (const auto& item : list.mList) links.emplace_back("object", item.mId.toString(), "leveled list (conditional)");
                    record(type, list.mId.toString(), source, name, space, deleted, links, {}, {}, offset);
                    continue;
                }
                std::string id, text;
                bool deleted = false;
                Links links;
                std::optional<std::uint32_t> numeric;
                std::array<std::int32_t, 2> landXY{};
                std::uint32_t landFlags = 0;
                std::set<std::uint16_t> palette;
                while (r.hasMoreSubs())
                {
                    r.getSubName(); const std::string sub = r.retSubName().toString();
                    if ((sub == "NAME" && type != "INFO") || (type == "INFO" && sub == "INAM"))
                        id = (type == "DIAL") ? r.getHString() : r.getRefId().toString();
                    else if (sub == "DELE") { deleted = true; r.skipHSub(); }
                    else if (((type == "MGEF" || type == "SKIL") && sub == "INDX") || (type == "LTEX" && sub == "INTV"))
                    { std::uint32_t n; r.getHT(n); numeric = n; }
                    else if (type == "LAND" && sub == "INTV") r.getHT(landXY);
                    else if (type == "LAND" && sub == "DATA") r.getHT(landFlags);
                    else if (type == "LAND" && sub == "VTEX")
                    {
                        std::array<std::uint16_t, 256> values; r.getHT(values);
                        palette.insert(values.begin(), values.end());
                    }
                    else if (sub == "NPCO" && (type == "NPC_" || type == "CREA" || type == "CONT"))
                    {
                        ESM::InventoryList inventory; inventory.add(r);
                        for (const auto& item : inventory.mList)
                            if (item.mCount) links.emplace_back("object", item.mItem.toString(), "inventory/equipment (conditional)");
                    }
                    else if (sub == "ENAM" && (type == "SPEL" || type == "ENCH" || type == "ALCH"))
                    {
                        ESM::EffectList effects; effects.add(r);
                        for (const auto& effect : effects.mList)
                            links.emplace_back("MGEF", std::to_string(ESM::MagicEffect::refIdToIndex(effect.mData.mEffectID)), "magic effect (conditional)");
                    }
                    else if (sub == "SCRI") links.emplace_back("SCPT", r.getRefId().toString(), "attached script (conditional)");
                    else if (sub == "NPCS") links.emplace_back("SPEL", r.getRefId().toString(), "spell (conditional)");
                    else if (type == "NPC_" && sub == "RNAM") links.emplace_back("RACE", r.getRefId().toString(), "race body selection (conditional)");
                    else if ((type == "NPC_" && (sub == "BNAM" || sub == "KNAM"))
                        || ((type == "ARMO" || type == "CLOT") && (sub == "BNAM" || sub == "CNAM")))
                        links.emplace_back("BODY", r.getRefId().toString(), "body part (conditional)");
                    else if (type == "BODY" && sub == "FNAM") links.emplace_back("race", r.getRefId().toString(), "race body candidate");
                    else if (sub == "ENAM" && (type == "ARMO" || type == "CLOT" || type == "WEAP" || type == "BOOK"))
                        links.emplace_back("ENCH", r.getRefId().toString(), "enchantment (conditional)");
                    else if ((type == "INFO" && sub == "BNAM") || (type == "BOOK" && sub == "TEXT")) text = r.getHString();
                    else if (type == "MGEF" && (sub == "CSND" || sub == "BSND" || sub == "HSND" || sub == "ASND"))
                        links.emplace_back("SOUN", r.getRefId().toString(), "effect sound (conditional)");
                    else if (type == "MGEF" && (sub == "CVFX" || sub == "BVFX" || sub == "HVFX" || sub == "AVFX"))
                        links.emplace_back("object", r.getRefId().toString(), "effect model (conditional)");
                    else r.skipHSub();
                }
                if (type == "LTEX" && numeric && !deleted)
                    emit(Json().beginObject().pair("event", "palette").pair("space", space).pair("source", source)
                        .key("index").integer(static_cast<std::uint64_t>(*numeric)).pair("id", id).endObject());
                if (numeric && type != "LTEX") id = std::to_string(*numeric);
                if (type == "DIAL") dialogue = id;
                if (type == "SSCR") links.emplace_back("SCPT", id, "startup script (conditional)");
                if (type == "LAND")
                {
                    id = std::to_string(landXY[0]) + "," + std::to_string(landXY[1]);
                    for (auto value : palette)
                        if (value && (landFlags & 4)) links.emplace_back("palette", source + ":" + std::to_string(value - 1), "landscape texture");
                }
                if (!id.empty()) record(type, id, source, name, space, deleted, links, text, dialogue, offset);
            }
        }
        void plugin(const std::filesystem::path& file, const std::string& name, bool ground = false)
        {
            const std::string source = Files::pathToUnicodeString(file);
            try
            {
                if (lower(file.extension().string()) == ".omwscripts")
                {
                    std::ifstream in(file, std::ios::binary); if (!in) throw std::runtime_error("Cannot read manifest");
                    ESM::LuaScriptsCfg cfg; LuaUtil::parseOMWScripts(cfg, readText(in)); luaConfig(cfg, source); return;
                }
                auto& cache = ground ? groundReaders : readers;
                auto& index = ground ? nextGroundIndex : nextIndex;
                auto item = cache.get(index); auto& r = *item;
                r.setEncoder(&encoder); r.setIndex(index++); r.open(file); r.resolveParentFileIndices(cache);
                for (auto parent : r.getParentFileIndices())
                    if (parent == r.getIndex()) throw std::runtime_error("Unresolved master; reference identities cannot be established");
                definitions(r, source, name, ground ? "groundcover" : "content");
            }
            catch (const std::exception& e) { gap(source, e.what()); }
        }
        void save(const std::filesystem::path& file)
        {
            // Supplemental candidates only: do not replace live cells with a guessed save-state reconstruction.
            const auto source = Files::pathToUnicodeString(file);
            gap(source, "Save supplement extracts persisted record IDs conservatively; it does not reconstruct deletions, dynamic definitions or Lua serialized state");
            try
            {
                ESM::ESMReader r; r.setEncoder(&encoder); r.open(file);
                while (r.hasMoreRecs())
                {
                    const auto type = r.getRecName().toString(); r.getRecHeader();
                    while (r.hasMoreSubs())
                    {
                        r.getSubName();
                        if ((type == "CSTA" || type == "PLAY") && r.retSubName() == ESM::NAME("NAME"))
                        {
                            auto id = r.getRefId().toString();
                            emit(Json().beginObject().pair("event", "save_candidate").pair("id", id).pair("source", source).endObject());
                        }
                        else r.skipHSub();
                    }
                }
            }
            catch (const std::exception& e) { gap(source, e.what()); }
        }
        void finish()
        {
            emit(Json().beginObject().pair("event", "end").key("records").integer(records)
                .key("references").integer(references).key("failures").integer(failures)
                .pair("complete_consumer_coverage", false).endObject());
            stream.flush();
        }
    };
}
#endif
