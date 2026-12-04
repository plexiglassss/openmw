#include "apps/openmw/mwlua/bartersalefilterbindings.hpp"
#include "apps/openmw/mwlua/bartersalefilters.hpp"

#include <atomic>
#include <thread>

#include <gtest/gtest.h>
#include <sol/sol.hpp>

namespace
{
    using namespace MWLua;

    BarterMerchant npc(std::string id = "ordinary_merchant", std::string race = "ordinary_race",
        std::string faction = "ordinary_faction")
    {
        return { BarterMerchant::Type::Npc, std::move(id), std::move(race), std::move(faction) };
    }

    BarterMerchant creature(std::string id = "creature_merchant")
    {
        return { BarterMerchant::Type::Creature, std::move(id), {}, {} };
    }

    BarterSaleFilter npcRule()
    {
        BarterSaleFilter result;
        result.mItemRecordIds = { "restricted_item" };
        result.mNpcs = true;
        return result;
    }

    sol::table luaRule(sol::state& lua)
    {
        sol::table rule = lua.create_table();
        rule["itemRecordIds"] = lua.create_table_with(1, "restricted_item");
        rule["merchantTypes"] = lua.create_table_with(1, "NPC");
        return rule;
    }
}

TEST(MWLuaBarterSaleFilters, AbsentAndEmptyRulesKeepNativeBehavior)
{
    BarterSaleFilters filters;
    EXPECT_FALSE(filters.rejection("restricted_item", npc()));
    filters.set("test:empty", {});
    EXPECT_FALSE(filters.rejection("restricted_item", npc()));
    BarterSaleFilter emptyItems;
    emptyItems.mNpcs = true;
    emptyItems.mBlockedMerchantRecordIds = { "ordinary_merchant" };
    filters.set("test:empty-items", emptyItems);
    EXPECT_FALSE(filters.rejection("restricted_item", npc()));
}

TEST(MWLuaBarterSaleFilters, RestrictsOnlySelectedItemsAndMerchantTypes)
{
    BarterSaleFilters filters;
    filters.set("test:policy", npcRule());
    EXPECT_TRUE(filters.rejection("restricted_item", npc()));
    EXPECT_FALSE(filters.rejection("ordinary_item", npc()));
    EXPECT_FALSE(filters.rejection("restricted_item", creature()));
    auto filter = npcRule();
    filter.mNpcs = false;
    filter.mCreatures = true;
    filters.set("test:policy", filter);
    EXPECT_FALSE(filters.rejection("restricted_item", npc()));
    EXPECT_TRUE(filters.rejection("restricted_item", creature()));
}

TEST(MWLuaBarterSaleFilters, ExactMerchantRaceAndPrimaryFactionExceptionsAreIndependent)
{
    auto filter = npcRule();
    filter.mExemptMerchantRecordIds = { "specific_trader" };
    filter.mExemptNpcRaceIds = { "allowed_race" };
    filter.mExemptNpcFactionIds = { "allowed_faction" };
    EXPECT_FALSE(filter.rejects("restricted_item", npc("specific_trader")));
    EXPECT_FALSE(filter.rejects("restricted_item", npc("another_trader", "allowed_race")));
    EXPECT_FALSE(filter.rejects("restricted_item", npc("another_trader", "ordinary_race", "allowed_faction")));
    EXPECT_TRUE(filter.rejects("restricted_item", npc()));
    EXPECT_TRUE(filter.rejects("restricted_item", npc("specific_trader_clone")));
}

TEST(MWLuaBarterSaleFilters, RecordIdentifiersUseMorrowindCaseInsensitiveMatching)
{
    auto filter = npcRule();
    filter.mExemptMerchantRecordIds = { "Specific_Trader" };
    filter.mExemptNpcRaceIds = { "Allowed_Race" };
    filter.mExemptNpcFactionIds = { "Allowed_Faction" };
    EXPECT_TRUE(filter.rejects("RESTRICTED_ITEM", npc()));
    EXPECT_FALSE(filter.rejects("RESTRICTED_ITEM", npc("SPECIFIC_TRADER")));
    EXPECT_FALSE(filter.rejects("restricted_item", npc("another", "ALLOWED_RACE")));
    EXPECT_FALSE(filter.rejects("restricted_item", npc("another", "other", "ALLOWED_FACTION")));
}

TEST(MWLuaBarterSaleFilters, ExplicitBlocksWinOverEveryExceptionAndTypeSelection)
{
    auto filter = npcRule();
    filter.mNpcs = false;
    filter.mBlockedMerchantRecordIds = { "named_trader", "named_creature" };
    filter.mExemptMerchantRecordIds = { "named_trader", "named_creature" };
    filter.mExemptNpcRaceIds = { "allowed_race" };
    filter.mExemptNpcFactionIds = { "allowed_faction" };
    EXPECT_TRUE(filter.rejects("restricted_item", npc("named_trader", "allowed_race", "allowed_faction")));
    EXPECT_TRUE(filter.rejects("restricted_item", creature("named_creature")));
    EXPECT_FALSE(filter.rejects("ordinary_item", creature("named_creature")));
    EXPECT_FALSE(filter.rejects("restricted_item", npc("unlisted_trader")));
}

TEST(MWLuaBarterSaleFilters, NpcExemptionsNeverExemptCreatureMerchants)
{
    auto filter = npcRule();
    filter.mCreatures = true;
    filter.mExemptNpcRaceIds = { "" };
    filter.mExemptNpcFactionIds = { "" };
    EXPECT_TRUE(filter.rejects("restricted_item", creature()));
}

TEST(MWLuaBarterSaleFilters, RulesAreCopiedAndReplacingOneDoesNotChangeOtherMods)
{
    BarterSaleFilters filters;
    auto filter = npcRule();
    filters.set("test:first", filter);
    filter.mItemRecordIds.clear();
    EXPECT_TRUE(filters.rejection("restricted_item", npc()));
    filters.set("test:second", npcRule());
    filters.set("test:first", {});
    EXPECT_TRUE(filters.rejection("restricted_item", npc()));
    filters.remove("test:second");
    EXPECT_FALSE(filters.rejection("restricted_item", npc()));
}

TEST(MWLuaBarterSaleFilters, AnExemptionInOneRuleCannotOverrideAnotherVeto)
{
    BarterSaleFilters filters;
    auto exempt = npcRule();
    exempt.mExemptMerchantRecordIds = { "ordinary_merchant" };
    filters.set("test:exemption", exempt);
    filters.set("test:veto", npcRule());
    EXPECT_TRUE(filters.rejection("restricted_item", npc()));
}

TEST(MWLuaBarterSaleFilters, RemoveAndClearReleaseRestrictionsWithoutSavedState)
{
    BarterSaleFilters filters;
    filters.set("test:a", npcRule());
    filters.set("test:b", npcRule());
    filters.remove("test:missing");
    filters.remove("test:a");
    EXPECT_TRUE(filters.rejection("restricted_item", npc()));
    filters.clear();
    EXPECT_TRUE(filters.empty());
    EXPECT_FALSE(filters.rejection("restricted_item", npc()));
}

TEST(MWLuaBarterSaleFilters, RefusalMessageHasDeterministicRuleOrderAndLocalizedDefault)
{
    BarterSaleFilters filters;
    filters.set("z:policy", npcRule());
    EXPECT_EQ(filters.rejection("restricted_item", npc()), "#{sBarterDialog4}");
    auto first = npcRule();
    first.mRejectionMessage = "Specific refusal";
    filters.set("a:policy", first);
    EXPECT_EQ(filters.rejection("restricted_item", npc()), "Specific refusal");
}

TEST(MWLuaBarterSaleFilters, ConcurrentPublicationNeverExposesPartiallyReplacedRules)
{
    BarterSaleFilters filters;
    auto first = npcRule();
    first.mRejectionMessage = "first";
    auto second = npcRule();
    second.mRejectionMessage = "second";
    filters.set("test:policy", first);
    std::atomic<bool> valid{ true };
    std::thread reader([&] {
        for (int i = 0; i < 2000; ++i)
        {
            const auto message = filters.rejection("restricted_item", npc());
            if (!message || (*message != "first" && *message != "second"))
                valid = false;
        }
    });
    for (int i = 0; i < 1000; ++i)
    {
        filters.set("test:policy", second);
        filters.set("test:policy", first);
    }
    reader.join();
    EXPECT_TRUE(valid.load());
}

TEST(MWLuaBarterSaleFilters, LuaParserCopiesValidRulesAndDeduplicatesRecordIds)
{
    sol::state lua;
    sol::table rule = luaRule(lua);
    rule["itemRecordIds"] = lua.create_table_with(1, "restricted_item", 2, "RESTRICTED_ITEM");
    rule["blockedMerchantRecordIds"] = lua.create_table_with(1, "blocked_trader");
    rule["exemptMerchantRecordIds"] = lua.create_table_with(1, "allowed_trader");
    rule["exemptNpcRaceIds"] = lua.create_table_with(1, "allowed_race");
    rule["exemptNpcFactionIds"] = lua.create_table_with(1, "allowed_faction");
    rule["rejectionMessage"] = "Custom refusal";
    const auto filter = readBarterSaleFilter(rule);
    EXPECT_EQ(filter.mItemRecordIds.size(), 1u);
    EXPECT_EQ(filter.mRejectionMessage, "Custom refusal");
    rule["itemRecordIds"] = lua.create_table();
    EXPECT_TRUE(filter.rejects("restricted_item", npc()));
    EXPECT_TRUE(filter.rejects("restricted_item", npc("blocked_trader")));
    EXPECT_FALSE(filter.rejects("restricted_item", npc("allowed_trader")));
    EXPECT_FALSE(filter.rejects("restricted_item", npc("other", "allowed_race")));
    EXPECT_FALSE(filter.rejects("restricted_item", npc("other", "other", "allowed_faction")));
}

TEST(MWLuaBarterSaleFilters, UnknownOptionalModIdsStayLiteralAndNeverBecomeEmptyExemptions)
{
    sol::state lua;
    auto rule = luaRule(lua);
    rule["exemptMerchantRecordIds"] = lua.create_table_with(1, "optional_mod_merchant_not_loaded");
    rule["exemptNpcRaceIds"] = lua.create_table_with(1, "optional_mod_race_not_loaded");
    rule["exemptNpcFactionIds"] = lua.create_table_with(1, "optional_mod_faction_not_loaded");
    const auto filter = readBarterSaleFilter(rule);
    EXPECT_TRUE(filter.mItemRecordIds.contains("restricted_item"));
    EXPECT_TRUE(filter.mExemptMerchantRecordIds.contains("optional_mod_merchant_not_loaded"));
    EXPECT_TRUE(filter.mExemptNpcRaceIds.contains("optional_mod_race_not_loaded"));
    EXPECT_TRUE(filter.mExemptNpcFactionIds.contains("optional_mod_faction_not_loaded"));
    EXPECT_FALSE(filter.mExemptMerchantRecordIds.contains(""));
    EXPECT_FALSE(filter.mExemptNpcRaceIds.contains(""));
    EXPECT_FALSE(filter.mExemptNpcFactionIds.contains(""));
    EXPECT_TRUE(filter.rejects("restricted_item", npc("unrelated_merchant", "ordinary_race", "")));
    EXPECT_TRUE(filter.rejects("restricted_item", npc("unrelated_merchant", "", "")));
    EXPECT_FALSE(filter.rejects("restricted_item", npc("optional_mod_merchant_not_loaded")));
    EXPECT_FALSE(filter.rejects("restricted_item", npc("other", "optional_mod_race_not_loaded")));
    EXPECT_FALSE(filter.rejects("restricted_item", npc("other", "other", "optional_mod_faction_not_loaded")));
}

TEST(MWLuaBarterSaleFilters, LuaParserRejectsMisspellingsAndWrongScalarTypes)
{
    sol::state lua;
    auto rule = luaRule(lua);
    rule["merchanTypes"] = lua.create_table_with(1, "NPC");
    EXPECT_THROW(readBarterSaleFilter(rule), std::runtime_error);
    rule["merchanTypes"] = sol::nil;
    rule["itemRecordIds"] = "restricted_item";
    EXPECT_THROW(readBarterSaleFilter(rule), std::runtime_error);
    rule["itemRecordIds"] = lua.create_table_with(1, 7);
    EXPECT_THROW(readBarterSaleFilter(rule), std::runtime_error);
    rule["itemRecordIds"] = lua.create_table_with(1, "");
    EXPECT_THROW(readBarterSaleFilter(rule), std::runtime_error);
    rule["itemRecordIds"] = lua.create_table_with(1, std::string("bad\0id", 6));
    EXPECT_THROW(readBarterSaleFilter(rule), std::runtime_error);
}

TEST(MWLuaBarterSaleFilters, LuaParserRejectsDictionarySparseAndNonIntegralArrays)
{
    sol::state lua;
    auto rule = luaRule(lua);
    rule["itemRecordIds"] = lua.create_table_with("restricted_item", true);
    EXPECT_THROW(readBarterSaleFilter(rule), std::runtime_error);
    rule["itemRecordIds"] = lua.create_table_with(1, "one", 3, "three");
    EXPECT_THROW(readBarterSaleFilter(rule), std::runtime_error);
    rule["itemRecordIds"] = lua.create_table_with(1.5, "fraction");
    EXPECT_THROW(readBarterSaleFilter(rule), std::runtime_error);
    rule["itemRecordIds"] = lua.create_table_with(0, "zero");
    EXPECT_THROW(readBarterSaleFilter(rule), std::runtime_error);
}

TEST(MWLuaBarterSaleFilters, InvalidLuaReplacementLeavesPublishedRuleIntact)
{
    sol::state lua;
    BarterSaleFilters filters;
    filters.set("test:policy", readBarterSaleFilter(luaRule(lua)));
    auto invalid = luaRule(lua);
    invalid["merchantTypes"] = lua.create_table_with(1, "npc");
    EXPECT_THROW(filters.set("test:policy", readBarterSaleFilter(invalid)), std::runtime_error);
    EXPECT_TRUE(filters.rejection("restricted_item", npc()));
    invalid["merchantTypes"] = lua.create_table_with(1, "NPC");
    invalid["rejectionMessage"] = false;
    EXPECT_THROW(readBarterSaleFilter(invalid), std::runtime_error);
    invalid["rejectionMessage"] = "";
    EXPECT_THROW(readBarterSaleFilter(invalid), std::runtime_error);
}

TEST(MWLuaBarterSaleFilters, LuaParserAcceptsEmptyRulesAndRequiresNonemptyStringRegistrationIds)
{
    sol::state lua;
    EXPECT_FALSE(readBarterSaleFilter(lua.create_table()).rejects("restricted_item", npc()));
    EXPECT_EQ(readBarterSaleFilterId(sol::make_object(lua, "test:policy")), "test:policy");
    EXPECT_THROW(readBarterSaleFilterId(sol::make_object(lua, 1)), std::runtime_error);
    EXPECT_THROW(readBarterSaleFilterId(sol::make_object(lua, "")), std::runtime_error);
    EXPECT_THROW(readBarterSaleFilterId(sol::make_object(lua, sol::nil)), std::runtime_error);
}
