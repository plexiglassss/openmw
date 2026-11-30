#ifndef OPENMW_MWRENDER_CLOCKWORK_SCENE_LIGHTNINGBOLT_H
#define OPENMW_MWRENDER_CLOCKWORK_SCENE_LIGHTNINGBOLT_H

#include <osg/Geometry>
#include <osg/Vec3f>
#include <osg/ref_ptr>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace MWRender::Clockwork
{
    /// A point along a lightning channel.
    struct BoltPoint
    {
        /// From the eye, at the sky's distance.
        osg::Vec3f mPosition;
        /// Half width of the ribbon, in radians.
        float mWidth = 0.f;
        /// Brightness against the trunk's.
        float mGlow = 0.f;
    };

    /// One channel: the trunk, a branch or a twig.
    struct BoltChannel
    {
        std::uint32_t mFirst = 0;
        std::uint32_t mCount = 0;
        /// Zero for the trunk, one for branches, two for twigs.
        std::uint32_t mDepth = 0;

        bool operator==(const BoltChannel& other) const = default;
    };

    /// One strike's channels and the glow along its trunk.
    struct BoltShape
    {
        std::vector<BoltPoint> mPoints;
        /// The trunk first.
        std::vector<BoltChannel> mChannels;
        /// Glow centres along the trunk, at the sky's distance.
        std::vector<osg::Vec3f> mHalo;
        /// Toward the channel's top at the cloud base.
        osg::Vec3f mTop;
    };

    /// Sky units from the eye; the sun sits at 1000.
    inline constexpr float sBoltDistance = 900.f;
    /// Points in every channel together; two vertices each.
    inline constexpr std::size_t sBoltPoints = 1024;
    inline constexpr std::size_t sBoltFewestBranches = 2;
    inline constexpr std::size_t sBoltMostBranches = 5;
    /// Glow centres along the trunk; four vertices each.
    inline constexpr std::size_t sBoltHaloPoints = 96;
    /// The halo's half width, in radians.
    inline constexpr float sBoltHaloWidth = 0.045f;
    /// The lowest and highest channel tops, in radians.
    inline constexpr float sBoltLowest = 0.17f;
    inline constexpr float sBoltHighest = 1.309f;
    /// How far under the land's horizon the trunk ends, radians.
    inline constexpr float sBoltLanding = 0.03f;

    /// Cloud-to-ground leader under the light; ground: end elevation, radians.
    BoltShape makeBolt(std::uint32_t seed, const osg::Vec3f& light, float ground = 0.f);

    /// Land or water height at a world xy.
    using BoltGround = std::function<float(float, float)>;

    /// Lowest land horizon over compass headings within reach, radians.
    float boltHorizon(const BoltGround& ground, const osg::Vec3f& eye, float from, float to, float reach);

    /// A bolt whose trunk ends hidden behind the land.
    BoltShape landBolt(
        std::uint32_t seed, const osg::Vec3f& light, const BoltGround& ground, const osg::Vec3f& eye, float reach);

    /// The glow's share of the fog colour's hue.
    inline constexpr float sBoltFogTint = 0.75f;

    /// Mirrors boltGlowColour in sky.frag: violet, tinted by the fog.
    osg::Vec3f boltGlowColour(const osg::Vec3f& fog);

    /// Eye-facing ribbons and glows at distance; nearer land hides them.
    osg::ref_ptr<osg::Geometry> boltGeometry(const BoltShape& shape, float distance = sBoltDistance);
}

#endif
