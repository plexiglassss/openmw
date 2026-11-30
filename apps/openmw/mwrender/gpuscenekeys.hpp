#ifndef OPENMW_MWRENDER_GPUSCENEKEYS_H
#define OPENMW_MWRENDER_GPUSCENEKEYS_H

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <tuple>

#include <osg/Image>
#include <osg/ImageStream>
#include <osg/StateSet>
#include <osg/Texture2D>
#include <osg/Texture>
#include <osg/Vec4d>
#include <osg/Vec4i>

namespace MWRender
{
    /// The cull's stage bin: an unnested bin leaves its parent's.
    inline const osg::StateSet* surfaceBin(std::span<const osg::StateSet* const> statePath)
    {
        const osg::StateSet* bin = nullptr;
        bool overridden = false;
        for (const osg::StateSet* stateSet : statePath)
        {
            const int mode = stateSet->getRenderBinMode();
            if (stateSet->useRenderBinDetails() && !stateSet->getBinName().empty()
                && (bin == nullptr || !stateSet->getNestRenderBins())
                && (!overridden || (mode & osg::StateSet::PROTECTED_RENDERBIN_DETAILS) != 0))
                bin = stateSet;
            overridden = overridden || (mode & osg::StateSet::OVERRIDE_RENDERBIN_DETAILS) != 0;
        }
        return bin;
    }

    inline void applySurfaceBin(osg::StateSet& state, const osg::StateSet& bin)
    {
        state.setRenderingHint(bin.getRenderingHint());
        state.setRenderBinDetails(bin.getBinNumber(), bin.getBinName(), bin.getRenderBinMode());
        state.setNestRenderBins(bin.getNestRenderBins());
    }

    inline osg::ref_ptr<osg::StateSet> mergeSurfaceState(std::span<const osg::StateSet* const> statePath)
    {
        osg::ref_ptr<osg::StateSet> merged = new osg::StateSet;
        for (const osg::StateSet* stateSet : statePath)
            merged->merge(*stateSet);
        if (const osg::StateSet* bin = surfaceBin(statePath))
            applySurfaceBin(*merged, *bin);
        return merged;
    }

    struct StorageKey
    {
        int mWidth = 0;
        int mHeight = 0;
        GLint mInternal = 0;
        GLint mImageInternal = 0;
        GLenum mFormat = 0;
        GLenum mType = 0;
        unsigned int mPacking = 0;
        unsigned int mLevels = 0;
        bool mGenerated = false;
        bool mResize = false;
        std::array<int, 4> mSwizzle{};
        std::size_t mBytes = 0;

        bool operator<(const StorageKey& right) const
        {
            return std::tie(mWidth, mHeight, mInternal, mImageInternal, mFormat, mType, mPacking, mLevels, mGenerated,
                       mResize, mSwizzle, mBytes)
                < std::tie(right.mWidth, right.mHeight, right.mInternal, right.mImageInternal, right.mFormat,
                    right.mType, right.mPacking, right.mLevels, right.mGenerated, right.mResize, right.mSwizzle,
                    right.mBytes);
        }
    };

    struct SamplerKey
    {
        int mWrapS = 0;
        int mWrapT = 0;
        int mWrapR = 0;
        int mMinFilter = 0;
        int mMagFilter = 0;
        float mAnisotropy = 1.f;
        float mMinLod = 0.f;
        float mMaxLod = 0.f;
        float mLodBias = 0.f;
        std::array<double, 4> mBorder{};
        bool mCompare = false;
        int mCompareFunc = 0;
        int mCompareMode = 0;

        bool operator<(const SamplerKey& right) const
        {
            return std::tie(mWrapS, mWrapT, mWrapR, mMinFilter, mMagFilter, mAnisotropy, mMinLod, mMaxLod, mLodBias,
                       mBorder, mCompare, mCompareFunc, mCompareMode)
                < std::tie(right.mWrapS, right.mWrapT, right.mWrapR, right.mMinFilter, right.mMagFilter,
                    right.mAnisotropy, right.mMinLod, right.mMaxLod, right.mLodBias, right.mBorder, right.mCompare,
                    right.mCompareFunc, right.mCompareMode);
        }

        bool operator==(const SamplerKey& right) const { return !(*this < right) && !(right < *this); }
    };

    inline SamplerKey samplerKey(const osg::Texture& texture)
    {
        SamplerKey result;
        result.mWrapS = texture.getWrap(osg::Texture::WRAP_S);
        result.mWrapT = texture.getWrap(osg::Texture::WRAP_T);
        result.mWrapR = texture.getWrap(osg::Texture::WRAP_R);
        result.mMinFilter = texture.getFilter(osg::Texture::MIN_FILTER);
        result.mMagFilter = texture.getFilter(osg::Texture::MAG_FILTER);
        result.mAnisotropy = texture.getMaxAnisotropy();
        result.mMinLod = texture.getMinLOD();
        result.mMaxLod = texture.getMaxLOD();
        result.mLodBias = texture.getLODBias();
        const osg::Vec4d border = texture.getBorderColor();
        for (int i = 0; i < 4; ++i)
            result.mBorder[i] = border[i];
        result.mCompare = texture.getShadowComparison();
        result.mCompareFunc = texture.getShadowCompareFunc();
        result.mCompareMode = texture.getShadowTextureMode();
        return result;
    }

    /// Bytes a BC byte takes once decoded to texels.
    inline std::size_t decodedScale(unsigned int pixelFormat)
    {
        switch (pixelFormat)
        {
            case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
            case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
                return 8;
            case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
            case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
            case GL_COMPRESSED_RGBA_BPTC_UNORM:
            case GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM:
                return 4;
            case GL_COMPRESSED_RED_RGTC1_EXT:
            case GL_COMPRESSED_RED_GREEN_RGTC2_EXT:
                return 2;
            default:
                return 1;
        }
    }

    inline bool storage(const osg::Texture2D& texture, StorageKey& key, const char** reason = nullptr)
    {
        const auto reject = [&](const char* why) {
            if (reason != nullptr)
                *reason = why;
            return false;
        };
        const osg::Image* image = texture.getImage();
        if (image == nullptr || !image->valid() || image->s() <= 0 || image->t() <= 0)
            return reject("no image data");
        if (image->r() != 1)
            return reject("3d image");
        if (dynamic_cast<const osg::ImageStream*>(image) != nullptr)
            return reject("image stream");
        if (image->getDataVariance() == osg::Object::DYNAMIC)
            return reject("dynamic image");
        if (texture.getSubloadCallback() != nullptr)
            return reject("subload callback");
        if (texture.getDataVariance() == osg::Object::DYNAMIC)
            return reject("dynamic texture");
        if (texture.getBorderWidth() != 0)
            return reject("texture border");
        const unsigned int pixelFormat = image->getPixelFormat();
        const bool compressed = image->isCompressed() || pixelFormat == GL_COMPRESSED_RGBA_BPTC_UNORM
            || pixelFormat == GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM;
        key.mWidth = image->s();
        key.mHeight = image->t();
        key.mImageInternal = image->getInternalTextureFormat();
        if (compressed)
        {
            // Store compressed blocks in their own format.
            key.mInternal = key.mImageInternal;
            switch (key.mInternal)
            {
                case 0x84E9: // generic compressed alpha
                case 0x84EA: // generic compressed luminance
                case 0x84EB: // generic luminance alpha
                case 0x84EC: // generic compressed intensity
                case 0x84ED: // generic compressed rgb
                case 0x84EE: // generic compressed rgba
                case 0x8C48: // generic compressed srgb
                case 0x8C49: // generic srgb alpha
                    return reject("reinterpret");
                default:
                    break;
            }
        }
        else
            key.mInternal = texture.selectSizedInternalFormat(image);
        if (osg::Texture::isCompressedInternalFormat(key.mInternal) != compressed)
            return reject("reinterpret");
        key.mFormat = pixelFormat;
        key.mType = image->getDataType();
        key.mPacking = image->getPacking();
        key.mResize = texture.getResizeNonPowerOfTwoHint();
        const osg::Vec4i swizzle = texture.getSwizzle();
        for (int i = 0; i < 4; ++i)
            key.mSwizzle[i] = swizzle[i];
        if (!compressed && key.mFormat == GL_ALPHA)
        {
            key.mInternal = GL_R8;
            key.mFormat = GL_RED;
            for (int i = 0; i < 4; ++i)
            {
                if (swizzle[i] == GL_ALPHA)
                    key.mSwizzle[i] = GL_RED;
                else if (swizzle[i] == GL_RED || swizzle[i] == GL_GREEN || swizzle[i] == GL_BLUE)
                    key.mSwizzle[i] = GL_ONE;
            }
        }
        const unsigned int complete = osg::Image::computeNumberOfMipmapLevels(image->s(), image->t());
        if (image->isMipmap())
        {
            key.mLevels = image->getNumMipmapLevels();
            if (key.mLevels > complete)
                return reject("mips");
        }
        else if (texture.getUseHardwareMipMapGeneration() && !compressed)
        {
            key.mLevels = complete;
            key.mGenerated = true;
        }
        else
            key.mLevels = 1;
        key.mBytes = image->getTotalSizeInBytesIncludingMipmaps();
        if (key.mGenerated || compressed)
        {
            key.mBytes = 0;
            for (unsigned int level = 0; level < key.mLevels; ++level)
                key.mBytes += osg::Image::computeImageSizeInBytes(std::max(image->s() >> level, 1),
                    std::max(image->t() >> level, 1), 1, key.mFormat, key.mType, image->getPacking());
        }
        if (key.mInternal == 0 || key.mFormat == 0 || key.mType == 0 || key.mBytes == 0)
            return reject("format");
        return true;
    }
}

#endif
