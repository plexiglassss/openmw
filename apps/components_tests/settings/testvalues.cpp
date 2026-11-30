#include "components/misc/strings/conversion.hpp"
#include "components/settings/classic.hpp"
#include "components/settings/parser.hpp"
#include "components/settings/renderers.hpp"
#include "components/settings/shading.hpp"
#include "components/settings/values.hpp"
#include "components/settings/weather.hpp"
#include "components/testing/util.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>

#ifndef OPENMW_PROJECT_SOURCE_DIR
#define OPENMW_PROJECT_SOURCE_DIR "."
#endif

namespace Settings
{
    namespace
    {
        using namespace testing;

        struct SettingsValuesTest : Test
        {
            const std::filesystem::path mSettingsDefaultPath = std::filesystem::path{ OPENMW_PROJECT_SOURCE_DIR }
                / "files" / Misc::StringUtils::stringToU8String("settings-default.cfg");

            SettingsValuesTest()
            {
                Manager::mDefaultSettings.clear();
                Manager::mUserSettings.clear();
                Manager::mChangedSettings.clear();
                SettingsFileParser parser;
                parser.loadSettingsFile(mSettingsDefaultPath, Manager::mDefaultSettings);
            }
        };

        TEST_F(SettingsValuesTest, rendererAvailability)
        {
            const auto catalogue = rendererEntries();
            ASSERT_EQ(catalogue.size(), 4u);
            EXPECT_EQ(catalogue[0].mEntry, RendererEntry::Vulkan14);
            EXPECT_EQ(catalogue[1].mEntry, RendererEntry::Vulkan13);
            EXPECT_EQ(catalogue[2].mEntry, RendererEntry::Vulkan12);
            EXPECT_EQ(catalogue[3].mEntry, RendererEntry::OpenGL);
            EXPECT_TRUE(catalogue[1].mListed);
            EXPECT_FALSE(catalogue[2].mListed);
            RendererSupport support;
            EXPECT_TRUE(support.available());
            support.mEntry = RendererEntry::Vulkan14;
            EXPECT_FALSE(support.available());
            support.mDevices.push_back({ 0, "Unsupported device", { "timelineSemaphore" } });
            EXPECT_FALSE(support.available());
            support.mDevices.push_back({ 1, "Supported device", {} });
            EXPECT_TRUE(support.available());
            support.mEntry = RendererEntry::Vulkan13;
            EXPECT_TRUE(support.available());
            support.mEntry = RendererEntry::Vulkan12;
            EXPECT_TRUE(support.available());
            support.mDevices.clear();
            support.mReason = "Loader unavailable";
            support.mEntry = RendererEntry::Vulkan14;
            EXPECT_FALSE(support.available());
        }

        TEST(SettingsRendererNotice, namesOnlyTheRequestedRefusal)
        {
            // Radeon RX 580 on AMD's Windows driver, Vulkan 1.3.
            EntryProbe probe(3);
            probe[0].mEntry = RendererEntry::Vulkan14;
            probe[0].mDevices.push_back({ 0, "Radeon RX 580 Series", { "vulkan 1.4", "maxPushConstantsSize 256" } });
            probe[0].mReason = "Radeon RX 580 Series: vulkan 1.4, maxPushConstantsSize 256";
            probe[1].mEntry = RendererEntry::Vulkan13;
            probe[1].mDevices.push_back({ 0, "Radeon RX 580 Series", {} });
            probe[2].mEntry = RendererEntry::OpenGL;
            EXPECT_EQ(refusalReason(probe, RendererEntry::Vulkan13), "");
            EXPECT_EQ(refusalReason(probe, RendererEntry::Vulkan12), "");
            EXPECT_EQ(refusalReason(probe, RendererEntry::OpenGL), "");
            EXPECT_EQ(refusalReason(probe, RendererEntry::Vulkan14), probe[0].mReason);
        }

        TEST(SettingsRendererList, listsVulkan12WhenNeeded)
        {
            const RendererInfo vulkan12 = rendererEntries()[2];
            ASSERT_EQ(vulkan12.mEntry, RendererEntry::Vulkan12);
            // RTX 4070 on NVIDIA 560.94 runs 1.4 and 1.3.
            EntryProbe runs13(2);
            runs13[0].mEntry = RendererEntry::Vulkan14;
            runs13[0].mDevices.push_back({ 0, "GeForce RTX 4070", {} });
            runs13[1].mEntry = RendererEntry::Vulkan13;
            runs13[1].mDevices.push_back({ 0, "GeForce RTX 4070", {} });
            EXPECT_FALSE(rendererListed(vulkan12, runs13, RendererEntry::Vulkan13, RendererEntry::Vulkan13));
            EXPECT_FALSE(rendererListed(vulkan12, runs13, RendererEntry::OpenGL, RendererEntry::OpenGL));
            EXPECT_TRUE(rendererListed(vulkan12, runs13, RendererEntry::Vulkan12, RendererEntry::Vulkan13));
            EXPECT_TRUE(rendererListed(vulkan12, runs13, RendererEntry::Vulkan13, RendererEntry::Vulkan12));
            // 1.2 stands in when the device refuses 1.3.
            EntryProbe refuses13 = runs13;
            refuses13[0].mDevices[0].mMissing = { "vulkan 1.4" };
            refuses13[1].mDevices[0].mMissing = { "vulkan 1.3" };
            EXPECT_TRUE(rendererListed(vulkan12, refuses13, RendererEntry::Vulkan13, RendererEntry::OpenGL));
            EXPECT_TRUE(rendererListed(vulkan12, refuses13, RendererEntry::OpenGL, RendererEntry::OpenGL));
            // A refused 1.4 alone keeps 1.2 out.
            EntryProbe refuses14 = runs13;
            refuses14[0].mDevices[0].mMissing = { "vulkan 1.4" };
            EXPECT_FALSE(rendererListed(vulkan12, refuses14, RendererEntry::Vulkan13, RendererEntry::Vulkan13));
            for (const RendererInfo& info : rendererEntries())
            {
                if (info.mListed)
                {
                    EXPECT_TRUE(rendererListed(info, {}, RendererEntry::OpenGL, RendererEntry::OpenGL));
                }
            }
        }

        TEST_F(SettingsValuesTest, rendererDefaultsToOpenGL)
        {
            Index index;
            Values values(index);
            EXPECT_EQ(values.mVideo.mRenderer.get(), RendererEntry::OpenGL);
            for (const RendererInfo& info : rendererEntries())
            {
                EXPECT_EQ(rendererForBuild(info.mEntry, true), info.mEntry);
                EXPECT_EQ(rendererForBuild(info.mEntry, false), RendererEntry::OpenGL);
            }
        }

        TEST(SettingsValidationModes, readsTheCommaList)
        {
            const std::optional<ValidationModes> all = parseValidationModes("core,sync,gpu");
            ASSERT_TRUE(all.has_value());
            EXPECT_TRUE(all->mCore && all->mSync && all->mGpu);
            EXPECT_EQ(validationModesName(*all), "core,sync,gpu");

            const std::optional<ValidationModes> sync = parseValidationModes("sync");
            ASSERT_TRUE(sync.has_value());
            EXPECT_FALSE(sync->mCore || sync->mGpu);
            EXPECT_EQ(validationModesName(*sync), "sync");

            const std::optional<ValidationModes> none = parseValidationModes("");
            ASSERT_TRUE(none.has_value());
            EXPECT_FALSE(none->any());

            EXPECT_FALSE(parseValidationModes("core,best").has_value());
        }

        TEST_F(SettingsValuesTest, saveRendererSelection)
        {
            Index index;
            Values values(index);
            const auto path = TestingOpenMW::outputFilePath("renderer-selection.cfg");
            // Only a changed value reaches the saved file.
            values.mVideo.mRenderer.set(RendererEntry::OpenGL);
            for (const auto& entry : rendererEntries())
            {
                values.mVideo.mRenderer.set(entry.mEntry);
                EXPECT_EQ(Manager::getString("renderer", "Video"), rendererEntryName(entry.mEntry));
                Manager::saveUser(path);
                CategorySettingValueMap loaded;
                SettingsFileParser{}.loadSettingsFile(path, loaded);
                EXPECT_EQ(readRendererEntry(loaded.at({ "Video", "renderer" })), entry.mEntry);
            }
        }

        TEST_F(SettingsValuesTest, rendererCrashRecovery)
        {
            RendererStatus status{ "vulkan 1.4", "vulkan 1.4", "starting", {}, {} };
            EXPECT_TRUE(skipRenderer(status, RendererEntry::Vulkan14));
            EXPECT_FALSE(skipRenderer(status, RendererEntry::Vulkan13));
            EXPECT_FALSE(skipRenderer(status, RendererEntry::OpenGL));
            status.mOutcome = "failed";
            EXPECT_FALSE(skipRenderer(status, RendererEntry::Vulkan14));
            status.mActual = "opengl";
            status.mOutcome = "success";
            status.mBlocked = { "vulkan 1.4", "vulkan 1.3" };
            EXPECT_TRUE(skipRenderer(status, RendererEntry::Vulkan14));
            EXPECT_TRUE(skipRenderer(status, RendererEntry::Vulkan13));
            EXPECT_FALSE(skipRenderer(status, RendererEntry::Vulkan12));
            EXPECT_FALSE(skipRenderer(status, RendererEntry::OpenGL));
            status.mRequested = "vulkan 1.2";
            EXPECT_FALSE(skipRenderer(status, readRendererEntry(status.mRequested)));
            EXPECT_TRUE(skipRenderer(status, RendererEntry::Vulkan14));
            status.mRequested = "opengl";
            EXPECT_FALSE(skipRenderer(status, readRendererEntry(status.mRequested)));
            EXPECT_TRUE(skipRenderer(status, RendererEntry::Vulkan14));
            const auto path = TestingOpenMW::outputFilePath("renderer.status");
            writeRendererStatus(path, status);
            const auto loaded = readRendererStatus(path);
            EXPECT_EQ(loaded.mRequested, status.mRequested);
            EXPECT_EQ(loaded.mActual, status.mActual);
            EXPECT_EQ(loaded.mOutcome, status.mOutcome);
            EXPECT_EQ(loaded.mBlocked, status.mBlocked);
            EXPECT_TRUE(skipRenderer(loaded, RendererEntry::Vulkan14));
            {
                std::ofstream file(path);
                file << "unfinished";
            }
            EXPECT_FALSE(skipRenderer(readRendererStatus(path), RendererEntry::Vulkan14));
            std::filesystem::remove(path);
            EXPECT_FALSE(skipRenderer(readRendererStatus(path), RendererEntry::Vulkan14));
        }

        TEST_F(SettingsValuesTest, skipLastsOneBuild)
        {
            const auto path = TestingOpenMW::outputFilePath("renderer-builds.status");
            const auto skipped = [&](RendererEntry entry) { return skipRenderer(readRendererStatus(path), entry); };
            const auto writeText = [&](std::string_view text) {
                std::ofstream file(path);
                file << text;
            };
            // This build died starting vulkan 1.3.
            writeRendererStatus(path, { "vulkan 1.3", "vulkan 1.3", "starting", {}, {} });
            EXPECT_TRUE(skipped(RendererEntry::Vulkan13));
            // Its fallback launches keep skipping it.
            writeRendererStatus(path, { "vulkan 1.3", "vulkan 1.2", "success", {}, { "vulkan 1.3" } });
            EXPECT_TRUE(skipped(RendererEntry::Vulkan13));
            EXPECT_FALSE(skipped(RendererEntry::Vulkan12));
            // An in-session switch never skips an entry.
            writeRendererStatus(path, { "vulkan 1.3", "vulkan 1.4", "switching", {}, {} });
            EXPECT_FALSE(skipped(RendererEntry::Vulkan14));
            // A tester's file has no build field.
            writeText(
                "\"vulkan 1.3\"\n\"vulkan 1.2\"\n\"success\"\n\"Previous renderer startup failed\"\n1\n"
                "\"vulkan 1.3\"\n");
            EXPECT_FALSE(skipped(RendererEntry::Vulkan13));
            // Another build's start death.
            writeText(
                "\"vulkan 1.3\"\n\"vulkan 1.3\"\n\"starting\"\n\"\"\n0\n"
                "\"0.52.0 93dbba9c25d25f59ca467642a79ee7ed40c3049d\"\n");
            EXPECT_FALSE(skipped(RendererEntry::Vulkan13));
            std::filesystem::remove(path);
        }

        TEST_F(SettingsValuesTest, migrateWeatherCategories)
        {
            Manager::mUserSettings = { { { "Shaders", "rainbow" }, "0.5" }, { { "Weather", "rainbow" }, "0.8" },
                { { "Shaders", "cloud shadows" }, "0.3" }, { { "Shaders", "lightning strength" }, "0.4" },
                { { "Shaders", "surface weather" }, "0.6" }, { { "Shaders", "surface drying time" }, "300" },
                { { "Shaders", "puddle reflections" }, "screen" } };
            migrateSettings(Manager::mUserSettings);
            Index index;
            const Values values(index);
            EXPECT_FLOAT_EQ(values.mWeather.mRainbow.get(), 0.8f);
            EXPECT_FLOAT_EQ(values.mShadows.mCloudShadows.get(), 0.3f);
            EXPECT_FLOAT_EQ(values.mWeather.mLightningStrength.get(), 0.4f);
            EXPECT_FLOAT_EQ(values.mWeather.mSurfaceWeather.get(), 0.6f);
            EXPECT_FLOAT_EQ(values.mWeather.mSurfaceDryingTime.get(), 300.f);
            EXPECT_EQ(values.mWeather.mPuddleReflections.get(), "screen");
            EXPECT_FALSE(Manager::mUserSettings.contains({ "Shaders", "rainbow" }));
            EXPECT_FALSE(Manager::mUserSettings.contains({ "Shaders", "cloud shadows" }));
        }

        TEST_F(SettingsValuesTest, lightningStrengthReachesTwo)
        {
            Manager::mUserSettings = { { { "Weather", "lightning strength" }, "1.5" },
                { { "Weather", "upgrades" }, "true" } };
            {
                Index index;
                const Values values(index);
                EXPECT_FLOAT_EQ(values.mWeather.mLightningStrength.get(), 1.5f);
                EXPECT_FLOAT_EQ(effectiveWeather(values, true).mLightningStrength, 1.5f);
            }
            Manager::mUserSettings = { { { "Weather", "lightning strength" }, "3" } };
            Index index;
            const Values values(index);
            EXPECT_FLOAT_EQ(values.mWeather.mLightningStrength.get(), 2.f);
        }

        TEST_F(SettingsValuesTest, interiorFillReachesTwo)
        {
            Manager::mUserSettings = { { { "Shaders", "interior fill" }, "1.5" } };
            {
                Index index;
                const Values values(index);
                EXPECT_FLOAT_EQ(values.mShaders.mInteriorFill.get(), 1.5f);
            }
            Manager::mUserSettings = { { { "Shaders", "interior fill" }, "3" } };
            Index index;
            const Values values(index);
            EXPECT_FLOAT_EQ(values.mShaders.mInteriorFill.get(), 2.f);
        }

        TEST_F(SettingsValuesTest, legacyUserOverridesDefaults)
        {
            Manager::mDefaultSettings[{ "Weather", "rainbow" }] = "0.8";
            Manager::mUserSettings[{ "Shaders", "rainbow" }] = "0.2";
            migrateSettings(Manager::mUserSettings);
            Index index;
            const Values values(index);
            EXPECT_FLOAT_EQ(values.mWeather.mRainbow.get(), 0.2f);
        }

        TEST_F(SettingsValuesTest, saveMigratedWeather)
        {
            const auto path = TestingOpenMW::outputFilePath("weather-migration.cfg");
            {
                std::ofstream file(path);
                file << "[Shaders]\nrainbow = 0.3\ncloud shadows = 0.4\n"
                        "[Weather]\nrainbow = 0.7\n";
            }
            SettingsFileParser parser;
            parser.loadSettingsFile(path, Manager::mUserSettings);
            migrateSettings(Manager::mUserSettings);
            for (int save = 0; save < 3; ++save)
            {
                Manager::saveUser(path);
                CategorySettingValueMap loaded;
                ASSERT_NO_THROW(parser.loadSettingsFile(path, loaded));
                EXPECT_EQ(loaded, Manager::mUserSettings);
                EXPECT_EQ(loaded.size(), 2u);
                EXPECT_EQ(loaded.at({ "Weather", "rainbow" }), "0.7");
                EXPECT_EQ(loaded.at({ "Shadows", "cloud shadows" }), "0.4");
            }
        }

        void setUpgrades(Values& values, bool on)
        {
            values.mWater.mUpgrades.set(on);
            values.mWeather.mUpgrades.set(on);
            values.mShaders.mLightingUpgrades.set(on);
            values.mShadows.mUpgrades.set(on);
            values.mShaders.mParticleUpgrades.set(on);
        }

        TEST_F(SettingsValuesTest, rendererUpgradesRequireExplicitOptIn)
        {
            // Existing shader-water choices survive the renderer switch. The
            // optional new lighting, weather, particle and shadow style does not.
            Manager::mUserSettings
                = { { { "Water", "shader" }, "true" }, { { "Water", "refraction" }, "true" } };
            Index index;
            const Values values(index);
            EXPECT_FALSE(values.mWeather.mUpgrades.get());
            EXPECT_FALSE(values.mShaders.mLightingUpgrades.get());
            EXPECT_FALSE(values.mShaders.mParticleUpgrades.get());
            EXPECT_FALSE(values.mShadows.mUpgrades.get());
            const auto weather = effectiveWeather(values, true);
            EXPECT_TRUE(weather.mClassic);
            EXPECT_TRUE(weather.mShaderWater);
            EXPECT_TRUE(weather.mRefraction);
            EXPECT_FALSE(weather.mVolumetricFog);
            const auto shading = effectiveShading(values, true);
            EXPECT_TRUE(shading.mClassicParticles);
            EXPECT_FALSE(shading.mToneMapping);
            EXPECT_FALSE(shading.mAmbientOcclusion);
            EXPECT_FALSE(shading.mLocalWorldShadows);
            EXPECT_FALSE(shading.mWorldCubes);
            EXPECT_FLOAT_EQ(shading.mInteriorFill, 1.f);
        }

        TEST_F(SettingsValuesTest, modernWeatherDefaults)
        {
            Index index;
            Values values(index);
            setUpgrades(values, true);
            const auto weather = effectiveWeather(values, true);
            EXPECT_TRUE(values.mWeather.mUpgrades.get());
            EXPECT_TRUE(values.mWater.mUpgrades.get());
            EXPECT_FALSE(weather.mClassic);
            EXPECT_TRUE(weather.mAerialPerspective);
            EXPECT_TRUE(weather.mVolumetricFog);
            // Keep the custom 0.52 defaults until the user opts into shader water.
            EXPECT_FALSE(weather.mShaderWater);
            EXPECT_FALSE(weather.mRefraction);
            EXPECT_TRUE(weather.mParticleFades);
            EXPECT_FLOAT_EQ(weather.mRainbow, 1.f);
            EXPECT_FLOAT_EQ(weather.mLightningStrength, 1.f);
            EXPECT_FLOAT_EQ(weather.mSurfaceWeather, 1.f);
            EXPECT_FLOAT_EQ(weather.mCaustics, 1.f);
            EXPECT_FLOAT_EQ(weather.mUnderwaterShafts, 1.f);
        }

        TEST_F(SettingsValuesTest, weatherOffPreservesChildren)
        {
            Manager::mUserSettings
                = { { { "Water", "shader" }, "true" }, { { "Water", "refraction" }, "true" },
                      { { "Water", "rain ripple detail" }, "2" },
                      { { "Weather", "rainbow" }, "0.4" }, { { "Weather", "puddle reflections" }, "screen" },
                      { { "Water", "caustics" }, "0.7" }, { { "Water", "underwater shafts" }, "0.6" } };
            Index index;
            Values values(index);
            setUpgrades(values, true);
            const auto stored = Manager::mUserSettings;
            const auto modern = effectiveWeather(values, true);
            EXPECT_TRUE(modern.mPuddleReflections);
            EXPECT_FLOAT_EQ(modern.mRainbow, 0.4f);
            EXPECT_FLOAT_EQ(modern.mUnderwaterShafts, 0.6f);
            values.mWeather.mUpgrades.set(false);
            const auto classic = effectiveWeather(values, true);
            EXPECT_TRUE(classic.mClassic);
            EXPECT_FALSE(classic.mAerialPerspective);
            EXPECT_FALSE(classic.mVolumetricFog);
            EXPECT_FALSE(classic.mParticleFades);
            EXPECT_FALSE(classic.mPuddleReflections);
            EXPECT_EQ(classic.mAerialStrength, 0);
            EXPECT_EQ(classic.mFogGlowRadius, 0);
            EXPECT_EQ(classic.mFogHeight, 0);
            EXPECT_EQ(classic.mFogWisps, 0);
            EXPECT_EQ(classic.mFogSkyLight, 0);
            EXPECT_EQ(classic.mFogStorms, 0);
            EXPECT_EQ(classic.mCloudShadows, 0);
            EXPECT_EQ(classic.mSkyLight, 0);
            EXPECT_EQ(classic.mBacklitFoliage, 0);
            EXPECT_EQ(classic.mSkyVisibility, 0);
            EXPECT_EQ(classic.mRainbow, 0);
            EXPECT_EQ(classic.mLightningStrength, 0);
            EXPECT_EQ(classic.mSurfaceWeather, 0);
            EXPECT_EQ(classic.mSunShadowWeather, 0);
            // Shafts are built from the fog.
            EXPECT_EQ(classic.mUnderwaterShafts, 0);
            // Water is its own group.
            EXPECT_TRUE(classic.mShaderWater);
            EXPECT_TRUE(classic.mRefraction);
            EXPECT_EQ(classic.mRainRippleDetail, 2);
            EXPECT_FLOAT_EQ(classic.mCaustics, 0.7f);
            values.mWeather.mUpgrades.set(true);
            const auto restored = effectiveWeather(values, true);
            EXPECT_FALSE(restored.mClassic);
            EXPECT_TRUE(restored.mVolumetricFog);
            EXPECT_FLOAT_EQ(restored.mRainbow, modern.mRainbow);
            EXPECT_FLOAT_EQ(restored.mUnderwaterShafts, modern.mUnderwaterShafts);
            for (const auto& [key, value] : stored)
                EXPECT_EQ(Manager::mUserSettings.at(key), value);
        }

        TEST_F(SettingsValuesTest, waterOffPreservesChildren)
        {
            Manager::mUserSettings = { { { "Water", "shader" }, "true" }, { { "Water", "refraction" }, "false" },
                { { "Water", "caustics" }, "0.7" },
                { { "Water", "rain ripple detail" }, "1" } };
            Index index;
            Values values(index);
            setUpgrades(values, true);
            const auto stored = Manager::mUserSettings;
            values.mWater.mUpgrades.set(false);
            const auto classic = effectiveWeather(values, true);
            EXPECT_FALSE(classic.mClassic);
            EXPECT_FALSE(classic.mShaderWater);
            EXPECT_FALSE(classic.mRefraction);
            EXPECT_FALSE(classic.mSunlightScattering);
            EXPECT_FALSE(classic.mWobblyShores);
            EXPECT_EQ(classic.mRainRippleDetail, 0);
            EXPECT_EQ(classic.mCaustics, 0);
            // Weather is its own group.
            EXPECT_TRUE(classic.mVolumetricFog);
            EXPECT_FLOAT_EQ(classic.mUnderwaterShafts, 1.f);
            EXPECT_FLOAT_EQ(classic.mRainbow, 1.f);
            values.mWater.mUpgrades.set(true);
            const auto restored = effectiveWeather(values, true);
            EXPECT_TRUE(restored.mShaderWater);
            EXPECT_FALSE(restored.mRefraction);
            EXPECT_EQ(restored.mRainRippleDetail, 1);
            EXPECT_FLOAT_EQ(restored.mCaustics, 0.7f);
            for (const auto& [key, value] : stored)
                EXPECT_EQ(Manager::mUserSettings.at(key), value);
        }

        TEST_F(SettingsValuesTest, weatherRendererApplicability)
        {
            Index index;
            Values values(index);
            values.mWater.mShader.set(true);
            values.mWater.mRefraction.set(true);
            values.mWater.mRainRippleDetail.set(2);
            // OpenGL ignores every upgrade switch.
            for (const bool on : { false, true })
            {
                setUpgrades(values, on);
                const auto opengl = effectiveWeather(values, false);
                EXPECT_FALSE(opengl.mClassic);
                EXPECT_TRUE(opengl.mShaderWater);
                EXPECT_TRUE(opengl.mRefraction);
                EXPECT_EQ(opengl.mRainRippleDetail, 2);
                EXPECT_FALSE(opengl.mAerialPerspective);
                EXPECT_FALSE(opengl.mParticleFades);
                EXPECT_FLOAT_EQ(opengl.mCloudShadows, 0.f);
                EXPECT_FLOAT_EQ(opengl.mCaustics, 0.f);
            }
            setUpgrades(values, true);
            values.mFog.mAerialPerspective.set(false);
            const auto vulkan = effectiveWeather(values, true);
            EXPECT_FALSE(vulkan.mVolumetricFog);
            EXPECT_FLOAT_EQ(vulkan.mFogGlowRadius, 0.f);
            EXPECT_FLOAT_EQ(vulkan.mUnderwaterShafts, 0.f);
            EXPECT_FLOAT_EQ(vulkan.mCaustics, 1.f);
        }

        TEST_F(SettingsValuesTest, modernShadingDefaults)
        {
            Index index;
            Values values(index);
            setUpgrades(values, true);
            const auto shading = effectiveShading(values, true);
            EXPECT_TRUE(values.mShaders.mLightingUpgrades.get());
            EXPECT_TRUE(values.mShaders.mParticleUpgrades.get());
            EXPECT_TRUE(values.mShadows.mUpgrades.get());
            EXPECT_FALSE(shading.mClassicParticles);
            EXPECT_TRUE(shading.mAmbientOcclusion);
            EXPECT_FLOAT_EQ(shading.mAmbientOcclusionStrength, 0.8f);
            EXPECT_TRUE(shading.mActorContactOcclusion);
            EXPECT_TRUE(shading.mSpecularAntialiasing);
            EXPECT_TRUE(shading.mPhysicalFalloff);
            EXPECT_TRUE(shading.mFaceNormalCorrection);
            EXPECT_FLOAT_EQ(shading.mSurfaceRelief, 0.15f);
            EXPECT_FLOAT_EQ(shading.mIndirectLight, 0.5f);
            EXPECT_FLOAT_EQ(shading.mInteriorFill, 1.35f);
            EXPECT_TRUE(shading.mVulkanLightReach);
            EXPECT_FLOAT_EQ(shading.mCarriedLightReachMultiplier, 8.f);
            EXPECT_TRUE(shading.mLocalActorShadows);
            EXPECT_TRUE(shading.mNightActorShadows);
            EXPECT_TRUE(shading.mLightFixtureShadows);
            EXPECT_TRUE(shading.mLocalWorldShadows);
            EXPECT_TRUE(shading.mWorldCubes);
            EXPECT_TRUE(shading.mSunBlockers);
            EXPECT_TRUE(shading.mGroundcoverShadows);
            EXPECT_FLOAT_EQ(shading.mSunShadowSoftness, 2.f);
            EXPECT_TRUE(shading.mDistantTerrainShadows);
            EXPECT_TRUE(shading.mDistantObjectShadows);
            EXPECT_TRUE(shading.mToneMapping);
        }

        TEST_F(SettingsValuesTest, lightingOffPreservesChildren)
        {
            Manager::mUserSettings = { { { "Shaders", "indirect light" }, "0.7" },
                { { "Shaders", "interior fill" }, "1.2" }, { { "Shaders", "surface relief" }, "0.3" },
                { { "Post Processing", "tone mapping exposure" }, "1.4" } };
            Index index;
            Values values(index);
            setUpgrades(values, true);
            const auto stored = Manager::mUserSettings;
            const auto modern = effectiveShading(values, true);
            EXPECT_FLOAT_EQ(modern.mIndirectLight, 0.7f);
            EXPECT_FLOAT_EQ(modern.mInteriorFill, 1.2f);
            values.mShaders.mLightingUpgrades.set(false);
            const auto classic = effectiveShading(values, true);
            EXPECT_FALSE(classic.mAmbientOcclusion);
            EXPECT_EQ(classic.mAmbientOcclusionStrength, 0);
            EXPECT_FALSE(classic.mActorContactOcclusion);
            EXPECT_FALSE(classic.mSpecularAntialiasing);
            EXPECT_FALSE(classic.mPhysicalFalloff);
            EXPECT_FALSE(classic.mFaceNormalCorrection);
            EXPECT_EQ(classic.mSurfaceRelief, 0);
            EXPECT_EQ(classic.mIndirectLight, 0);
            EXPECT_EQ(classic.mInteriorFill, 1);
            EXPECT_FALSE(classic.mVulkanLightReach);
            EXPECT_EQ(classic.mCarriedLightReachMultiplier, 1);
            EXPECT_FALSE(classic.mToneMapping);
            // Shadows are their own group.
            EXPECT_TRUE(classic.mLocalActorShadows);
            EXPECT_TRUE(classic.mLocalWorldShadows);
            EXPECT_FLOAT_EQ(classic.mSunShadowSoftness, 2.f);
            EXPECT_FLOAT_EQ(values.mShaders.mIndirectLight.get(), 0.7f);
            values.mShaders.mLightingUpgrades.set(true);
            const auto restored = effectiveShading(values, true);
            EXPECT_TRUE(restored.mAmbientOcclusion);
            EXPECT_TRUE(restored.mToneMapping);
            EXPECT_FLOAT_EQ(restored.mIndirectLight, modern.mIndirectLight);
            EXPECT_TRUE(restored.mVulkanLightReach);
            for (const auto& [key, value] : stored)
                EXPECT_EQ(Manager::mUserSettings.at(key), value);
        }

        TEST_F(SettingsValuesTest, shadowsOffPreservesChildren)
        {
            Manager::mUserSettings = { { { "Shadows", "sun shadow softness" }, "1.5" },
                { { "Shadows", "light fixture shadows" }, "false" } };
            Index index;
            Values values(index);
            setUpgrades(values, true);
            const auto stored = Manager::mUserSettings;
            values.mShadows.mUpgrades.set(false);
            const auto classic = effectiveShading(values, true);
            EXPECT_FALSE(classic.mLocalActorShadows);
            EXPECT_FALSE(classic.mNightActorShadows);
            EXPECT_FALSE(classic.mLightFixtureShadows);
            EXPECT_FALSE(classic.mLocalWorldShadows);
            EXPECT_TRUE(classic.mSunBlockers);
            EXPECT_FALSE(classic.mGroundcoverShadows);
            EXPECT_EQ(classic.mSunShadowSoftness, 0);
            EXPECT_FALSE(classic.mDistantTerrainShadows);
            EXPECT_FALSE(classic.mDistantObjectShadows);
            // Lighting is its own group.
            EXPECT_TRUE(classic.mAmbientOcclusion);
            EXPECT_FLOAT_EQ(classic.mIndirectLight, 0.5f);
            EXPECT_TRUE(classic.mToneMapping);
            values.mShadows.mUpgrades.set(true);
            const auto restored = effectiveShading(values, true);
            EXPECT_FLOAT_EQ(restored.mSunShadowSoftness, 1.5f);
            EXPECT_FALSE(restored.mLightFixtureShadows);
            EXPECT_TRUE(restored.mLocalActorShadows);
            for (const auto& [key, value] : stored)
                EXPECT_EQ(Manager::mUserSettings.at(key), value);
        }

        TEST_F(SettingsValuesTest, particlesOffStayAlone)
        {
            Index index;
            Values values(index);
            setUpgrades(values, true);
            values.mShaders.mParticleUpgrades.set(false);
            const auto shading = effectiveShading(values, true);
            EXPECT_TRUE(shading.mClassicParticles);
            EXPECT_TRUE(shading.mAmbientOcclusion);
            EXPECT_TRUE(shading.mLocalActorShadows);
            EXPECT_FALSE(effectiveWeather(values, true).mClassic);
            values.mShaders.mParticleUpgrades.set(true);
            EXPECT_FALSE(effectiveShading(values, true).mClassicParticles);
        }

        TEST_F(SettingsValuesTest, groupSwitchesAreIndependent)
        {
            Index index;
            Values values(index);
            setUpgrades(values, true);
            const std::array<SettingValue<bool>*, 5> switches{ &values.mWater.mUpgrades, &values.mWeather.mUpgrades,
                &values.mShaders.mLightingUpgrades, &values.mShadows.mUpgrades, &values.mShaders.mParticleUpgrades };
            const auto seen = [&] {
                const ClassicGroups groups = classicGroups(values, true);
                return std::array<bool, 5>{ groups.mWater, groups.mWeather, groups.mLighting, groups.mShadows,
                    groups.mParticles };
            };
            for (std::size_t off = 0; off < switches.size(); ++off)
            {
                switches[off]->set(false);
                const std::array<bool, 5> classic = seen();
                for (std::size_t group = 0; group < classic.size(); ++group)
                    EXPECT_EQ(classic[group], group == off) << off << " " << group;
                switches[off]->set(true);
                for (const bool group : seen())
                    EXPECT_FALSE(group) << off;
            }
        }

        TEST_F(SettingsValuesTest, noUpgradesDrawClassic)
        {
            Index index;
            Values values(index);
            values.mWater.mShader.set(true);
            setUpgrades(values, false);
            const ClassicGroups groups = classicGroups(values, true);
            EXPECT_TRUE(groups.mWater);
            EXPECT_TRUE(groups.mWeather);
            EXPECT_TRUE(groups.mLighting);
            EXPECT_TRUE(groups.mShadows);
            EXPECT_TRUE(groups.mParticles);
            const auto shading = effectiveShading(values, true);
            EXPECT_FALSE(shading.mAmbientOcclusion);
            EXPECT_FALSE(shading.mLocalActorShadows);
            EXPECT_TRUE(shading.mClassicParticles);
            EXPECT_FALSE(shading.mWorldCubes);
            const auto weather = effectiveWeather(values, true);
            EXPECT_FALSE(weather.mShaderWater);
            EXPECT_FALSE(weather.mVolumetricFog);
            const ClassicGroups opengl = classicGroups(values, false);
            EXPECT_FALSE(opengl.mWater || opengl.mWeather || opengl.mLighting || opengl.mShadows || opengl.mParticles);
            setUpgrades(values, true);
            const ClassicGroups modern = classicGroups(values, true);
            EXPECT_FALSE(modern.mWater || modern.mWeather || modern.mLighting || modern.mShadows || modern.mParticles);
            EXPECT_TRUE(effectiveShading(values, true).mAmbientOcclusion);
            EXPECT_TRUE(effectiveWeather(values, true).mShaderWater);
        }

        TEST_F(SettingsValuesTest, worldCubesServeModernReaders)
        {
            Index index;
            Values values(index);
            setUpgrades(values, true);
            values.mShadows.mUpgrades.set(false);
            // Room maps of modern lighting read the cubes.
            const auto lighting = effectiveShading(values, true);
            EXPECT_FALSE(lighting.mLocalWorldShadows);
            EXPECT_TRUE(lighting.mWorldCubes);
            // So does the glow of modern fog.
            values.mShaders.mLightingUpgrades.set(false);
            EXPECT_TRUE(effectiveShading(values, true).mWorldCubes);
            values.mWeather.mUpgrades.set(false);
            EXPECT_FALSE(effectiveShading(values, true).mWorldCubes);
            values.mShaders.mLightingUpgrades.set(true);
            values.mShaders.mIndirectLight.set(0.f);
            EXPECT_FALSE(effectiveShading(values, true).mWorldCubes);
            values.mShaders.mIndirectLight.set(0.5f);
            values.mShadows.mLocalWorldShadows.set(false);
            EXPECT_FALSE(effectiveShading(values, true).mWorldCubes);
        }

        TEST_F(SettingsValuesTest, shadingRendererApplicability)
        {
            Index index;
            Values values(index);
            for (const bool on : { false, true })
            {
                setUpgrades(values, on);
                const auto opengl = effectiveShading(values, false);
                EXPECT_FALSE(opengl.mClassicParticles);
                EXPECT_FALSE(opengl.mAmbientOcclusion);
                EXPECT_FALSE(opengl.mPhysicalFalloff);
                EXPECT_FALSE(opengl.mVulkanLightReach);
                EXPECT_EQ(opengl.mInteriorFill, 1);
                EXPECT_EQ(opengl.mIndirectLight, 0);
                EXPECT_FALSE(opengl.mLocalActorShadows);
                EXPECT_FALSE(opengl.mWorldCubes);
                EXPECT_FALSE(opengl.mGroundcoverShadows);
                EXPECT_FALSE(opengl.mToneMapping);
            }
            setUpgrades(values, true);
            values.mShaders.mAmbientOcclusion.set(false);
            values.mShadows.mDistantTerrainShadows.set(false);
            const auto vulkan = effectiveShading(values, true);
            EXPECT_FALSE(vulkan.mActorContactOcclusion);
            EXPECT_EQ(vulkan.mAmbientOcclusionStrength, 0);
            EXPECT_FALSE(vulkan.mDistantObjectShadows);
            EXPECT_TRUE(vulkan.mLocalActorShadows);
        }

        TEST_F(SettingsValuesTest, upgradeDivisorDefaultsToHalf)
        {
            Index index;
            const Values values(index);
            EXPECT_EQ(values.mShaders.mUpgradeResolutionDivisor.get(), 2);
            EXPECT_EQ(effectiveShading(values, true).mUpgradeDivisor, 2u);
        }

        TEST_F(SettingsValuesTest, upgradeDivisorTakesStops)
        {
            Index index;
            Values values(index);
            for (const auto& [stored, effective] : { std::pair{ 1, 1u }, { 2, 2u }, { 3, 2u }, { 4, 4u } })
            {
                values.mShaders.mUpgradeResolutionDivisor.set(stored);
                EXPECT_EQ(effectiveShading(values, true).mUpgradeDivisor, effective) << stored;
                EXPECT_EQ(effectiveShading(values, false).mUpgradeDivisor, 1u) << stored;
            }
        }

        TEST_F(SettingsValuesTest, upgradeDivisorSanitizesFile)
        {
            for (const auto& [text, stored] : { std::pair{ "0", 1 }, { "8", 4 } })
            {
                Manager::mUserSettings = { { { "Shaders", "upgrade resolution divisor" }, text } };
                Index index;
                const Values values(index);
                EXPECT_EQ(values.mShaders.mUpgradeResolutionDivisor.get(), stored) << text;
            }
        }

        TEST(SettingsUpgradeExtent, keepsTheCoarserDivisor)
        {
            // Native passes follow the setting.
            EXPECT_EQ(upgradeExtent(2560, 1, 1), 2560u);
            EXPECT_EQ(upgradeExtent(2560, 1, 2), 1280u);
            EXPECT_EQ(upgradeExtent(2560, 1, 4), 640u);
            // Half passes stay half until the setting is coarser.
            EXPECT_EQ(upgradeExtent(1441, 2, 1), 720u);
            EXPECT_EQ(upgradeExtent(1441, 2, 2), 720u);
            EXPECT_EQ(upgradeExtent(1441, 2, 4), 360u);
            EXPECT_EQ(upgradeExtent(3, 1, 4), 1u);
        }

        TEST_F(SettingsValuesTest, classicKeepsSunBlockers)
        {
            Index index;
            Values values(index);
            setUpgrades(values, false);
            values.mShadows.mIndoorShadowOccluderLayers.set(false);
            EXPECT_FALSE(effectiveShading(values, true).mSunBlockers);
            values.mShadows.mIndoorShadowOccluderLayers.set(true);
            EXPECT_TRUE(effectiveShading(values, true).mSunBlockers);
            EXPECT_FALSE(effectiveShading(values, false).mSunBlockers);
        }

        TEST_F(SettingsValuesTest, shouldLoadFromSettingsManager)
        {
            Index index;
            Values values(index);
            EXPECT_EQ(values.mCamera.mFieldOfView.get(), 60);
        }

        TEST_F(SettingsValuesTest, shouldFillIndexOnLoad)
        {
            Index index;
            Values values(index);
            EXPECT_EQ(index.get<float>("Camera", "field of view").get(), 60);
        }

        TEST_F(SettingsValuesTest, constructorShouldThrowExceptionOnMissingSetting)
        {
            Manager::mDefaultSettings.erase({ "Camera", "field of view" });
            Index index;
            EXPECT_THROW([&] { Values values(index); }(), std::runtime_error);
        }

        TEST_F(SettingsValuesTest, constructorShouldSanitize)
        {
            Manager::mUserSettings[std::make_pair("Camera", "field of view")] = "-1";
            Index index;
            Values values(index);
            EXPECT_EQ(values.mCamera.mFieldOfView.get(), 1);
        }

        TEST_F(SettingsValuesTest, constructorWithDefaultShouldDoLookup)
        {
            Manager::mUserSettings[std::make_pair("category", "value")] = "13";
            Index index;
            SettingValue<int> value{ index, "category", "value", 42 };
            EXPECT_EQ(value.get(), 13);
            value.reset();
            EXPECT_EQ(value.get(), 42);
        }

        TEST_F(SettingsValuesTest, constructorWithDefaultShouldSanitize)
        {
            Manager::mUserSettings[std::make_pair("category", "value")] = "2";
            Index index;
            SettingValue<int> value{ index, "category", "value", -1, Settings::makeClampSanitizerInt(0, 1) };
            EXPECT_EQ(value.get(), 1);
            value.reset();
            EXPECT_EQ(value.get(), 0);
        }

        TEST_F(SettingsValuesTest, constructorWithDefaultShouldFallbackToDefault)
        {
            Index index;
            const SettingValue<int> value{ index, "category", "value", 42 };
            EXPECT_EQ(value.get(), 42);
        }

        TEST_F(SettingsValuesTest, moveConstructorShouldSetDefaults)
        {
            Index index;
            Values defaultValues(index);
            Manager::mUserSettings.emplace(std::make_pair("Camera", "field of view"), "61");
            Values values(std::move(defaultValues));
            EXPECT_EQ(values.mCamera.mFieldOfView.get(), 61);
            values.mCamera.mFieldOfView.reset();
            EXPECT_EQ(values.mCamera.mFieldOfView.get(), 60);
        }

        TEST_F(SettingsValuesTest, moveConstructorShouldSanitize)
        {
            Index index;
            Values defaultValues(index);
            Manager::mUserSettings[std::make_pair("Camera", "field of view")] = "-1";
            Values values(std::move(defaultValues));
            EXPECT_EQ(values.mCamera.mFieldOfView.get(), 1);
        }

        TEST_F(SettingsValuesTest, moveConstructorShouldThrowOnMissingSetting)
        {
            Index index;
            SettingValue<int> defaultValue{ index, "category", "value", 42 };
            EXPECT_THROW([&] { SettingValue<int> value(std::move(defaultValue)); }(), std::runtime_error);
        }

        TEST_F(SettingsValuesTest, findShouldThrowExceptionOnTypeMismatch)
        {
            Index index;
            Values values(index);
            EXPECT_THROW(index.find<int>("Camera", "field of view"), std::invalid_argument);
        }

        TEST_F(SettingsValuesTest, findShouldReturnNullptrForAbsentSetting)
        {
            Index index;
            Values values(index);
            EXPECT_EQ(index.find<int>("foo", "bar"), nullptr);
        }

        TEST_F(SettingsValuesTest, getShouldThrowExceptionForAbsentSetting)
        {
            Index index;
            Values values(index);
            EXPECT_THROW(index.get<int>("foo", "bar").get(), std::invalid_argument);
        }

        TEST_F(SettingsValuesTest, setShouldChangeManagerUserSettings)
        {
            Index index;
            Values values(index);
            values.mCamera.mFieldOfView.set(42);
            EXPECT_EQ(Manager::mUserSettings.at({ "Camera", "field of view" }), "42");
            EXPECT_THAT(Manager::mChangedSettings, ElementsAre(std::make_pair("Camera", "field of view")));
        }

        TEST_F(SettingsValuesTest, unknownRendererReadsOpenGL)
        {
            Manager::mUserSettings[std::make_pair("Video", "renderer")] = "vulkan";
            std::ostringstream captured;
            std::streambuf* const previous = std::cout.rdbuf(captured.rdbuf());
            Index index;
            std::unique_ptr<Values> values;
            EXPECT_NO_THROW(values = std::make_unique<Values>(index));
            std::cout.rdbuf(previous);
            ASSERT_NE(values, nullptr);
            EXPECT_EQ(values->mVideo.mRenderer.get(), RendererEntry::OpenGL);
            EXPECT_THAT(captured.str(), HasSubstr("Unknown renderer entry: vulkan"));
        }

        TEST_F(SettingsValuesTest, rendererIgnoresCase)
        {
            Manager::mUserSettings[std::make_pair("Video", "renderer")] = "Vulkan 1.4";
            Index index;
            Values values(index);
            EXPECT_EQ(values.mVideo.mRenderer.get(), RendererEntry::Vulkan14);
        }

        TEST_F(SettingsValuesTest, setShouldNotChangeManagerChangedSettingsForNoChange)
        {
            Index index;
            Values values(index);
            values.mCamera.mFieldOfView.set(values.mCamera.mFieldOfView.get());
            EXPECT_THAT(Manager::mChangedSettings, ElementsAre());
        }

        TEST_F(SettingsValuesTest, journalTypographyDefaultsPreserveExistingAppearance)
        {
            Index index;
            Values values(index);
            EXPECT_EQ(values.mGUI.mJournalFontSize.get(), 0);
            EXPECT_EQ(values.mGUI.mJournalTextAlignment.get(), 0);
            EXPECT_EQ(values.mGUI.mJournalPageNumberFontSize.get(), 0);
            EXPECT_EQ(values.mGUI.mJournalButtonScale.get(), 100);
        }

        TEST_F(SettingsValuesTest, dialogueColoursKeepTheThemeForNormalDialogueByDefault)
        {
            Index index;
            Values values(index);
            EXPECT_TRUE(values.mGUI.mDialogueColouring.get());
            EXPECT_TRUE(values.mGUI.mDialogueUseSystemColour.get());
            EXPECT_TRUE(values.mGUI.mDialogueClassifyNarration.get());
            EXPECT_TRUE(values.mGUI.mJournalColourNarration.get());
            EXPECT_EQ(values.mGUI.mColorDialogueTopic.get(), MyGUI::Colour(0.55f, 0.85f, 0.85f));
            EXPECT_EQ(values.mGUI.mColorDialogueStatNegative.get(), MyGUI::Colour(0.95f, 0.36f, 0.32f));
            const auto& journalNotice = values.mGUI.mColorDialogueJournal.get();
            EXPECT_FLOAT_EQ(journalNotice.red, journalNotice.green);
            EXPECT_FLOAT_EQ(journalNotice.green, journalNotice.blue);
            EXPECT_LT(values.mGUI.mColorJournalNarration.get().red, values.mGUI.mColorDialogueNarration.get().red);
        }

        TEST_F(SettingsValuesTest, dialogueColoursRoundTripAllRolesWithoutChangingOtherInterfaceSettings)
        {
            const auto path = TestingOpenMW::outputFilePath("dialogue-colour-settings.cfg");
            const std::array<std::pair<std::string_view, MyGUI::Colour>, 9> colours{ {
                { "color dialogue normal", MyGUI::Colour(37.f / 255.f, 121.f / 255.f, 231.f / 255.f) },
                { "color dialogue topic", MyGUI::Colour(0.17f, 0.63f, 0.89f) },
                { "color dialogue inventory", MyGUI::Colour(0.13f, 0.37f, 0.61f) },
                { "color dialogue stat", MyGUI::Colour(0.71f, 0.19f, 0.83f) },
                { "color dialogue stat negative", MyGUI::Colour(0.91f, 0.23f, 0.17f) },
                { "color dialogue inventory removal", MyGUI::Colour(0.87f, 0.33f, 0.27f) },
                { "color dialogue narration", MyGUI::Colour(0.21f, 0.51f, 0.81f) },
                { "color dialogue journal", MyGUI::Colour(0.31f, 0.41f, 0.51f) },
                { "color journal narration", MyGUI::Colour(0.11f, 0.22f, 0.33f) },
            } };
            MyGUI::Colour topicColour;
            {
                Index index;
                Values values(index);
                topicColour = values.mGUI.mColorTopicSpecific.get();
                values.mGUI.mDialogueColouring.set(false);
                values.mGUI.mDialogueUseSystemColour.set(false);
                values.mGUI.mDialogueClassifyNarration.set(false);
                values.mGUI.mJournalColourNarration.set(false);
                for (const auto& [name, colour] : colours)
                    index.get<MyGUI::Colour>("GUI", name).set(colour);
                SettingsFileParser parser;
                parser.saveSettingsFile(path, Manager::mUserSettings);
            }

            Manager::mUserSettings.clear();
            SettingsFileParser parser;
            parser.loadSettingsFile(path, Manager::mUserSettings);
            Index index;
            Values values(index);
            EXPECT_FALSE(values.mGUI.mDialogueColouring.get());
            EXPECT_FALSE(values.mGUI.mDialogueUseSystemColour.get());
            EXPECT_FALSE(values.mGUI.mDialogueClassifyNarration.get());
            EXPECT_FALSE(values.mGUI.mJournalColourNarration.get());
            for (const auto& [name, expected] : colours)
            {
                SCOPED_TRACE(name);
                const auto& actual = index.get<MyGUI::Colour>("GUI", name).get();
                EXPECT_NEAR(actual.red, expected.red, 0.000001f);
                EXPECT_NEAR(actual.green, expected.green, 0.000001f);
                EXPECT_NEAR(actual.blue, expected.blue, 0.000001f);
                EXPECT_FLOAT_EQ(actual.alpha, expected.alpha);
            }
            EXPECT_EQ(values.mGUI.mColorTopicSpecific.get(), topicColour);
            EXPECT_EQ(values.mGUI.mJournalFontSize.get(), 0);
            EXPECT_EQ(values.mGUI.mJournalTextAlignment.get(), 0);
            EXPECT_EQ(values.mGUI.mFontSize.get(), 16);
            EXPECT_EQ(values.mGUI.mScalingFactor.get(), 1.f);
        }

        TEST_F(SettingsValuesTest, resettingOneDialogueColourKeepsOtherColoursAndThemeChoice)
        {
            Index index;
            // Mirror StaticValues::initDefaults()/init(): the move captures the
            // default palette before reading the saved user settings.
            Values defaultValues(index);
            const auto defaultStatColour = defaultValues.mGUI.mColorDialogueStat.get();
            const auto defaultNegativeStatColour = defaultValues.mGUI.mColorDialogueStatNegative.get();
            const auto defaultTopicColour = defaultValues.mGUI.mColorDialogueTopic.get();
            const MyGUI::Colour customNormal(0.123456f, 0.345678f, 0.567891f);
            const MyGUI::Colour customInventory(0.15f, 0.35f, 0.75f);
            const MyGUI::Colour customTopic(0.17f, 0.63f, 0.89f);
            Manager::mUserSettings[{ "GUI", "color dialogue normal" }] = "0.123456 0.345678 0.567891 1";
            Manager::mUserSettings[{ "GUI", "color dialogue inventory" }] = "0.15 0.35 0.75 1";
            Manager::mUserSettings[{ "GUI", "color dialogue topic" }] = "0.17 0.63 0.89 1";
            Manager::mUserSettings[{ "GUI", "color dialogue stat" }] = "0.9 0.8 0.7 1";
            Manager::mUserSettings[{ "GUI", "dialogue use system colour" }] = "false";
            Values values(std::move(defaultValues));
            EXPECT_EQ(values.mGUI.mColorDialogueNormal.get(), customNormal);
            EXPECT_EQ(values.mGUI.mColorDialogueInventory.get(), customInventory);
            EXPECT_EQ(values.mGUI.mColorDialogueStat.get(), MyGUI::Colour(0.9f, 0.8f, 0.7f));
            // A saved pre-split stat colour applies only to gains/zero; losses
            // start red without migrating or overwriting the user's colour.
            EXPECT_EQ(values.mGUI.mColorDialogueStatNegative.get(), defaultNegativeStatColour);
            const MyGUI::Colour customNegative(0.8f, 0.2f, 0.1f);
            values.mGUI.mColorDialogueStatNegative.set(customNegative);
            EXPECT_EQ(values.mGUI.mColorDialogueTopic.get(), customTopic);
            EXPECT_FALSE(values.mGUI.mDialogueUseSystemColour.get());
            values.mGUI.mColorDialogueStat.set(MyGUI::Colour::Black);
            index.get<MyGUI::Colour>("GUI", "color dialogue stat").reset();
            EXPECT_EQ(values.mGUI.mColorDialogueStat.get(), defaultStatColour);
            EXPECT_EQ(values.mGUI.mColorDialogueStatNegative.get(), customNegative);
            values.mGUI.mColorDialogueStat.set(MyGUI::Colour::White);
            index.get<MyGUI::Colour>("GUI", "color dialogue stat negative").reset();
            EXPECT_EQ(values.mGUI.mColorDialogueStatNegative.get(), defaultNegativeStatColour);
            EXPECT_EQ(values.mGUI.mColorDialogueStat.get(), MyGUI::Colour::White);
            EXPECT_EQ(values.mGUI.mColorDialogueTopic.get(), customTopic);
            EXPECT_EQ(values.mGUI.mColorDialogueNormal.get(), customNormal);
            EXPECT_EQ(values.mGUI.mColorDialogueInventory.get(), customInventory);
            EXPECT_FALSE(values.mGUI.mDialogueUseSystemColour.get());

            index.get<MyGUI::Colour>("GUI", "color dialogue topic").reset();
            EXPECT_EQ(values.mGUI.mColorDialogueTopic.get(), defaultTopicColour);
            EXPECT_EQ(values.mGUI.mColorDialogueNormal.get(), customNormal);
            EXPECT_EQ(values.mGUI.mColorDialogueInventory.get(), customInventory);
            EXPECT_FALSE(values.mGUI.mDialogueUseSystemColour.get());
        }

        TEST_F(SettingsValuesTest, journalTypographyRoundTripsWithoutChangingGlobalFontOrScale)
        {
            const auto path = TestingOpenMW::outputFilePath("journal-typography-settings.cfg");
            int globalFontSize = 0;
            float globalScale = 0;
            {
                Index index;
                Values values(index);
                globalFontSize = values.mGUI.mFontSize.get();
                globalScale = values.mGUI.mScalingFactor.get();
                values.mGUI.mJournalFontSize.set(12);
                values.mGUI.mJournalTextAlignment.set(3);
                values.mGUI.mJournalPageNumberFontSize.set(14);
                values.mGUI.mJournalButtonScale.set(75);
                SettingsFileParser parser;
                parser.saveSettingsFile(path, Manager::mUserSettings);
            }

            Manager::mUserSettings.clear();
            SettingsFileParser parser;
            parser.loadSettingsFile(path, Manager::mUserSettings);
            Index index;
            Values values(index);
            EXPECT_EQ(values.mGUI.mJournalFontSize.get(), 12);
            EXPECT_EQ(values.mGUI.mJournalTextAlignment.get(), 3);
            EXPECT_EQ(values.mGUI.mJournalPageNumberFontSize.get(), 14);
            EXPECT_EQ(values.mGUI.mJournalButtonScale.get(), 75);
            EXPECT_EQ(values.mGUI.mFontSize.get(), globalFontSize);
            EXPECT_EQ(values.mGUI.mScalingFactor.get(), globalScale);
        }

        TEST_F(SettingsValuesTest, journalTypographyAcceptsEveryOfferedChoice)
        {
            Index index;
            Values values(index);
            for (int size = 10; size <= 24; ++size)
            {
                values.mGUI.mJournalFontSize.set(size);
                EXPECT_EQ(values.mGUI.mJournalFontSize.get(), size);
                values.mGUI.mJournalPageNumberFontSize.set(size);
                EXPECT_EQ(values.mGUI.mJournalPageNumberFontSize.get(), size);
            }
            values.mGUI.mJournalFontSize.set(0);
            EXPECT_EQ(values.mGUI.mJournalFontSize.get(), 0);
            values.mGUI.mJournalPageNumberFontSize.set(0);
            EXPECT_EQ(values.mGUI.mJournalPageNumberFontSize.get(), 0);
            for (int percent = 50; percent <= 100; ++percent)
            {
                values.mGUI.mJournalButtonScale.set(percent);
                EXPECT_EQ(values.mGUI.mJournalButtonScale.get(), percent);
            }
            for (int alignment = 0; alignment < 4; ++alignment)
            {
                values.mGUI.mJournalTextAlignment.set(alignment);
                EXPECT_EQ(values.mGUI.mJournalTextAlignment.get(), alignment);
            }
        }

        TEST_F(SettingsValuesTest, journalTypographyRejectsUnsupportedValues)
        {
            Index index;
            Values values(index);
            for (int size : { -1, 1, 9, 25, 1000 })
            {
                EXPECT_THROW(values.mGUI.mJournalFontSize.set(size), std::runtime_error);
                EXPECT_THROW(values.mGUI.mJournalPageNumberFontSize.set(size), std::runtime_error);
            }
            for (int alignment : { -1, 4, 1000 })
                EXPECT_THROW(values.mGUI.mJournalTextAlignment.set(alignment), std::runtime_error);
            EXPECT_EQ(values.mGUI.mJournalFontSize.get(), 0);
            EXPECT_EQ(values.mGUI.mJournalTextAlignment.get(), 0);
            EXPECT_EQ(values.mGUI.mJournalPageNumberFontSize.get(), 0);
        }

        TEST_F(SettingsValuesTest, journalTypographyClampsButtonScaleWithoutChangingTextSettings)
        {
            Index index;
            Values values(index);
            const int globalFontSize = values.mGUI.mFontSize.get();
            const float globalScale = values.mGUI.mScalingFactor.get();
            values.mGUI.mJournalFontSize.set(12);
            values.mGUI.mJournalTextAlignment.set(3);
            values.mGUI.mJournalPageNumberFontSize.set(14);

            for (int percent : { -1000, 0, 49 })
            {
                values.mGUI.mJournalButtonScale.set(percent);
                EXPECT_EQ(values.mGUI.mJournalButtonScale.get(), 50);
            }
            for (int percent : { 101, 1000 })
            {
                values.mGUI.mJournalButtonScale.set(percent);
                EXPECT_EQ(values.mGUI.mJournalButtonScale.get(), 100);
            }

            EXPECT_EQ(values.mGUI.mJournalFontSize.get(), 12);
            EXPECT_EQ(values.mGUI.mJournalTextAlignment.get(), 3);
            EXPECT_EQ(values.mGUI.mJournalPageNumberFontSize.get(), 14);
            EXPECT_EQ(values.mGUI.mFontSize.get(), globalFontSize);
            EXPECT_EQ(values.mGUI.mScalingFactor.get(), globalScale);
        }

        TEST_F(SettingsValuesTest, messagePositionLoadsSavedValuesAndResetsToOriginalPosition)
        {
            Index index;
            Values defaultValues(index);
            EXPECT_EQ(defaultValues.mGUI.mMessageBoxPosition.get(), 7);
            EXPECT_EQ(defaultValues.mGUI.mMessageBoxHorizontalOffset.get(), 0);
            EXPECT_EQ(defaultValues.mGUI.mMessageBoxVerticalOffset.get(), 0);
            Manager::mUserSettings[{ "GUI", "message box position" }] = "1";
            Manager::mUserSettings[{ "GUI", "message box horizontal offset" }] = "125";
            Manager::mUserSettings[{ "GUI", "message box vertical offset" }] = "-80";
            Values values(std::move(defaultValues));
            EXPECT_EQ(values.mGUI.mMessageBoxPosition.get(), 1);
            EXPECT_EQ(values.mGUI.mMessageBoxHorizontalOffset.get(), 125);
            EXPECT_EQ(values.mGUI.mMessageBoxVerticalOffset.get(), -80);
            values.mGUI.mMessageBoxPosition.reset();
            values.mGUI.mMessageBoxHorizontalOffset.reset();
            values.mGUI.mMessageBoxVerticalOffset.reset();
            EXPECT_EQ(values.mGUI.mMessageBoxPosition.get(), 7);
            EXPECT_EQ(values.mGUI.mMessageBoxHorizontalOffset.get(), 0);
            EXPECT_EQ(values.mGUI.mMessageBoxVerticalOffset.get(), 0);
        }

        TEST_F(SettingsValuesTest, messagePositionRoundTripsWithoutChangingOtherInterfaceSettings)
        {
            const auto path = TestingOpenMW::outputFilePath("message-position-settings.cfg");
            {
                Index index;
                Values values(index);
                values.mGUI.mMessageBoxPosition.set(1);
                values.mGUI.mMessageBoxHorizontalOffset.set(-123);
                values.mGUI.mMessageBoxVerticalOffset.set(87);
                SettingsFileParser parser;
                parser.saveSettingsFile(path, Manager::mUserSettings);
            }
            Manager::mUserSettings.clear();
            SettingsFileParser parser;
            parser.loadSettingsFile(path, Manager::mUserSettings);
            Index index;
            Values values(index);
            EXPECT_EQ(values.mGUI.mMessageBoxPosition.get(), 1);
            EXPECT_EQ(values.mGUI.mMessageBoxHorizontalOffset.get(), -123);
            EXPECT_EQ(values.mGUI.mMessageBoxVerticalOffset.get(), 87);
            EXPECT_EQ(values.mGUI.mJournalFontSize.get(), 0);
            EXPECT_TRUE(values.mGUI.mDialogueColouring.get());
            EXPECT_EQ(values.mGUI.mFontSize.get(), 16);
            EXPECT_EQ(values.mGUI.mScalingFactor.get(), 1.f);
        }

        TEST_F(SettingsValuesTest, messagePositionSanitizesSavedValuesWithoutRejectingOldSettings)
        {
            Manager::mUserSettings[{ "GUI", "message box position" }] = "999";
            Manager::mUserSettings[{ "GUI", "message box horizontal offset" }] = "-99999";
            Manager::mUserSettings[{ "GUI", "message box vertical offset" }] = "99999";
            Index index;
            Values values(index);
            EXPECT_EQ(values.mGUI.mMessageBoxPosition.get(), 7);
            EXPECT_EQ(values.mGUI.mMessageBoxHorizontalOffset.get(), -1000);
            EXPECT_EQ(values.mGUI.mMessageBoxVerticalOffset.get(), 1000);
            for (int anchor = 0; anchor < 9; ++anchor)
            {
                values.mGUI.mMessageBoxPosition.set(anchor);
                EXPECT_EQ(values.mGUI.mMessageBoxPosition.get(), anchor);
            }
        }

        TEST_F(SettingsValuesTest, mapIconsDefaultWithoutAwmAndClampExternalValues)
        {
            // Match Manager::load: capture defaults before applying user values.
            Index index;
            Values defaultValues(index);
            EXPECT_EQ(defaultValues.mMap.mLocationIconSize.get(), 24);
            Manager::mUserSettings[{ "Map", "location icon size" }] = "999";
            Manager::mUserSettings[{ "Map", "location icon colours" }] = "-10";
            Manager::mUserSettings[{ "Map", "location icon categories" }] = "999999";
            Values values(std::move(defaultValues));
            EXPECT_TRUE(values.mMap.mLocationIcons.get());
            EXPECT_TRUE(values.mMap.mLocationEntranceIcons.get());
            EXPECT_TRUE(values.mMap.mLocationIconTooltips.get());
            EXPECT_EQ(values.mMap.mLocationIconSize.get(), 40);
            EXPECT_EQ(values.mMap.mLocationIconColours.get(), 0);
            EXPECT_EQ(values.mMap.mLocationIconCategories.get(), 524287);
            values.mMap.mLocationIconSize.set(-10);
            values.mMap.mLocationIconColours.set(99);
            values.mMap.mLocationIconCategories.set(-1);
            EXPECT_EQ(values.mMap.mLocationIconSize.get(), 16);
            EXPECT_EQ(values.mMap.mLocationIconColours.get(), 2);
            EXPECT_EQ(values.mMap.mLocationIconCategories.get(), 0);
            values.mMap.mLocationIconSize.reset();
            EXPECT_EQ(values.mMap.mLocationIconSize.get(), 24);
        }

        TEST_F(SettingsValuesTest, mapIconSettingsRoundTripWithoutChangingMapResolutionOrDeleveling)
        {
            const auto path = TestingOpenMW::outputFilePath("map-icon-settings.cfg");
            {
                Index index;
                Values values(index);
                values.mMap.mLocationIcons.set(false);
                values.mMap.mLocationEntranceIcons.set(false);
                values.mMap.mLocationIconTooltips.set(false);
                values.mMap.mLocationIconSize.set(33);
                values.mMap.mLocationIconColours.set(2);
                values.mMap.mLocationIconCategories.set(0x12568);
                SettingsFileParser parser;
                parser.saveSettingsFile(path, Manager::mUserSettings);
            }
            Manager::mUserSettings.clear();
            SettingsFileParser parser;
            parser.loadSettingsFile(path, Manager::mUserSettings);
            Index index;
            Values values(index);
            EXPECT_FALSE(values.mMap.mLocationIcons.get());
            EXPECT_FALSE(values.mMap.mLocationEntranceIcons.get());
            EXPECT_FALSE(values.mMap.mLocationIconTooltips.get());
            EXPECT_EQ(values.mMap.mLocationIconSize.get(), 33);
            EXPECT_EQ(values.mMap.mLocationIconColours.get(), 2);
            EXPECT_EQ(values.mMap.mLocationIconCategories.get(), 0x12568);
            EXPECT_EQ(values.mMap.mGlobalMapCellSize.get(), 18);
            EXPECT_EQ(values.mMap.mLocalMapResolution.get(), 256);
            EXPECT_FALSE(values.mGame.mDelevelCreatures.get());
            EXPECT_FALSE(values.mGame.mDelevelItems.get());
        }

        TEST_F(SettingsValuesTest, smartMapDefaultsAndExternalValuesUseSupportedRanges)
        {
            Index index;
            Values defaults(index);
            EXPECT_TRUE(defaults.mMap.mSmartMap.get());
            EXPECT_TRUE(defaults.mMap.mSmartMapInteriors.get());
            EXPECT_TRUE(defaults.mMap.mSmartMapExteriors.get());
            EXPECT_TRUE(defaults.mMap.mSmartMapHostiles.get());
            EXPECT_TRUE(defaults.mMap.mSmartMapLocationNames.get());
            EXPECT_EQ(defaults.mMap.mSmartMapDoorThreshold.get(), 4);
            EXPECT_EQ(defaults.mMap.mSmartMapFightThreshold.get(), 82);
            EXPECT_EQ(defaults.mMap.mSmartMapHostileDistance.get(), 3500);
            Manager::mUserSettings[{ "Map", "smart map door threshold" }] = "-12";
            Manager::mUserSettings[{ "Map", "smart map fight threshold" }] = "999";
            Manager::mUserSettings[{ "Map", "smart map hostile distance" }] = "0";
            Values values(std::move(defaults));
            EXPECT_EQ(values.mMap.mSmartMapDoorThreshold.get(), 1);
            EXPECT_EQ(values.mMap.mSmartMapFightThreshold.get(), 100);
            EXPECT_EQ(values.mMap.mSmartMapHostileDistance.get(), 1000);
            values.mMap.mSmartMapDoorThreshold.set(999);
            values.mMap.mSmartMapFightThreshold.set(0);
            values.mMap.mSmartMapHostileDistance.set(99999);
            EXPECT_EQ(values.mMap.mSmartMapDoorThreshold.get(), 50);
            EXPECT_EQ(values.mMap.mSmartMapFightThreshold.get(), 78);
            EXPECT_EQ(values.mMap.mSmartMapHostileDistance.get(), 7000);
            values.mMap.mSmartMapDoorThreshold.reset();
            values.mMap.mSmartMapFightThreshold.reset();
            values.mMap.mSmartMapHostileDistance.reset();
            EXPECT_EQ(values.mMap.mSmartMapDoorThreshold.get(), 4);
            EXPECT_EQ(values.mMap.mSmartMapFightThreshold.get(), 82);
            EXPECT_EQ(values.mMap.mSmartMapHostileDistance.get(), 3500);
        }

        TEST_F(SettingsValuesTest, smartMapSettingsPersistIndependentlyOfMapAppearance)
        {
            const auto path = TestingOpenMW::outputFilePath("smart-map-settings.cfg");
            {
                Index index;
                Values values(index);
                values.mMap.mSmartMap.set(false);
                values.mMap.mSmartMapInteriors.set(false);
                values.mMap.mSmartMapExteriors.set(false);
                values.mMap.mSmartMapHostiles.set(false);
                values.mMap.mSmartMapLocationNames.set(false);
                values.mMap.mSmartMapDoorThreshold.set(12);
                values.mMap.mSmartMapFightThreshold.set(95);
                values.mMap.mSmartMapHostileDistance.set(6700);
                SettingsFileParser parser;
                parser.saveSettingsFile(path, Manager::mUserSettings);
            }
            Manager::mUserSettings.clear();
            SettingsFileParser parser;
            parser.loadSettingsFile(path, Manager::mUserSettings);
            Index index;
            Values values(index);
            EXPECT_FALSE(values.mMap.mSmartMap.get());
            EXPECT_FALSE(values.mMap.mSmartMapInteriors.get());
            EXPECT_FALSE(values.mMap.mSmartMapExteriors.get());
            EXPECT_FALSE(values.mMap.mSmartMapHostiles.get());
            EXPECT_FALSE(values.mMap.mSmartMapLocationNames.get());
            EXPECT_EQ(values.mMap.mSmartMapDoorThreshold.get(), 12);
            EXPECT_EQ(values.mMap.mSmartMapFightThreshold.get(), 95);
            EXPECT_EQ(values.mMap.mSmartMapHostileDistance.get(), 6700);
            EXPECT_EQ(values.mMap.mGlobalMapCellSize.get(), 18);
            EXPECT_EQ(values.mMap.mLocalMapResolution.get(), 256);
            EXPECT_EQ(values.mMap.mLocationIconSize.get(), 24);
            EXPECT_EQ(values.mMap.mLocalDoorIconSize.get(), 15);
            EXPECT_TRUE(values.mMap.mLocationIcons.get());
        }
    }
}
