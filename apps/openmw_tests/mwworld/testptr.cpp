#include "apps/openmw/mwbase/environment.hpp"
#include "apps/openmw/mwclass/npc.hpp"
#include "apps/openmw/mwworld/esmstore.hpp"
#include "apps/openmw/mwworld/livecellref.hpp"
#include "apps/openmw/mwworld/ptr.hpp"
#include "apps/openmw/mwworld/worldmodel.hpp"

#include <components/esm3/loadnpc.hpp>
#include <components/esm3/readerscache.hpp>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

namespace MWWorld
{
    namespace
    {
        using namespace testing;

        TEST(MWWorldPtrTest, toStringShouldReturnHumanReadableTextRepresentationOfPtrWithNullRef)
        {
            Ptr ptr;
            EXPECT_EQ(ptr.toString(), "null object");
        }

        TEST(MWWorldPtrTest, toStringShouldReturnHumanReadableTextRepresentationOfPtrWithDeletedRef)
        {
            MWClass::Npc::registerSelf();
            ESM::NPC npc;
            npc.blank();
            npc.mId = ESM::RefId::stringRefId("Player");
            ESMStore store;
            store.insert(npc);
            ESM::CellRef cellRef;
            cellRef.blank();
            cellRef.mRefID = npc.mId;
            cellRef.mRefNum = ESM::RefNum{ .mIndex = 0x2a, .mContentFile = 0xd };
            LiveCellRef<ESM::NPC> liveCellRef(cellRef, &npc);
            liveCellRef.mData.setDeletedByContentFile(true);
            Ptr ptr(&liveCellRef);
            EXPECT_THAT(ptr.toString(), StrCaseEq("deleted object0xd00002a (NPC, \"player\")"));
        }

        TEST(MWWorldPtrTest, toStringShouldReturnHumanReadableTextRepresentationOfPtr)
        {
            MWClass::Npc::registerSelf();
            ESM::NPC npc;
            npc.blank();
            npc.mId = ESM::RefId::stringRefId("Player");
            ESMStore store;
            store.insert(npc);
            ESM::CellRef cellRef;
            cellRef.blank();
            cellRef.mRefID = npc.mId;
            cellRef.mRefNum = ESM::RefNum{ .mIndex = 0x2a, .mContentFile = 0xd };
            LiveCellRef<ESM::NPC> liveCellRef(cellRef, &npc);
            Ptr ptr(&liveCellRef);
            EXPECT_THAT(ptr.toString(), StrCaseEq("object0xd00002a (NPC, \"player\")"));
        }

        TEST(MWWorldPtrTest, underlyingLiveCellRefShouldBeDeregisteredOnDestruction)
        {
            MWClass::Npc::registerSelf();
            ESM::NPC npc;
            npc.blank();
            npc.mId = ESM::RefId::stringRefId("Player");
            ESMStore store;
            store.insert(npc);
            ESM::ReadersCache readersCache;
            WorldModel worldModel(store, readersCache);
            ESM::CellRef cellRef;
            cellRef.blank();
            cellRef.mRefID = npc.mId;
            cellRef.mRefNum = ESM::FormId{ .mIndex = 0x2a, .mContentFile = 0xd };
            {
                LiveCellRef<ESM::NPC> liveCellRef(cellRef, &npc);
                Ptr ptr(&liveCellRef);
                worldModel.registerPtr(ptr);
                ASSERT_EQ(worldModel.getPtr(cellRef.mRefNum), ptr);
            }
            EXPECT_EQ(worldModel.getPtr(cellRef.mRefNum), Ptr());
        }

        struct MWWorldSafePtrTest : Test
        {
            MWBase::Environment mEnvironment;
            ESMStore mStore;
            ESM::ReadersCache mReaders;
            WorldModel mWorld{ mStore, mReaders };
            ESM::NPC mNpc;
            ESM::CellRef mRef;

            void SetUp() override
            {
                MWClass::Npc::registerSelf();
                mEnvironment.setWorldModel(mWorld);
                mNpc.blank();
                mNpc.mId = ESM::RefId::stringRefId("safe_ptr_npc");
                mRef.blank();
                mRef.mRefID = mNpc.mId;
            }
        };

        TEST_F(MWWorldSafePtrTest, unsetRefNumDoesNotCacheAnUnregisteredObject)
        {
            SafePtr safe;
            const auto revision = mWorld.getPtrRegistryRevision();
            {
                LiveCellRef<ESM::NPC> live(mRef, &mNpc);
                safe = SafePtr(Ptr(&live));
                EXPECT_FALSE(safe.id().isSet());
                EXPECT_TRUE(safe.ptrOrEmpty().isEmpty());
            }
            // No registration occurred, so destruction cannot invalidate a cached pointer by revision.
            EXPECT_EQ(mWorld.getPtrRegistryRevision(), revision);
            EXPECT_TRUE(safe.ptrOrEmpty().isEmpty());
            EXPECT_THAT(safe.toString(), HasSubstr("(not found)"));
        }

        TEST_F(MWWorldSafePtrTest, registeredObjectRemainsUsableUntilDestroyed)
        {
            SafePtr safe;
            {
                LiveCellRef<ESM::NPC> live(mRef, &mNpc);
                Ptr ptr(&live);
                mWorld.registerPtr(ptr);
                safe = SafePtr(ptr);
                EXPECT_TRUE(safe.id().isSet());
                EXPECT_EQ(safe.ptrOrEmpty(), ptr);
            }
            EXPECT_TRUE(safe.ptrOrEmpty().isEmpty());
        }
    }
}
