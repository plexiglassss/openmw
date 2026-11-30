#include "gpusceneinternal.hpp"

#include <components/misc/osguservalues.hpp>
#include <components/resource/imagemanager.hpp>

namespace MWRender
{
    GpuScene::Id GpuScene::Textures::track(osg::Texture& texture, osg::ref_ptr<osg::Texture>& out)
    {
        out = &texture;
        auto* source = dynamic_cast<osg::Texture2D*>(&texture);
        StorageKey key;
        // Textures without storage stay outside the budget.
        if (source == nullptr || !storage(*source, key))
            return sInvalid;
        if (mDecodedBlocks)
            key.mBytes *= decodedScale(key.mFormat);
        const auto entryKey = std::make_pair(source->getImage(), key);
        const auto found = mProxyIds.find(entryKey);
        if (found != mProxyIds.end())
        {
            const Proxy& entry = mProxies[found->second];
            // Only a demoted entry replaces the source.
            if (entry.mCurrent != 0)
                out = entry.mTexture;
            return found->second;
        }
        Proxy proxy;
        proxy.mImage = source->getImage();
        proxy.mSource = source;
        proxy.mKey = key;
        proxy.mBytes = key.mBytes;
        while (proxy.mFloor + 1 < key.mLevels
            && std::max(key.mWidth >> (proxy.mFloor + 1), key.mHeight >> (proxy.mFloor + 1)) >= 64)
            ++proxy.mFloor;
        Id id;
        if (!mFreeProxies.empty())
        {
            id = mFreeProxies.back();
            mFreeProxies.pop_back();
            mProxies[id] = std::move(proxy);
        }
        else
        {
            id = static_cast<Id>(mProxies.size());
            mProxies.push_back(std::move(proxy));
        }
        mProxyIds.emplace(entryKey, id);
        mProxyBytes += key.mBytes;
        return id;
    }

    void GpuScene::Textures::makeBindless(PendingMaterial& material)
    {
        for (unsigned int i = 0; i < sSlotCount; ++i)
        {
            material.mProxies[i] = sInvalid;
            if (material.mTextures[i] == nullptr)
                continue;
            material.mSamplers[i] = sampler(*material.mTextures[i]);
            osg::ref_ptr<osg::Texture> texture;
            material.mProxies[i] = track(*material.mTextures[i], texture);
            material.mTextures[i] = texture;
        }
        useProxies(material);
    }

    void GpuScene::Textures::useProxies(PendingMaterial& material)
    {
        for (const Id proxy : material.mProxies)
        {
            if (proxy == sInvalid)
                continue;
            Proxy& entry = mProxies[proxy];
            // Maps sharing an entry count one user.
            if (std::find(entry.mMaterials.begin(), entry.mMaterials.end(), material.mIndex) != entry.mMaterials.end())
                continue;
            ++entry.mUsers;
            entry.mMaterials.push_back(material.mIndex);
        }
    }

    void GpuScene::Textures::release(const PendingMaterial& material)
    {
        for (const Id proxy : material.mProxies)
        {
            if (proxy == sInvalid || proxy >= mProxies.size())
                continue;
            Proxy& entry = mProxies[proxy];
            const auto found = std::find(entry.mMaterials.begin(), entry.mMaterials.end(), material.mIndex);
            if (found == entry.mMaterials.end())
                continue;
            entry.mMaterials.erase(found);
            if (entry.mUsers == 0 || --entry.mUsers != 0)
                continue;
            mProxyIds.erase(std::make_pair(entry.mImage.get(), entry.mKey));
            mProxyBytes -= entry.mBytes;
            // Tier zero belongs to the scene.
            for (std::size_t tier = 1; tier < entry.mTiers.size(); ++tier)
                entry.mTiers[tier].mTexture->releaseGLObjects(nullptr);
            entry.mTiers.clear();
            entry.mTexture = nullptr;
            entry.mTemplate = nullptr;
            entry.mSource = nullptr;
            entry.mImage = nullptr;
            // A retire ticket still names the slot.
            if (!entry.mRetiring)
                mFreeProxies.push_back(proxy);
        }
    }

    /// Collects finished tiers and starts one build.
    void GpuScene::Textures::prepareTiers()
    {
        if (mTierWork != nullptr)
        {
            if (!mTierWork->isDone())
                return;
            attachTiers(*mTierWork);
            mTierWork = nullptr;
        }
        std::shared_ptr<TierWork> work = pickTiers();
        if (work == nullptr)
            return;
        if (mWorkQueue == nullptr)
        {
            buildTiers(*work);
            attachTiers(*work);
            return;
        }
        mTierWork = work;
        mWorkQueue->addWorkItem(work);
    }

    /// Builds the template and tier zero.
    void GpuScene::Textures::backProxy(Proxy& proxy)
    {
        proxy.mTemplate = new osg::Texture2D(*proxy.mSource, osg::CopyOp::SHALLOW_COPY);
        proxy.mTemplate->setImage(proxy.mImage);
        proxy.mTemplate->setUnRefImageDataAfterApply(false);
        proxy.mTemplate->setDataVariance(osg::Object::STATIC);
        proxy.mTexture = proxy.mSource;
        proxy.mTiers.push_back({ proxy.mImage, proxy.mSource, proxy.mKey.mBytes });
    }

    std::shared_ptr<GpuScene::Textures::TierWork> GpuScene::Textures::pickTiers()
    {
        for (Id id = 0; id < mProxies.size(); ++id)
        {
            Proxy& proxy = mProxies[id];
            if (proxy.mPrepared || proxy.mImage == nullptr || proxy.mDesired == 0
                || proxy.mDesired < proxy.mTiers.size())
                continue;
            if (proxy.mTiers.empty())
                backProxy(proxy);
            auto work = std::make_shared<TierWork>();
            work->mProxy = id;
            work->mImage = proxy.mImage;
            work->mTemplate = proxy.mTemplate;
            work->mKey = proxy.mKey;
            work->mFloor = proxy.mFloor;
            return work;
        }
        return nullptr;
    }

    /// Runs without the scene mutex.
    void GpuScene::Textures::buildTiers(TierWork& work)
    {
        const osg::Image& source = *work.mImage;
        for (unsigned int level = 1; level <= work.mFloor; ++level)
        {
            osg::ref_ptr<osg::Image> image;
            if (source.isMipmap())
            {
                image = new osg::Image;
                const unsigned int first = source.getMipmapOffset(level);
                image->setImage(std::max(source.s() >> level, 1), std::max(source.t() >> level, 1), 1,
                    source.getInternalTextureFormat(), source.getPixelFormat(), source.getDataType(),
                    const_cast<unsigned char*>(source.getMipmapData(level)), osg::Image::NO_DELETE,
                    source.getPacking());
                osg::Image::MipmapDataType offsets;
                for (unsigned int tail = level + 1; tail < source.getNumMipmapLevels(); ++tail)
                    offsets.push_back(source.getMipmapOffset(tail) - first);
                image->setMipmapLevels(offsets);
                image->setOrigin(source.getOrigin());
            }
            else if (work.mKey.mGenerated)
            {
                image = new osg::Image(source, osg::CopyOp::DEEP_COPY_ALL);
                image->setMipmapLevels({});
                image->scaleImage(std::max(source.s() >> level, 1), std::max(source.t() >> level, 1), 1);
            }
            if (image == nullptr || !image->valid())
                break;
            osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D(*work.mTemplate, osg::CopyOp::SHALLOW_COPY);
            texture->setImage(image);
            texture->setUseHardwareMipMapGeneration(work.mKey.mGenerated);
            texture->setUnRefImageDataAfterApply(false);
            std::size_t bytes = Resource::imageBytes(*image);
            if (work.mKey.mGenerated)
            {
                bytes = 0;
                const unsigned int levels = osg::Image::computeNumberOfMipmapLevels(image->s(), image->t());
                for (unsigned int mip = 0; mip < levels; ++mip)
                    bytes += osg::Image::computeImageSizeInBytes(std::max(image->s() >> mip, 1),
                        std::max(image->t() >> mip, 1), 1, image->getPixelFormat(), image->getDataType(),
                        image->getPacking());
            }
            work.mTiers.push_back({ image, texture, bytes });
        }
    }

    void GpuScene::Textures::attachTiers(TierWork& work)
    {
        if (work.mProxy >= mProxies.size())
            return;
        Proxy& proxy = mProxies[work.mProxy];
        // The slot may hold another proxy.
        if (proxy.mTiers.empty() || proxy.mImage != work.mImage || proxy.mPrepared)
            return;
        for (Proxy::Tier& tier : work.mTiers)
        {
            if (mDecodedBlocks)
                tier.mBytes *= decodedScale(tier.mImage->getPixelFormat());
            proxy.mTiers.push_back(std::move(tier));
        }
        proxy.mPrepared = true;
        proxy.mFloor = static_cast<unsigned int>(proxy.mTiers.size() - 1);
        proxy.mDesired = std::min(proxy.mDesired, proxy.mFloor);
    }

    void GpuScene::Textures::switchTier(GpuScene& scene, Id proxyId, unsigned int tier)
    {
        Proxy& proxy = mProxies[proxyId];
        if (tier >= proxy.mTiers.size() || tier == proxy.mCurrent || proxy.mRetiring)
            return;
        const osg::ref_ptr<osg::Texture2D> oldTexture = proxy.mTexture;
        const std::size_t oldBytes = proxy.mBytes;
        const std::size_t newBytes = proxy.mTiers[tier].mBytes;
        bool changed = false;
        for (const Id material : proxy.mMaterials)
        {
            if (material >= scene.mMaterials.size() || scene.mMaterialStates[material] == MaterialState::Published)
                continue;
            PendingMaterial pending = scene.mMaterials[material];
            for (unsigned int map = 0; map < sSlotCount; ++map)
                if (pending.mProxies[map] == proxyId)
                    pending.mTextures[map] = proxy.mTiers[tier].mTexture;
            if (scene.mMaterialRequested[material])
                scene.mPendingMaterials.push_back(pending);
            scene.mMaterials[material] = std::move(pending);
            changed = true;
        }
        if (!changed)
            return;
        PendingRetire retired;
        retired.mMaterial.mIndex = sInvalid;
        retired.mMaterial.mProxies.fill(sInvalid);
        // The fence frees the old storage.
        retired.mMaterial.mTextures[0] = oldTexture;
        retired.mBytes = oldBytes;
        mPendingBytes += oldBytes;
        retired.mProxy = proxyId;
        scene.mPendingRetired.push_back(std::move(retired));
        mProxyBytes = mProxyBytes - oldBytes + newBytes;
        proxy.mTexture = proxy.mTiers[tier].mTexture;
        proxy.mBytes = newBytes;
        proxy.mCurrent = tier;
        proxy.mDesired = tier;
        proxy.mRetiring = true;
        ++mMipChanges;
    }

    void GpuScene::Textures::manage(GpuScene& scene, unsigned int frame)
    {
        if (!mResolved || mBudgetBytes == 0)
            return;
        const auto active = [&](const Proxy& proxy) {
            return std::any_of(proxy.mMaterials.begin(), proxy.mMaterials.end(), [&](Id material) {
                return material < scene.mMaterialStates.size()
                    && scene.mMaterialStates[material] != MaterialState::Published
                    && (scene.mMaterialUsers[material] != 0 || frame <= scene.mMaterialLast[material] + 3);
            });
        };
        for (Proxy& proxy : mProxies)
            for (const Id material : proxy.mMaterials)
                if (material < scene.mMaterialLast.size())
                    proxy.mLastVisible = std::max(proxy.mLastVisible, scene.mMaterialLast[material]);

        // Retiring bytes leave after their fence.
        const std::size_t available = budget();
        while (mProxyBytes > available)
        {
            Id candidate = sInvalid;
            for (Id id = 0; id < mProxies.size(); ++id)
            {
                const Proxy& proxy = mProxies[id];
                if (proxy.mImage == nullptr || proxy.mRetiring || !active(proxy) || proxy.mCurrent >= proxy.mFloor)
                    continue;
                if (candidate == sInvalid || proxy.mLastVisible < mProxies[candidate].mLastVisible)
                    candidate = id;
            }
            if (candidate == sInvalid)
                break;
            Proxy& proxy = mProxies[candidate];
            proxy.mDesired = proxy.mCurrent + 1;
            if (proxy.mDesired >= proxy.mTiers.size() && proxy.mImage->isMipmap())
            {
                // Supplied mip levels need no pixel processing.
                if (proxy.mTiers.empty())
                    backProxy(proxy);
                auto work = std::make_shared<TierWork>();
                work->mProxy = candidate;
                work->mImage = proxy.mImage;
                work->mTemplate = proxy.mTemplate;
                work->mKey = proxy.mKey;
                work->mFloor = proxy.mFloor;
                buildTiers(*work);
                attachTiers(*work);
            }
            if (proxy.mDesired >= proxy.mTiers.size())
                break;
            switchTier(scene, candidate, proxy.mDesired);
        }

        const std::size_t promoteLimit = available * 85 / 100;
        while (mProxyBytes + mPendingBytes < promoteLimit)
        {
            Id candidate = sInvalid;
            for (Id id = 0; id < mProxies.size(); ++id)
            {
                const Proxy& proxy = mProxies[id];
                if (proxy.mImage == nullptr || proxy.mRetiring || !active(proxy) || proxy.mCurrent == 0)
                    continue;
                const std::size_t projected
                    = mProxyBytes + mPendingBytes - proxy.mBytes + proxy.mTiers[proxy.mCurrent - 1].mBytes;
                if (projected > promoteLimit)
                    continue;
                if (candidate == sInvalid || proxy.mLastVisible > mProxies[candidate].mLastVisible)
                    candidate = id;
            }
            if (candidate == sInvalid)
                break;
            switchTier(scene, candidate, mProxies[candidate].mCurrent - 1);
        }
    }

    std::unique_ptr<GpuScene::MaterialSource> GpuScene::makeSource(const std::vector<const osg::StateSet*>& statePath,
        const osg::Program& program, [[maybe_unused]] bool sharedUv) const
    {
        auto source = std::make_unique<MaterialSource>();
#ifdef OPENMW_USE_VULKAN
        if (!sharedUv)
            if (const auto described = mShaderManager.describeProgram(program))
                source->mUvMask
                    = Shader::ShaderManager::objectUvMask(described->mTemplate, described->mDefines).value_or(0);
#endif
        source->mPath = statePath;
        const auto uniform = [&](const char* name) {
            return resolvePair<osg::StateSet::RefUniformPair>(
                statePath, [&](const osg::StateSet& stateSet) { return stateSet.getUniformPair(name); });
        };
        source->mMaterial = resolvePair<osg::StateSet::RefAttributePair>(statePath,
            [](const osg::StateSet& stateSet) { return stateSet.getAttributePair(osg::StateAttribute::MATERIAL); });
        for (unsigned int i = 0; i < sSlotCount; ++i)
        {
            source->mMaps[i] = uniform(slotName(i));
            source->mUnits[i] = mShaderManager.getSamplerUnit(program, slotName(i)).value_or(-1);
        }
        source->mEnvMapColor = uniform("envMapColor");
        source->mAlphaRef = uniform("alphaRef");
        source->mLumaBias = uniform("envMapLumaBias");
        source->mAlpha = uniform("alpha");
        source->mActorFade = uniform("actorFade");
        source->mEffectFade = uniform("effectFade");
        source->mBumpMatrix = uniform("bumpMapMatrix");
        source->mSunAmbient = uniform("sun.ambient");
        for (unsigned int i = 0; i < source->mTexMats.size(); ++i)
            source->mTexMats[i] = uniform(sTexMatNames[i]);
        return source;
    }

    GpuScene::PendingMaterial GpuScene::makeMaterial(MaterialSource& source, Id index)
    {
        PendingMaterial material;
        material.mIndex = index;
        material.mComposite = source.mComposite;
        material.mProxies.fill(sInvalid);
        GpuMaterial& record = material.mRecord;
        std::memset(&record, 0, sizeof(record));
        for (unsigned int i = 0; i < sSlotCount; ++i)
        {
            const int unit = uniformValue(source.mMaps[i], source.mUnits[i]);
            if (!source.mMapsInitialized || source.mUnits[i] != unit)
            {
                source.mUnits[i] = unit;
                source.mTextures[i] = unit < 0
                    ? nullptr
                    : resolvePair<osg::StateSet::RefAttributePair>(source.mPath, [&](const osg::StateSet& stateSet) {
                          return stateSet.getTextureAttributePair(unit, osg::StateAttribute::TEXTURE);
                      });
            }
            if (source.mTextures[i] != nullptr)
                material.mTextures[i] = dynamic_cast<osg::Texture*>(source.mTextures[i]->first.get());
            material.mSources[i] = material.mTextures[i].get();
        }
        source.mMapsInitialized = true;
        const SceneUtil::Material* sceneMaterial = source.mMaterial == nullptr
            ? nullptr
            : dynamic_cast<const SceneUtil::Material*>(source.mMaterial->first.get());
        const SceneUtil::Material& mat = sceneMaterial != nullptr ? *sceneMaterial : *mDefaultMaterial;
        put(record.mDiffuse, mat.getDiffuse());
        put(record.mAmbient, mat.getAmbient());
        put(record.mSpecular, mat.getSpecular());
        put(record.mEmission, mat.getEmission());
        put(record.mEnvMapColor, uniformValue(source.mEnvMapColor, osg::Vec4f(1, 1, 1, 1)));
        record.mParams[0] = mat.getShininess();
        record.mParams[1] = mat.getEmissiveMultiplier();
        record.mParams[2] = mat.getSpecularStrength();
        record.mParams[3] = uniformValue(source.mAlphaRef, 0.f);
        const osg::Vec2f lumaBias = uniformValue(source.mLumaBias, osg::Vec2f(0, 0));
        record.mLumaBias[0] = lumaBias.x();
        record.mLumaBias[1] = lumaBias.y();
        record.mAlpha = uniformValue(source.mAlpha, 1.f) * (1.f - uniformValue(source.mEffectFade, 0.f));
        record.mActorFade = uniformValue(source.mActorFade, 1.f);
        const osg::Matrix2 bumpMatrix = uniformValue(source.mBumpMatrix, osg::Matrix2(1, 0, 0, 1));
        for (int i = 0; i < 4; ++i)
            record.mBumpMatrix[i] = bumpMatrix[i];
        record.mModes[0] = static_cast<std::int32_t>(mat.getVertexColorMode());
        // Spell effects light with their own sun ambient.
        if (source.mSunAmbient != nullptr)
        {
            put(record.mSunAmbient, uniformValue(source.mSunAmbient, osg::Vec4f()));
            record.mSunAmbient[3] = 1.f;
        }
        // Texture unit per map, four bits each.
        std::uint32_t unitsLow = 0;
        std::uint32_t unitsHigh = 0;
        for (unsigned int i = 0; i < sMapCount; ++i)
        {
            const std::uint32_t unit = source.mUnits[i] > 0 ? static_cast<std::uint32_t>(source.mUnits[i]) & 15u : 0u;
            if (i < 8)
                unitsLow |= unit << (i * 4);
            else
                unitsHigh |= unit << ((i - 8) * 4);
        }
        record.mModes[1] = static_cast<std::int32_t>(unitsLow);
        record.mModes[2] = static_cast<std::int32_t>(unitsHigh);
        record.mModes[3] = static_cast<std::int32_t>(source.mUvMask);
        // Backlit leaves let the sun through.
        for (const osg::StateSet* state : source.mPath)
        {
            bool foliage = false;
            if (state->getUserValue(Misc::OsgUserValues::sFoliage, foliage) && foliage)
                record.mModes[3] |= 1;
            // Bit 30 past the units: a glow keeps its light.
            bool glow = false;
            if (state->getUserValue(Misc::OsgUserValues::sGlow, glow) && glow)
                record.mModes[2] |= std::int32_t{ 1 } << 30;
        }
        for (unsigned int unit = 0; unit < 8; ++unit)
        {
            const osg::Matrixf texMat = uniformValue(source.mTexMats[unit], osg::Matrixf::identity());
            for (int row = 0; row < 2; ++row)
                for (int col = 0; col < 4; ++col)
                    record.mTexMatRows[unit * 2 + row][col] = texMat(col, row);
        }
        // Bit 16 + map: same transform as the diffuse map.
        const auto unitOf = [&](unsigned int map) -> std::size_t {
            return map < 8 ? (unitsLow >> (map * 4)) & 15u : (unitsHigh >> ((map - 8) * 4)) & 15u;
        };
        const std::size_t diffuseUnit = unitOf(0);
        for (unsigned int map = 1; map < Shader::sObjectMapCount; ++map)
        {
            const std::size_t unit = unitOf(map);
            const bool same = unit == diffuseUnit
                || (unit < 8 && diffuseUnit < 8
                    && std::memcmp(record.mTexMatRows[unit * 2], record.mTexMatRows[diffuseUnit * 2], sizeof(float) * 8)
                        == 0);
            if (same)
                record.mModes[2] |= std::int32_t{ 1 } << (16 + map);
        }
        return material;
    }

    void GpuScene::refreshMaterialLocked(Id material, unsigned int frame, bool samplers)
    {
        if (material >= mMaterials.size() || mMaterialFrames[material] == frame)
            return;
        mMaterialFrames[material] = frame;
        if (mMaterialSources[material] == nullptr)
            return;
        PendingMaterial pending = makeMaterial(*mMaterialSources[material], material);
        const PendingMaterial& current = mMaterials[material];
        const bool sameMaps = pending.mSources == current.mSources;
        const auto changed = [&] {
            if (std::memcmp(&pending.mRecord, &current.mRecord, sizeof(GpuMaterial)) != 0)
                return true;
            for (unsigned int i = 0; i < sSlotCount; ++i)
                if (pending.mTextures[i].get() != current.mTextures[i].get())
                    return true;
            return false;
        };
        if (!samplers && sameMaps && std::memcmp(&pending.mRecord, &current.mRecord, sizeof(GpuMaterial)) == 0)
            return;
        if (sameMaps && !samplers)
        {
            // Unchanged maps keep their tracked state.
            pending.mTextures = current.mTextures;
            pending.mSamplers = current.mSamplers;
            pending.mProxies = current.mProxies;
        }
        else
            mTextures->makeBindless(pending);
        if (!samplers && !changed())
            return;
        PendingMaterial retired = current;
        for (unsigned int i = 0; i < sSlotCount; ++i)
        {
            if (retired.mProxies[i] == pending.mProxies[i])
                retired.mProxies[i] = sInvalid;
        }
        if (std::any_of(retired.mProxies.begin(), retired.mProxies.end(), [](Id id) { return id != sInvalid; }))
            mPendingRetired.push_back(PendingRetire{ std::move(retired), false });
        mMaterials[material] = pending;
        noteGlowLocked(material);
        if (mMaterialRequested[material])
            mPendingMaterials.push_back(std::move(pending));
    }

    void GpuScene::refreshSamplers()
    {
        if (!isSupported())
            return;
        std::lock_guard<std::mutex> lock(mMutex);
        for (const Id material : mActiveMaterials)
        {
            mMaterialFrames[material] = std::numeric_limits<unsigned int>::max();
            refreshMaterialLocked(material, mLifetimeFrame, true);
        }
    }

    void GpuScene::addMaterialLocked(Id material)
    {
        if (material >= mMaterialStates.size() || mMaterialStates[material] == MaterialState::Published)
            return;
        ++mMaterialUsers[material];
        mMaterialStates[material] = MaterialState::Active;
    }

    void GpuScene::requestMaterialLocked(Id material)
    {
        if (mMaterialRequested[material])
            return;
        mPendingMaterials.push_back(mMaterials[material]);
        mMaterialRequested[material] = true;
    }

    void GpuScene::dropMaterialLocked(Id material)
    {
        if (material < mMaterialUsers.size() && mMaterialUsers[material] != 0)
            --mMaterialUsers[material];
    }

    void GpuScene::markMaterialLocked(Id material, unsigned int frame)
    {
        if (material >= mMaterialStates.size() || mMaterialStates[material] == MaterialState::Published)
            return;
        requestMaterialLocked(material);
        if (mMaterialLast[material] == frame)
            return;
        mMaterialLast[material] = std::max(mMaterialLast[material], frame);
        mMaterialStates[material] = MaterialState::Active;
    }

    bool GpuScene::liveMaterialLocked(Id material, std::uint32_t generation) const
    {
        return material < mMaterialStates.size() && mMaterialStates[material] != MaterialState::Published
            && mMaterialGenerations[material] == generation;
    }

    void GpuScene::retireMaterialsLocked(unsigned int frame)
    {
        constexpr unsigned int grace = 3;
        // Publishing erases the slot from the list.
        for (std::size_t i = mActiveMaterials.size(); i-- > 0;)
        {
            const Id material = mActiveMaterials[i];
            MaterialState& state = mMaterialStates[material];
            if (mMaterialUsers[material] != 0 || frame <= mMaterialLast[material] + grace)
            {
                state = MaterialState::Active;
                continue;
            }
            if (state == MaterialState::Active)
            {
                state = MaterialState::Queued;
                continue;
            }
            publishMaterialLocked(material);
        }
        std::erase_if(mFailedSurfaces, [&](const auto& entry) { return frame > entry.second + grace; });
    }

    /// Retires the slot; the id returns after its final fence.
    void GpuScene::publishMaterialLocked(Id material)
    {
        const auto surface = mSurfaces.find(mMaterialPaths[material]);
        if (surface != mSurfaces.end())
        {
            dropBucketLocked(surface->second.mBucket);
            mSurfaces.erase(surface);
        }
        std::erase(mActiveMaterials, material);
        ++mMaterialGenerations[material];
        for (auto& [path, live] : mLiveMaterials)
            std::erase(live.mMaterials, material);
        std::erase_if(mPendingMaterials, [&](const PendingMaterial& pending) { return pending.mIndex == material; });
        mPendingRetired.push_back(PendingRetire{ std::move(mMaterials[material]), true });
        mMaterials[material] = PendingMaterial{};
        mMaterials[material].mIndex = material;
        noteGlowLocked(material);
        mMaterialSources[material].reset();
        mMaterialPaths[material].clear();
        mMaterialStates[material] = MaterialState::Published;
    }
}
