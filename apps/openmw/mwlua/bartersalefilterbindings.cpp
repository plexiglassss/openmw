#include "bartersalefilterbindings.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <stdexcept>
#include <vector>

#include <sol/sol.hpp>

namespace MWLua
{
    namespace
    {
        std::string barterString(const sol::object& value, std::string_view field)
        {
            if (value.get_type() != sol::type::string)
                throw std::runtime_error(std::format("Barter sale filter {} must be a string", field));
            std::string result = value.as<std::string>();
            if (result.empty() || result.find('\0') != std::string::npos)
                throw std::runtime_error(std::format("Barter sale filter {} must be a nonempty string without NUL", field));
            return result;
        }

        std::vector<std::string> barterStringArray(const sol::table& rule, std::string_view field)
        {
            const sol::object value = rule.raw_get<sol::object>(field);
            if (value == sol::nil)
                return {};
            if (value.get_type() != sol::type::table)
                throw std::runtime_error(std::format("Barter sale filter {} must be a string array", field));

            const sol::table array = value.as<sol::table>();
            const std::size_t size = array.size();
            std::vector<std::string> result;
            for (const auto& [key, entry] : array)
            {
                if (key.get_type() != sol::type::number)
                    throw std::runtime_error(std::format("Barter sale filter {} must be a dense string array", field));
                const double index = key.as<double>();
                if (!std::isfinite(index) || std::trunc(index) != index || index < 1 || index > static_cast<double>(size))
                    throw std::runtime_error(std::format("Barter sale filter {} must be a dense string array", field));
                result.push_back(barterString(entry, field));
            }
            if (result.size() != size)
                throw std::runtime_error(std::format("Barter sale filter {} must be a dense string array", field));
            return result;
        }

        BarterRecordIds barterRecordIds(const sol::table& rule, std::string_view field)
        {
            BarterRecordIds result;
            for (const std::string& id : barterStringArray(rule, field))
                // Lua record IDs already use the engine's text representation. Keep unknown IDs
                // intact for optional mods: deserializeText maps uninterned string IDs to empty.
                result.insert(id);
            return result;
        }

    }

    std::string readBarterSaleFilterId(const sol::object& value)
    {
        return barterString(value, "id");
    }

    BarterSaleFilter readBarterSaleFilter(const sol::table& rule)
    {
        constexpr std::array<std::string_view, 7> fields{ "itemRecordIds", "merchantTypes",
            "blockedMerchantRecordIds", "exemptMerchantRecordIds", "exemptNpcRaceIds",
            "exemptNpcFactionIds", "rejectionMessage" };
        // Reject misspellings instead of silently broadening or disabling a rule.
        for (const auto& [key, value] : rule)
        {
            if (key.get_type() != sol::type::string)
                throw std::runtime_error("Barter sale filter fields must have string names");
            const std::string name = key.as<std::string>();
            if (std::find(fields.begin(), fields.end(), name) == fields.end())
                throw std::runtime_error("Unknown barter sale filter field: " + name);
        }

        BarterSaleFilter result;
        result.mItemRecordIds = barterRecordIds(rule, "itemRecordIds");
        result.mBlockedMerchantRecordIds = barterRecordIds(rule, "blockedMerchantRecordIds");
        result.mExemptMerchantRecordIds = barterRecordIds(rule, "exemptMerchantRecordIds");
        result.mExemptNpcRaceIds = barterRecordIds(rule, "exemptNpcRaceIds");
        result.mExemptNpcFactionIds = barterRecordIds(rule, "exemptNpcFactionIds");
        for (const std::string& type : barterStringArray(rule, "merchantTypes"))
        {
            if (type == "NPC")
                result.mNpcs = true;
            else if (type == "Creature")
                result.mCreatures = true;
            else
                throw std::runtime_error("Unknown barter sale filter merchant type: " + type);
        }
        const sol::object message = rule.raw_get<sol::object>("rejectionMessage");
        if (message != sol::nil)
            result.mRejectionMessage = barterString(message, "rejectionMessage");
        return result;
    }

}
