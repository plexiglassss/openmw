#include "bartersalefilters.hpp"

#include <utility>

namespace MWLua
{
    bool BarterSaleFilter::rejects(std::string_view itemRecordId, const BarterMerchant& merchant) const
    {
        if (!mItemRecordIds.contains(itemRecordId))
            return false;

        // An explicit block is stronger than every exemption, including the merchant-type selection.
        if (mBlockedMerchantRecordIds.contains(merchant.mRecordId))
            return true;

        if ((merchant.mType == BarterMerchant::Type::Npc && !mNpcs)
            || (merchant.mType == BarterMerchant::Type::Creature && !mCreatures))
            return false;

        if (mExemptMerchantRecordIds.contains(merchant.mRecordId))
            return false;

        if (merchant.mType == BarterMerchant::Type::Npc
            && (mExemptNpcRaceIds.contains(merchant.mNpcRaceId)
                || mExemptNpcFactionIds.contains(merchant.mNpcFactionId)))
            return false;

        return true;
    }

    void BarterSaleFilters::set(std::string id, BarterSaleFilter filter)
    {
        const std::lock_guard lock(mMutex);
        mFilters.insert_or_assign(std::move(id), std::move(filter));
    }

    void BarterSaleFilters::remove(std::string_view id)
    {
        const std::lock_guard lock(mMutex);
        const auto it = mFilters.find(id);
        if (it != mFilters.end())
            mFilters.erase(it);
    }

    void BarterSaleFilters::clear()
    {
        const std::lock_guard lock(mMutex);
        mFilters.clear();
    }

    bool BarterSaleFilters::empty() const
    {
        const std::lock_guard lock(mMutex);
        return mFilters.empty();
    }

    std::optional<std::string> BarterSaleFilters::rejection(
        std::string_view itemRecordId, const BarterMerchant& merchant) const
    {
        const std::lock_guard lock(mMutex);
        // Stable rule-ID order makes the refusal message deterministic when several mods veto a sale.
        for (const auto& [id, filter] : mFilters)
            if (filter.rejects(itemRecordId, merchant))
                return filter.mRejectionMessage;
        return std::nullopt;
    }
}
