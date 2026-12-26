#include "apps/openmw/mwgui/dialogueformatting.hpp"
#include "apps/openmw/mwgui/textcolours.hpp"

#include <components/settings/values.hpp>

#include <MyGUI_FontManager.h>
#include <MyGUI_ResourceManager.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <tuple>
#include <utility>

namespace MWGui
{
    namespace
    {
        using Misc::DialogueText::Category;
        using Misc::DialogueText::Context;

        class ColourTestFont final : public MyGUI::IFont
        {
        public:
            ColourTestFont(std::string_view name, float advance)
                : mLetter(0, advance, 16.f, advance)
                , mSpace(' ', 4.f, 16.f, 4.f)
            {
                setResourceName(name);
            }

            const MyGUI::GlyphInfo* getGlyphInfo(MyGUI::Char c) const override
            {
                return c == ' ' ? &mSpace : &mLetter;
            }
            MyGUI::ITexture* getTextureFont() const override { return nullptr; }
            int getDefaultHeight() const override { return 16; }

        private:
            MyGUI::GlyphInfo mLetter;
            MyGUI::GlyphInfo mSpace;
        };

        class DialogueFormattingTest : public testing::Test
        {
        protected:
            MyGUI::ResourceManager mResources;
            MyGUI::FontManager mFonts;
            ColourTestFont mFont{ "DialogueColoursTest", 8.f };
            ColourTestFont mBookFont{ "Journalbook DialogueColoursTest", 10.f };
            const int mOldFontSize = Settings::gui().mFontSize;
            const bool mOldEnabled = Settings::gui().mDialogueColouring;
            const bool mOldTheme = Settings::gui().mDialogueUseSystemColour;
            const bool mOldJournal = Settings::gui().mJournalColourNarration;
            const bool mOldKeepReplies = Settings::gui().mDialogueKeepSelectedReplies;
            const MyGUI::Colour mOldNormal = Settings::gui().mColorDialogueNormal;
            const MyGUI::Colour mOldTopic = Settings::gui().mColorDialogueTopic;
            const MyGUI::Colour mOldPlayerReply = Settings::gui().mColorDialoguePlayerReply;
            const Settings::CategorySettingVector mOldChanges = Settings::Manager::mChangedSettings;

            void SetUp() override
            {
                mResources.addResource(&mFont);
                mResources.addResource(&mBookFont);
                mFonts.setDefaultFont("DialogueColoursTest");
                Settings::gui().mFontSize.set(16);
                Settings::gui().mDialogueColouring.set(true);
                Settings::gui().mDialogueUseSystemColour.set(true);
                Settings::gui().mJournalColourNarration.set(true);
                Settings::gui().mDialogueKeepSelectedReplies.set(true);
            }

            void TearDown() override
            {
                Settings::gui().mFontSize.set(mOldFontSize);
                Settings::gui().mDialogueColouring.set(mOldEnabled);
                Settings::gui().mDialogueUseSystemColour.set(mOldTheme);
                Settings::gui().mJournalColourNarration.set(mOldJournal);
                Settings::gui().mDialogueKeepSelectedReplies.set(mOldKeepReplies);
                Settings::gui().mColorDialogueNormal.set(mOldNormal);
                Settings::gui().mColorDialogueTopic.set(mOldTopic);
                Settings::gui().mColorDialoguePlayerReply.set(mOldPlayerReply);
                Settings::Manager::mChangedSettings = mOldChanges;
                mResources.removeResource(&mBookFont);
                mResources.removeResource(&mFont);
            }

            static TextColours theme()
            {
                TextColours colours{};
                colours.normal = MyGUI::Colour(.82f, .68f, .42f);
                colours.header = MyGUI::Colour(.78f, .62f, .35f);
                colours.notify = MyGUI::Colour(.88f, .72f, .48f);
                colours.link = MyGUI::Colour(.2f, .4f, .8f);
                colours.linkOver = MyGUI::Colour(.3f, .5f, .9f);
                colours.linkPressed = MyGUI::Colour(.1f, .3f, .7f);
                colours.journalLink = MyGUI::Colour(.1f, .15f, .5f);
                colours.journalLinkOver = MyGUI::Colour(.2f, .25f, .6f);
                colours.journalLinkPressed = MyGUI::Colour(.05f, .1f, .4f);
                return colours;
            }

            static std::shared_ptr<TypesetBook> render(std::string_view text,
                const std::vector<Misc::DialogueText::Span>& spans, const std::vector<DialogueTextLink>& links,
                const DialoguePalette& palette, bool bookFont = false, int width = 1000,
                BookTypesetter::Alignment alignment = BookTypesetter::AlignLeft)
            {
                auto typesetter = BookTypesetter::create(width, 320, 16);
                typesetter->setLineAlignment(alignment);
                writeDialogueText(*typesetter, text, spans, links, palette, bookFont);
                return typesetter->complete();
            }

            static std::string visibleText(const TypesetBook& book)
            {
                std::string result;
                for (const auto& run : book.getTextRuns())
                    result.append(run.mText);
                return result;
            }
        };

        TEST_F(DialogueFormattingTest, OrdinaryDialogueKeepsActualThemeColour)
        {
            const auto colours = theme();
            const auto book = render("Take this scroll. You may need it.", {}, {}, getDialoguePalette(colours));
            ASSERT_FALSE(book->getTextRuns().empty());
            for (const auto& run : book->getTextRuns())
                EXPECT_EQ(run.mColour, colours.normal);
        }

        TEST_F(DialogueFormattingTest, SelectedTopicHeadingsHaveTheirOwnColour)
        {
            const MyGUI::Colour topicColour(.21f, .81f, .74f);
            Settings::gui().mColorDialogueTopic.set(topicColour);
            const auto colours = theme();
            for (std::string_view topic : { "Haldenshore", "latest rumors", "Île de Tel" })
            {
                SCOPED_TRACE(topic);
                auto typesetter = BookTypesetter::create(1000, 320, 16);
                writeDialogueTopic(*typesetter, topic, colours);
                writeDialogueText(*typesetter, "Reply", {}, {}, getDialoguePalette(colours));
                const auto book = typesetter->complete();
                std::string headingText;
                bool foundReply = false;
                for (const auto& run : book->getTextRuns())
                {
                    if (run.mText == "Reply")
                    {
                        foundReply = true;
                        EXPECT_EQ(run.mColour, colours.normal);
                        EXPECT_GT(run.mTop, 0);
                    }
                    else
                    {
                        headingText.append(run.mText);
                        EXPECT_EQ(run.mColour, topicColour);
                        EXPECT_EQ(run.mInteractiveId, 0);
                    }
                }
                EXPECT_EQ(headingText, topic);
                EXPECT_TRUE(foundReply);
            }
        }

        TEST_F(DialogueFormattingTest, TopicColourOptOutRestoresHeaderWithoutMovingLinks)
        {
            const MyGUI::Colour topicColour(0.f, 1.f, 1.f);
            Settings::gui().mColorDialogueTopic.set(topicColour);
            const auto colours = theme();
            const auto withHeading = [&](bool enabled) {
                Settings::gui().mDialogueColouring.set(enabled);
                auto typesetter = BookTypesetter::create(1000, 320, 16);
                writeDialogueTopic(*typesetter, "Haldenshore", colours);
                writeDialogueText(*typesetter, "Visit Balmora.", {}, std::array{ DialogueTextLink{ 6, 13, 71 } },
                    getDialoguePalette(colours));
                return typesetter->complete();
            };
            const auto coloured = withHeading(true);
            const auto original = withHeading(false);
            EXPECT_EQ(coloured->getSize(), original->getSize());
            EXPECT_EQ(visibleText(*coloured), visibleText(*original));
            const auto beforeRuns = original->getTextRuns();
            const auto afterRuns = coloured->getTextRuns();
            ASSERT_EQ(afterRuns.size(), beforeRuns.size());
            bool foundLink = false;
            for (size_t i = 0; i < beforeRuns.size(); ++i)
            {
                const auto& before = beforeRuns[i];
                const auto& after = afterRuns[i];
                EXPECT_EQ(before.mText, after.mText);
                EXPECT_EQ(std::tie(before.mLeft, before.mTop, before.mRight, before.mBottom),
                    std::tie(after.mLeft, after.mTop, after.mRight, after.mBottom));
                if (before.mText == "Haldenshore")
                {
                    EXPECT_EQ(before.mColour, colours.header);
                    EXPECT_EQ(after.mColour, topicColour);
                }
                else
                    EXPECT_EQ(before.mColour, after.mColour);
                if (after.mInteractiveId)
                {
                    foundLink = true;
                    EXPECT_EQ(after.mInteractiveId, 71);
                    EXPECT_EQ(after.mColour, colours.link);
                    EXPECT_EQ(coloured->getLinkAt((after.mLeft + after.mRight) / 2,
                                  (after.mTop + after.mBottom) / 2),
                        71);
                }
            }
            EXPECT_TRUE(foundLink);
        }

        TEST_F(DialogueFormattingTest, EmptyTopicKeepsGreetingPosition)
        {
            const auto colours = theme();
            auto typesetter = BookTypesetter::create(1000, 320, 16);
            writeDialogueTopic(*typesetter, {}, colours);
            writeDialogueText(*typesetter, "Hello.", {}, {}, getDialoguePalette(colours));
            const auto book = typesetter->complete();
            const auto original = render("Hello.", {}, {}, getDialoguePalette(colours));
            EXPECT_EQ(book->getSize(), original->getSize());
            EXPECT_EQ(visibleText(*book), visibleText(*original));
            const auto runs = book->getTextRuns();
            const auto originalRuns = original->getTextRuns();
            ASSERT_FALSE(runs.empty());
            ASSERT_FALSE(originalRuns.empty());
            EXPECT_EQ(runs.front().mTop, originalRuns.front().mTop);
            EXPECT_EQ(runs.front().mColour, colours.normal);
        }

        TEST_F(DialogueFormattingTest, SelectedRepliesKeepExactTextBeforeNpcResponseWithoutLinks)
        {
            const auto colours = theme();
            const MyGUI::Colour replyColour(.26f, .72f, .91f);
            Settings::gui().mColorDialoguePlayerReply.set(replyColour);
            const std::string reply = "[Ask about @Balmora#] Île de Tel — yes, I agree.";
            auto typesetter = BookTypesetter::create(1000, 320, 16);
            writeDialogueText(*typesetter, "Question", {}, {}, getDialoguePalette(colours));
            writeDialoguePlayerReply(*typesetter, reply, colours);
            typesetter->sectionBreak(9);
            writeDialogueText(*typesetter, "NPC response", {}, {}, getDialoguePalette(colours));
            const auto book = typesetter->complete();
            EXPECT_EQ(visibleText(*book), "Question" + reply + "NPC response");
            std::string recordedReply;
            int questionBottom = -1;
            int replyBottom = -1;
            bool foundNpcResponse = false;
            for (const auto& run : book->getTextRuns())
            {
                EXPECT_EQ(run.mInteractiveId, 0);
                EXPECT_EQ(book->getLinkAt((run.mLeft + run.mRight) / 2, (run.mTop + run.mBottom) / 2), 0);
                if (run.mText == "Question")
                {
                    EXPECT_EQ(run.mColour, colours.normal);
                    questionBottom = run.mBottom;
                }
                else if (run.mText == "NPC response")
                {
                    foundNpcResponse = true;
                    EXPECT_EQ(run.mColour, colours.normal);
                    EXPECT_GT(run.mTop, replyBottom);
                }
                else
                {
                    EXPECT_EQ(run.mColour, replyColour);
                    EXPECT_GT(run.mTop, questionBottom);
                    recordedReply.append(run.mText);
                    replyBottom = run.mBottom;
                }
            }
            EXPECT_EQ(recordedReply, reply);
            EXPECT_TRUE(foundNpcResponse);
        }

        TEST_F(DialogueFormattingTest, SelectedRepliesPreserveLocalizedWrapping)
        {
            const auto colours = theme();
            const std::string text = "Île de Tel : oui, je reviendrai demain. Ask about Balmora and the old road.";
            auto typesetter = BookTypesetter::create(160, 320, 16);
            writeDialoguePlayerReply(*typesetter, text, colours);
            const auto book = typesetter->complete();
            const auto plain = render(text, {}, {}, getDialoguePalette(colours), false, 160);
            EXPECT_EQ(book->getSize(), plain->getSize());
            EXPECT_EQ(book->pageCount(), plain->pageCount());
            EXPECT_EQ(visibleText(*book), visibleText(*plain));
            EXPECT_NE(visibleText(*book).find("Île"), std::string::npos);
            const auto runs = book->getTextRuns();
            const auto plainRuns = plain->getTextRuns();
            ASSERT_EQ(runs.size(), plainRuns.size());
            ASSERT_FALSE(runs.empty());
            EXPECT_GT(runs.back().mTop, runs.front().mTop);
            for (size_t i = 0; i < runs.size(); ++i)
            {
                EXPECT_EQ(runs[i].mText, plainRuns[i].mText);
                EXPECT_EQ(std::tie(runs[i].mLeft, runs[i].mTop, runs[i].mRight, runs[i].mBottom),
                    std::tie(plainRuns[i].mLeft, plainRuns[i].mTop, plainRuns[i].mRight, plainRuns[i].mBottom));
                EXPECT_LE(runs[i].mRight, 160);
                EXPECT_EQ(runs[i].mInteractiveId, 0);
            }
        }

        TEST_F(DialogueFormattingTest, SelectedReplyColourRefreshAndMasterOptOutKeepLayout)
        {
            const auto colours = theme();
            Settings::gui().mDialogueUseSystemColour.set(false);
            Settings::gui().mColorDialogueNormal.set(MyGUI::Colour::Green);
            const auto replyBook = [&] {
                auto typesetter = BookTypesetter::create(220, 320, 16);
                writeDialoguePlayerReply(*typesetter, "I will follow the road to Balmora.", colours);
                return typesetter->complete();
            };
            const MyGUI::Colour firstColour(.3f, .7f, .9f);
            const MyGUI::Colour secondColour(.8f, .4f, .6f);
            Settings::gui().mColorDialoguePlayerReply.set(firstColour);
            const auto first = replyBook();
            Settings::gui().mColorDialoguePlayerReply.set(secondColour);
            const auto second = replyBook();
            Settings::gui().mDialogueColouring.set(false);
            const auto disabled = replyBook();
            const auto originalRuns = first->getTextRuns();
            ASSERT_FALSE(originalRuns.empty());
            for (const auto& [book, expectedColour] : { std::pair{ first, firstColour },
                     std::pair{ second, secondColour }, std::pair{ disabled, colours.normal } })
            {
                EXPECT_EQ(book->getSize(), first->getSize());
                EXPECT_EQ(visibleText(*book), visibleText(*first));
                const auto runs = book->getTextRuns();
                ASSERT_EQ(runs.size(), originalRuns.size());
                for (size_t i = 0; i < runs.size(); ++i)
                {
                    EXPECT_EQ(runs[i].mColour, expectedColour);
                    EXPECT_EQ(runs[i].mInteractiveId, 0);
                    EXPECT_EQ(std::tie(runs[i].mLeft, runs[i].mTop, runs[i].mRight, runs[i].mBottom),
                        std::tie(originalRuns[i].mLeft, originalRuns[i].mTop,
                            originalRuns[i].mRight, originalRuns[i].mBottom));
                }
            }
        }

        TEST_F(DialogueFormattingTest, HiddenOrEmptyRepliesLeaveNoGapAndCanBeShownAgain)
        {
            const auto colours = theme();
            const auto conversation = [&](bool includeReply, std::string_view reply) {
                auto typesetter = BookTypesetter::create(1000, 320, 16);
                writeDialogueText(*typesetter, "Question", {}, {}, getDialoguePalette(colours));
                if (includeReply)
                    writeDialoguePlayerReply(*typesetter, reply, colours);
                typesetter->sectionBreak(9);
                writeDialogueText(*typesetter, "NPC response", {}, {}, getDialoguePalette(colours));
                return typesetter->complete();
            };
            const auto original = conversation(false, {});
            const auto empty = conversation(true, {});
            const auto shown = conversation(true, "Yes, I agree.");
            Settings::gui().mDialogueKeepSelectedReplies.set(false);
            const auto hidden = conversation(true, "Yes, I agree.");
            Settings::gui().mDialogueKeepSelectedReplies.set(true);
            const auto restored = conversation(true, "Yes, I agree.");
            for (const auto& [book, expected] : { std::pair{ empty, original },
                     std::pair{ hidden, original }, std::pair{ restored, shown } })
            {
                EXPECT_EQ(book->getSize(), expected->getSize());
                EXPECT_EQ(visibleText(*book), visibleText(*expected));
                const auto runs = book->getTextRuns();
                const auto expectedRuns = expected->getTextRuns();
                ASSERT_EQ(runs.size(), expectedRuns.size());
                for (size_t i = 0; i < runs.size(); ++i)
                {
                    EXPECT_EQ(runs[i].mText, expectedRuns[i].mText);
                    EXPECT_EQ(runs[i].mColour, expectedRuns[i].mColour);
                    EXPECT_EQ(std::tie(runs[i].mLeft, runs[i].mTop, runs[i].mRight, runs[i].mBottom),
                        std::tie(expectedRuns[i].mLeft, expectedRuns[i].mTop,
                            expectedRuns[i].mRight, expectedRuns[i].mBottom));
                }
            }
            EXPECT_GT(shown->getSize().second, hidden->getSize().second);
        }

        TEST_F(DialogueFormattingTest, ExplicitInventoryCategoryWorksWithLocalizedText)
        {
            const std::string text = "Un parchemin a été ajouté à votre inventaire.";
            const auto book = render(text, { { 0, text.size(), Category::Inventory } }, {},
                getDialoguePalette(theme(), true));
            ASSERT_FALSE(book->getTextRuns().empty());
            for (const auto& run : book->getTextRuns())
                EXPECT_EQ(run.mColour, Settings::gui().mColorDialogueInventory.get());
        }

        TEST_F(DialogueFormattingTest, LocalizedRemovalsUseRemovalColour)
        {
            const std::string text = "Un parchemin a été retiré de votre inventaire.";
            const auto book = render(text, { { 0, text.size(), Category::InventoryRemoval } }, {},
                getDialoguePalette(theme(), true));
            ASSERT_FALSE(book->getTextRuns().empty());
            for (const auto& run : book->getTextRuns())
                EXPECT_EQ(run.mColour, Settings::gui().mColorDialogueInventoryRemoval.get());
        }

        TEST_F(DialogueFormattingTest, PositiveZeroAndNegativeStatNoticesUseSeparateColours)
        {
            for (std::string_view text : { "Strength +5", "Strength +0", "Strength -0", "Strength -5" })
            {
                const auto spans = Misc::DialogueText::classify(text, Misc::DialogueText::Context::Dialogue);
                const auto book = render(text, spans, {}, getDialoguePalette(theme(), true));
                ASSERT_FALSE(book->getTextRuns().empty());
                const auto expected = text == "Strength -5" ? Settings::gui().mColorDialogueStatNegative.get()
                                                            : Settings::gui().mColorDialogueStat.get();
                for (const auto& run : book->getTextRuns())
                    EXPECT_EQ(run.mColour, expected);
            }
            const std::string localized = "Votre compétence a diminué à 0.";
            const auto book = render(
                localized, { { 0, localized.size(), Category::StatNegative } }, {}, getDialoguePalette(theme(), true));
            for (const auto& run : book->getTextRuns())
                EXPECT_EQ(run.mColour, Settings::gui().mColorDialogueStatNegative.get());

            Settings::gui().mDialogueColouring.set(false);
            EXPECT_EQ(
                getDialoguePalette(theme(), true).mText[static_cast<size_t>(Category::StatNegative)], theme().notify);
        }

        TEST_F(DialogueFormattingTest, DisabledFeatureRestoresBothOriginalTextColours)
        {
            Settings::gui().mDialogueColouring.set(false);
            Settings::gui().mDialogueUseSystemColour.set(false);
            Settings::gui().mColorDialogueNormal.set(MyGUI::Colour::Red);
            const auto colours = theme();
            for (const auto& colour : getDialoguePalette(colours).mText)
                EXPECT_EQ(colour, colours.normal);
            for (const auto& colour : getDialoguePalette(colours, true).mText)
                EXPECT_EQ(colour, colours.notify);
            for (const auto& colour : getJournalDialoguePalette(colours).mText)
                EXPECT_EQ(colour, MyGUI::Colour::Black);
        }

        TEST_F(DialogueFormattingTest, CustomNormalColourDoesNotReplaceTopicColours)
        {
            Settings::gui().mDialogueUseSystemColour.set(false);
            Settings::gui().mColorDialogueNormal.set(MyGUI::Colour::Green);
            const std::string text = "Visit Balmora.";
            const auto colours = theme();
            const auto book = render(text, {}, { { 6, 13, 71 } }, getDialoguePalette(colours));
            bool foundLink = false;
            for (const auto& run : book->getTextRuns())
            {
                EXPECT_EQ(run.mColour, run.mInteractiveId ? colours.link : MyGUI::Colour::Green);
                if (run.mInteractiveId)
                {
                    foundLink = true;
                    EXPECT_EQ(run.mInteractiveId, 71);
                    EXPECT_EQ(book->getLinkAt((run.mLeft + run.mRight) / 2, (run.mTop + run.mBottom) / 2), 71);
                }
            }
            EXPECT_TRUE(foundLink);
        }

        TEST_F(DialogueFormattingTest, TopicInsideStageDirectionRemainsClickable)
        {
            const std::string text = "Hello. [Ariela coughs.] Ask about Balmora.";
            const auto spans = Misc::DialogueText::classify(text, Context::Dialogue);
            const size_t name = text.find("Ariela");
            const size_t town = text.find("Balmora");
            const std::vector<DialogueTextLink> links{ { name, name + 6, 18 }, { town, town + 7, 42 } };
            const auto palette = getDialoguePalette(theme());
            const auto book = render(text, spans, links, palette);
            const auto original = render(text, {}, links, palette);
            EXPECT_EQ(visibleText(*book), visibleText(*original));
            EXPECT_EQ(book->getSize(), original->getSize());
            bool foundNarration = false;
            bool foundLink = false;
            for (const auto& run : book->getTextRuns())
            {
                if (run.mInteractiveId)
                {
                    foundLink = true;
                    EXPECT_EQ(run.mColour, theme().link);
                    EXPECT_EQ(book->getLinkAt((run.mLeft + run.mRight) / 2, (run.mTop + run.mBottom) / 2),
                        run.mInteractiveId);
                }
                else if (run.mText.find("coughs") != std::string_view::npos)
                {
                    foundNarration = true;
                    EXPECT_EQ(run.mColour, Settings::gui().mColorDialogueNarration.get());
                }
            }
            EXPECT_TRUE(foundLink);
            EXPECT_TRUE(foundNarration);
        }

        TEST_F(DialogueFormattingTest, JournalNarrationKeepsPaperFontAndBaseText)
        {
            const std::string text = "abc def";
            const auto palette = getJournalDialoguePalette(theme());
            const auto book = render(text, { { 0, 3, Category::Narration }, { 3, 7, Category::Default } }, {},
                palette, true);
            const auto original = render(text, {}, {}, palette, true);
            EXPECT_EQ(book->getSize(), original->getSize());
            EXPECT_EQ(visibleText(*book), visibleText(*original));
            EXPECT_EQ(book->getSize().first, 64u); // six 10px journal glyphs plus a 4px space
            bool foundNarration = false;
            bool foundPlain = false;
            for (const auto& run : book->getTextRuns())
            {
                if (run.mText.find("abc") != std::string_view::npos)
                {
                    foundNarration = true;
                    EXPECT_EQ(run.mColour, Settings::gui().mColorJournalNarration.get());
                }
                if (run.mText.find("def") != std::string_view::npos)
                {
                    foundPlain = true;
                    EXPECT_EQ(run.mColour, MyGUI::Colour::Black);
                }
            }
            EXPECT_TRUE(foundNarration);
            EXPECT_TRUE(foundPlain);
        }

        TEST_F(DialogueFormattingTest, JournalColourOptOutDoesNotDisableDialogueNarration)
        {
            Settings::gui().mJournalColourNarration.set(false);
            const auto index = static_cast<size_t>(Category::Narration);
            EXPECT_EQ(getJournalDialoguePalette(theme()).mText[index], MyGUI::Colour::Black);
            EXPECT_EQ(getDialoguePalette(theme()).mText[index], Settings::gui().mColorDialogueNarration.get());
        }

        TEST_F(DialogueFormattingTest, ColourBoundariesDoNotChangeJustifiedWrappingOrLinkHits)
        {
            const std::string text = "Take this scroll. [Ariela coughs softly.] Ask about Balmora and return tomorrow.";
            const auto spans = Misc::DialogueText::classify(text, Context::Dialogue);
            const size_t topic = text.find("Balmora");
            const std::vector<DialogueTextLink> links{ { topic, topic + 7, 99 } };
            const auto palette = getJournalDialoguePalette(theme());
            const auto coloured = render(text, spans, links, palette, true, 238, BookTypesetter::AlignJustify);
            const auto original = render(text, {}, links, palette, true, 238, BookTypesetter::AlignJustify);
            EXPECT_EQ(coloured->getSize(), original->getSize());
            EXPECT_EQ(coloured->pageCount(), original->pageCount());
            EXPECT_EQ(visibleText(*coloured), visibleText(*original));
            std::vector<std::tuple<int, int, int, int>> originalHits;
            std::vector<std::tuple<int, int, int, int>> colouredHits;
            for (const auto& run : original->getTextRuns())
                if (run.mInteractiveId)
                    originalHits.emplace_back(run.mLeft, run.mTop, run.mRight, run.mBottom);
            for (const auto& run : coloured->getTextRuns())
            {
                EXPECT_LE(run.mRight, 238);
                if (run.mInteractiveId)
                    colouredHits.emplace_back(run.mLeft, run.mTop, run.mRight, run.mBottom);
            }
            EXPECT_FALSE(colouredHits.empty());
            EXPECT_EQ(colouredHits, originalHits);
        }
    }
}
