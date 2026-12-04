#include "apps/openmw/mwworld/cellref.hpp"

#include <components/esm3/esmreader.hpp>
#include <components/esm3/esmwriter.hpp>
#include <components/esm3/objectstate.hpp>

#include <gtest/gtest.h>

#include <memory>
#include <sstream>

namespace MWWorld
{
    namespace
    {
        struct MWWorldCellRefTest : testing::Test
        {
            ESM::CellRef mOriginal;

            void SetUp() override { mOriginal.blank(); }
        };

        TEST_F(MWWorldCellRefTest, integerChargeChangesAreIncludedInSavedState)
        {
            mOriginal.mChargeInt = 10;
            CellRef ref(mOriginal);
            ref.setCharge(10);
            EXPECT_FALSE(ref.hasChanged());
            ref.setCharge(9);
            EXPECT_TRUE(ref.hasChanged());
            ESM::ObjectState state;
            ref.writeState(state);
            EXPECT_EQ(state.mRef.mChargeInt, 9);
        }

        TEST_F(MWWorldCellRefTest, floatingChargeChangesAreIncludedInSavedState)
        {
            mOriginal.mChargeFloat = 10.5f;
            CellRef ref(mOriginal);
            ref.setChargeFloat(10.5f);
            EXPECT_FALSE(ref.hasChanged());
            ref.setChargeFloat(9.25f);
            EXPECT_TRUE(ref.hasChanged());
            ESM::ObjectState state;
            ref.writeState(state);
            EXPECT_FLOAT_EQ(state.mRef.mChargeFloat, 9.25f);
        }

        TEST_F(MWWorldCellRefTest, accumulatedChargeUseMarksThePersistedIntegerChange)
        {
            mOriginal.mChargeInt = 2;
            CellRef ref(mOriginal);
            ref.applyChargeRemainderToBeSubtracted(0.5f);
            EXPECT_EQ(ref.getCharge(), 2);
            EXPECT_FALSE(ref.hasChanged());
            ref.applyChargeRemainderToBeSubtracted(0.75f);
            EXPECT_EQ(ref.getCharge(), 1);
            EXPECT_TRUE(ref.hasChanged());
            ESM::ObjectState state;
            ref.writeState(state);
            EXPECT_EQ(state.mRef.mChargeInt, 1);
            EXPECT_FLOAT_EQ(state.mRef.mChargeIntRemainder, -0.25f);
        }

        TEST_F(MWWorldCellRefTest, changedOwnerIsIncludedInSavedState)
        {
            CellRef ref(mOriginal);
            ref.setOwner(mOriginal.mOwner);
            EXPECT_FALSE(ref.hasChanged());
            const auto owner = ESM::RefId::stringRefId("new_owner");
            ref.setOwner(owner);
            EXPECT_TRUE(ref.hasChanged());
            ESM::ObjectState state;
            ref.writeState(state);
            EXPECT_EQ(state.mRef.mOwner, owner);
        }

        TEST_F(MWWorldCellRefTest, lockingAtZeroMarksChangedEvenWhenTheLevelDoesNotChange)
        {
            CellRef ref(mOriginal);
            ref.lock(0);
            EXPECT_TRUE(ref.hasChanged());
            ESM::ObjectState state;
            ref.writeState(state);
            EXPECT_TRUE(state.mRef.mIsLocked);
            EXPECT_EQ(state.mRef.mLockLevel, 0);
        }

        TEST_F(MWWorldCellRefTest, unlockingAtZeroMarksChangedEvenWhenTheLevelDoesNotChange)
        {
            mOriginal.mIsLocked = true;
            CellRef ref(mOriginal);
            ref.unlock();
            EXPECT_TRUE(ref.hasChanged());
            ESM::ObjectState state;
            ref.writeState(state);
            EXPECT_FALSE(state.mRef.mIsLocked);
            EXPECT_EQ(state.mRef.mLockLevel, 0);
        }

        TEST_F(MWWorldCellRefTest, lockingAtTheExistingLevelLeavesUnchangedStateClean)
        {
            mOriginal.mLockLevel = 25;
            mOriginal.mIsLocked = true;
            CellRef ref(mOriginal);
            ref.lock(25);
            EXPECT_FALSE(ref.hasChanged());
            ref.unlock();
            EXPECT_FALSE(ref.isLocked());
            EXPECT_EQ(ref.getLockLevel(), -25);
            EXPECT_TRUE(ref.hasChanged());
        }

        TEST_F(MWWorldCellRefTest, keySurvivesUnlockSaveReloadAndRelock)
        {
            const auto key = ESM::RefId::stringRefId("test_key");
            mOriginal.mRefID = ESM::RefId::stringRefId("keyed_reference");
            mOriginal.mKey = key;
            mOriginal.mLockLevel = 45;
            mOriginal.mIsLocked = true;

            CellRef ref(mOriginal);
            ref.unlock();
            ASSERT_FALSE(ref.isLocked());
            ASSERT_EQ(ref.getKey(), key);

            ESM::ObjectState state;
            state.blank();
            ref.writeState(state);

            auto stream = std::make_unique<std::stringstream>();
            ESM::ESMWriter writer;
            writer.setFormatVersion(ESM::CurrentSaveGameFormatVersion);
            writer.save(*stream);
            writer.startRecord(ESM::REC_CSTA);
            state.save(writer, false);
            writer.endRecord(ESM::REC_CSTA);

            ESM::ESMReader reader;
            reader.open(std::move(stream), "unlocked-keyed-reference");
            ASSERT_EQ(reader.getRecName().toInt(), ESM::REC_CSTA);
            reader.getRecHeader();
            ESM::ObjectState loaded;
            loaded.mRef.loadId(reader, true);
            loaded.load(reader);

            CellRef restored(loaded.mRef);
            EXPECT_FALSE(restored.isLocked());
            EXPECT_EQ(restored.getKey(), key);
            restored.lock(45);
            EXPECT_TRUE(restored.isLocked());
            EXPECT_EQ(restored.getLockLevel(), 45);
            EXPECT_EQ(restored.getKey(), key);
        }
    }
}
