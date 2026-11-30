#ifndef OPENMW_COMPONENTS_LIGHTUTIL_H
#define OPENMW_COMPONENTS_LIGHTUTIL_H

#include <cstdint>
#include <vector>

#include <osg/Node>
#include <osg/Vec3f>
#include <osg/Vec4f>
#include <osg/ref_ptr>

#include <components/esm3/refnum.hpp>

namespace osg
{
    class Drawable;
    class Geometry;
    class Group;
    class Image;
    class Light;
    class Node;
}

namespace ESM
{
    struct Light;
}

namespace SceneUtil
{
    class Light;
    class LightSource;
    struct LightCommon;

    std::uint64_t pagedLightId(ESM::RefNum refNum);

    /// physicalAttenuation's constants in lib/light/util.glsl.
    inline constexpr float sPhysicalGain = 2.672f;
    /// The mirror's fixed cap; shaders read the cap setting.
    inline constexpr float sPhysicalCap = 4.f;
    /// Share of the own radius every multiplier lights alike.
    inline constexpr float sPhysicalShared = 0.75f;

    /// Mirrors lib/light/util.glsl.
    /// @param ownRadius The light's radius before any multiplier.
    float physicalAttenuation(
        float constant, float linear, float quadratic, float ownRadius, float radius, float distance);

    /// Interior colour scaled by fill; exteriors keep theirs.
    osg::Vec4f scaleInteriorFill(const osg::Vec4f& colour, float fill, bool interior);

    /// @brief Set up global attenuation settings for a Light.
    /// @param radius The radius of the light source.
    /// @param isExterior Is the light outside? May be used for deciding which attenuation settings to use.
    void configureLight(Light& light, float radius, bool isExterior);

    /// @brief Convert an ESM::Light to a SceneUtil::LightSource, and add it to a sub graph.
    /// @note If the sub graph contains a node named "AttachLight" (case insensitive), then the light is added to that.
    /// Otherwise, the light is attached directly to the root node of the subgraph.
    /// @param node The sub graph to add a light to
    /// @param esmLight The light definition coming from the game files containing radius, color, flicker, etc.
    /// @param lightMask Mask to assign to the newly created LightSource.
    /// @param isExterior Is the light outside? May be used for deciding which attenuation settings to use.
    osg::ref_ptr<LightSource> addLight(
        osg::Group* node, const SceneUtil::LightCommon& esmLight, unsigned int lightMask, bool isExterior);

    /// Whether addLight would mark this mesh's light empty.
    bool isEmptyLightMesh(osg::Node& node);

    /// @brief Convert an ESM::Light to a SceneUtil::LightSource, and return it.
    /// @param esmLight The light definition coming from the game files containing radius, color, flicker, etc.
    /// @param lightMask Mask to assign to the newly created LightSource.
    /// @param isExterior Is the light outside? May be used for deciding which attenuation settings to use.
    /// @param ambient Ambient component of the light.
    osg::ref_ptr<LightSource> createLightSource(const SceneUtil::LightCommon& esmLight, unsigned int lightMask,
        bool isExterior, const osg::Vec4f& ambient = osg::Vec4f(0, 0, 0, 1));

    /// Directions a fixture hides from its light.
    struct FixtureCone
    {
        osg::Vec3f mAxis{ 0.f, 0.f, -1.f };
        /// Above one hides nothing.
        float mCosine = 2.f;
        /// Nearer surfaces face the light.
        float mInner = 0.f;
        /// Distance where the hiding ends.
        float mRange = 0.f;
    };

    /// @param fixture Cone uses this node's space.
    FixtureCone findFixtureCone(osg::Node& fixture, const LightSource& light);

    /// Parts lit through a lamp's glass, like struts and pipes.
    std::vector<const osg::Drawable*> findFixtureReach(osg::Node& fixture, const LightSource& light);

    /// A bright emissive area of a mesh, in its space.
    struct GlowPatch
    {
        osg::Vec3f mCentre;
        osg::Vec3f mNormal;
        /// Half extents across the patch's plane.
        osg::Vec3f mAcross;
        osg::Vec3f mAlong;
        /// Emitted colour times area.
        osg::Vec3f mFlux;
    };

    /// What a surface emits: emission tints its diffuse map.
    struct GlowSurface
    {
        /// Emission times its multiplier.
        osg::Vec3f mEmission;
        const osg::Image* mDiffuse = nullptr;
        unsigned int mDiffuseUnit = 0;
        /// Its glow map adds on top.
        const osg::Image* mGlow = nullptr;
        unsigned int mGlowUnit = 0;
        /// Drawn blended, and whether it writes depth.
        bool mBlended = false;
        bool mDepthWrite = true;
    };

    /// Whether any texel could pass the glow threshold.
    bool mayGlow(const GlowSurface& surface);

    /// Bright triangles merged by cell and facing.
    std::vector<GlowPatch> findGlowPatches(const osg::Geometry& geometry, const GlowSurface& surface);

    /// How a particle system draws, for the light it gives.
    struct ParticleSurface
    {
        /// Emission times its multiplier.
        osg::Vec3f mEmission;
        const osg::Image* mDiffuse = nullptr;
        bool mGlowMap = false;
        /// Blending, added to the frame, weighted by source alpha.
        bool mBlended = false;
        bool mAdditive = false;
        bool mAlphaWeighted = false;
        /// Its object already carries a light.
        bool mLit = false;
    };

    /// Drawn colour and the map's cover; zero for none.
    osg::Vec4f particleGlow(const ParticleSurface& surface);

    /// Whether the path's first transform holds a light.
    bool carriesLight(const osg::NodePath& path);
}

#endif
