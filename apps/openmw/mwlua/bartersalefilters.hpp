#ifndef MWLUA_BARTERSALEFILTERS_H
#define MWLUA_BARTERSALEFILTERS_H

#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>

#include <components/misc/strings/algorithm.hpp>

namespace MWLua
{
    using BarterRecordIds
        = std::unordered_set<std::string, Misc::StringUtils::CiHash, Misc::StringUtils::CiEqual>;

    struct BarterMerchant
    {
        enum class Type
        {
            Npc,
            Creature,
        };

        Type mType;
        std::string mRecordId;
        std::string mNpcRaceId;
        std::string mNpcFactionId;
    };

    // A copied, immutable rule description. It contains neither Lua callbacks nor game-object pointers.
    // Rules only veto player sales; they never grant a merchant an additional service or item category.
    struct BarterSaleFilter
    {
        BarterRecordIds mItemRecordIds;
        bool mNpcs = false;
        bool mCreatures = false;
        BarterRecordIds mBlockedMerchantRecordIds;
        BarterRecordIds mExemptMerchantRecordIds;
        BarterRecordIds mExemptNpcRaceIds;
        BarterRecordIds mExemptNpcFactionIds;
        std::string mRejectionMessage = "#{sBarterDialog4}";

        bool rejects(std::string_view itemRecordId, const BarterMerchant& merchant) const;
    };

    // Publishing a rule never changes the scene graph. Protecting the copied data also permits callers
    // from either Lua phase without executing Lua, or retaining a Lua table, in the native barter path.
    class BarterSaleFilters
    {
    public:
        void set(std::string id, BarterSaleFilter filter);
        void remove(std::string_view id);
        void clear();
        bool empty() const;
        std::optional<std::string> rejection(std::string_view itemRecordId, const BarterMerchant& merchant) const;

    private:
        mutable std::mutex mMutex;
        std::map<std::string, BarterSaleFilter, std::less<>> mFilters;
    };
}

#endif
