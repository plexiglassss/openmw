#include "lightningbolt.hpp"

#include <osg/Array>
#include <osg/PrimitiveSet>
#include <osg/Vec2f>

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>

#include <components/misc/rng.hpp>

namespace MWRender::Clockwork
{
    namespace
    {
        /// The trunk's mean coarse step count from the cloud base.
        constexpr float sMainSteps = 26.f;
        constexpr std::size_t sMainMost = 96;
        /// Sideways lean of one step, and of the trunk's drift.
        constexpr float sStepLean = 0.85f;
        constexpr float sDriftStep = 0.15f;
        constexpr float sDriftMost = 0.35f;
        /// Ribbon half width of the closest strike's trunk.
        constexpr float sTrunkWidth = 0.006f;
        /// Trunk steps stay under this angle: a few pixels.
        constexpr float sFineStep = 0.0048f;
        /// Branches and twigs refine coarser, being fainter.
        constexpr float sBranchFineStep = 1.6f * sFineStep;
        constexpr float sTwigFineStep = 2.2f * sFineStep;
        /// Midpoint offsets against their segment's length, first level.
        constexpr float sRoughness = 0.3f;
        /// Finer levels bend less: straight runs, sharp kinks.
        constexpr float sRoughnessFalloff = 0.8f;
        constexpr int sMostLevels = 8;
        /// Coarse steps of branches and twigs, and twigs per branch.
        constexpr std::size_t sBranchFewest = 3;
        constexpr std::size_t sBranchMost = 8;
        constexpr std::size_t sTwigFewest = 2;
        constexpr std::size_t sTwigMost = 5;
        constexpr std::size_t sMostTwigs = 2;
        constexpr float sBranchLean = 0.5f;
        /// A fork's width and glow against its parent's.
        constexpr float sForkShare = 0.55f;
        /// The trunk's top share that fades into the cloud.
        constexpr float sCloudFade = 0.15f;
        /// Halo centres 1.2 Gaussian widths apart; see sky.frag.
        constexpr float sHaloSpacing = 1.2f * 0.4f * sBoltHaloWidth;
        constexpr float sCircle = 6.28318530717958647692f;
        /// Leans toward the eye would read as rising.
        constexpr float sAwayShare = 0.3f;
        /// Horizon samples: heading step, nearest and next distance.
        constexpr float sHorizonHeading = 0.02f;
        constexpr float sHorizonNearest = 32.f;
        constexpr float sHorizonGrowth = 1.2f;
        /// Headings past the lower trunk's that the horizon covers.
        constexpr float sLandingPad = 0.03f;
        constexpr int sLandingPasses = 3;

        /// Zero to one; std distributions differ between libraries.
        float uniform(Misc::Rng::Generator& prng)
        {
            using Generator = Misc::Rng::Generator;
            return static_cast<float>(prng() - Generator::min())
                / (static_cast<float>(Generator::max() - Generator::min()) + 1.f);
        }

        std::size_t pick(Misc::Rng::Generator& prng, std::size_t fewest, std::size_t most)
        {
            const auto span = static_cast<float>(most - fewest + 1);
            return std::min(most, fewest + static_cast<std::size_t>(uniform(prng) * span));
        }

        float angleBetween(const osg::Vec3f& first, const osg::Vec3f& second)
        {
            return std::atan2((first ^ second).length(), first * second);
        }

        float smoothStep(float edge0, float edge1, float value)
        {
            const float t = std::clamp((value - edge0) / (edge1 - edge0), 0.f, 1.f);
            return t * t * (3.f - 2.f * t);
        }

        /// A level lean, mostly across the view.
        struct Lean
        {
            osg::Vec3f mAcross;
            osg::Vec3f mAway;

            osg::Vec3f operator()(Misc::Rng::Generator& prng, float most) const
            {
                const float heading = sCircle * uniform(prng);
                const float length = most * uniform(prng);
                return mAcross * (std::cos(heading) * length) + mAway * (std::sin(heading) * length * sAwayShare);
            }
        };

        float level(const osg::Vec3f& point)
        {
            return std::hypot(point.x(), point.y());
        }

        /// Height over the ground, which falls away at a slope.
        float aboveGround(const osg::Vec3f& point, float slope)
        {
            return point.z() - slope * level(point);
        }

        /// One step down; the ground cuts the last.
        osg::Vec3f stepDown(const osg::Vec3f& from, osg::Vec3f direction, float length, float slope)
        {
            direction.normalize();
            osg::Vec3f to = from + direction * length;
            const float before = aboveGround(from, slope);
            const float after = aboveGround(to, slope);
            if (after < 0.f && before > 0.f)
            {
                to = from + (to - from) * (before / (before - after));
                to.z() = slope * level(to);
            }
            return to;
        }

        /// Midpoint displacement until each step spans at most fine.
        void refine(const osg::Vec3f& from, const osg::Vec3f& to, float fine, float slope, int depth,
            Misc::Rng::Generator& prng, std::vector<osg::Vec3f>& out)
        {
            if (depth >= sMostLevels || angleBetween(from, to) <= fine)
            {
                out.push_back(to);
                return;
            }
            osg::Vec3f middle = (from + to) * 0.5f;
            // Across the segment as the eye sees it.
            osg::Vec3f across = (to - from) ^ middle;
            const float length = across.length();
            const float roughness = sRoughness * std::pow(sRoughnessFalloff, static_cast<float>(depth));
            if (length > 0.f)
                middle += across * ((to - from).length() * roughness * (2.f * uniform(prng) - 1.f) / length);
            middle.z() = std::max(middle.z(), slope * level(middle));
            refine(from, middle, fine, slope, depth + 1, prng, out);
            refine(middle, to, fine, slope, depth + 1, prng, out);
        }

        std::vector<osg::Vec3f> refined(
            const std::vector<osg::Vec3f>& coarse, float fine, float slope, Misc::Rng::Generator& prng)
        {
            std::vector<osg::Vec3f> result{ coarse.front() };
            for (std::size_t index = 1; index < coarse.size(); ++index)
                refine(coarse[index - 1], coarse[index], fine, slope, 0, prng, result);
            return result;
        }

        /// A fork's coarse path, leaning to one side.
        std::vector<osg::Vec3f> fork(const osg::Vec3f& root, std::size_t steps, float step, float slope,
            const Lean& lean, Misc::Rng::Generator& prng)
        {
            // Sideways, so the fork never reads as rising.
            const float side = uniform(prng) < 0.5f ? -1.f : 1.f;
            const osg::Vec3f outward = lean.mAcross * (side * sBranchLean * (0.6f + 1.4f * uniform(prng)));
            std::vector<osg::Vec3f> path{ root };
            while (path.size() <= steps && aboveGround(path.back(), slope) > 0.f)
            {
                const osg::Vec3f direction = osg::Vec3f(0.f, 0.f, -1.f) + outward + lean(prng, sStepLean);
                path.push_back(stepDown(path.back(), direction, step * (0.6f + 0.8f * uniform(prng)), slope));
            }
            return path;
        }

        /// Compass heading of a direction, radians.
        float headingOf(const osg::Vec3f& direction)
        {
            return std::atan2(direction.x(), direction.y());
        }

        /// The trunk's path and what its forks share.
        struct Trunk
        {
            std::vector<osg::Vec3f> mPath;
            osg::Vec3f mTop;
            float mStep = 0.f;
            float mWidth = 0.f;
            float mSlope = 0.f;
            Lean mLean;
        };

        /// The trunk, drawing first from the strike's generator.
        Trunk walkTrunk(Misc::Rng::Generator& prng, const osg::Vec3f& light, float ground)
        {
            osg::Vec3f toward = light;
            toward.normalize();
            osg::Vec3f heading(toward.x(), toward.y(), 0.f);
            if (heading.normalize() <= 0.f)
                heading = osg::Vec3f(0.f, 1.f, 0.f);
            // A vertical channel lights from half its top's elevation.
            const float elevation = std::asin(std::clamp(toward.z(), 0.f, 1.f));
            const float rise = std::clamp(2.f * elevation, sBoltLowest, sBoltHighest);
            Trunk trunk;
            // The strike stands one unit away, topped by cloud.
            trunk.mTop = heading + osg::Vec3f(0.f, 0.f, std::tan(rise));
            trunk.mStep = trunk.mTop.z() / sMainSteps;
            trunk.mWidth = sTrunkWidth * (0.6f + 0.4f * std::sin(rise));
            trunk.mLean = Lean{ osg::Vec3f(heading.y(), -heading.x(), 0.f), heading };
            // The ground falls away with distance at this slope.
            trunk.mSlope = std::tan(std::min(ground, 0.f));

            const osg::Vec3f& top = trunk.mTop;
            std::vector<osg::Vec3f> walk{ top };
            osg::Vec3f drift;
            while (walk.size() < sMainMost && aboveGround(walk.back(), trunk.mSlope) > 0.f)
            {
                // The drift wanders but stays under the top.
                osg::Vec3f away = walk.back() - top;
                away.z() = 0.f;
                drift += trunk.mLean(prng, sDriftStep) - away / top.z();
                if (drift.length() > sDriftMost)
                    drift *= sDriftMost / drift.length();
                const osg::Vec3f direction = osg::Vec3f(0.f, 0.f, -1.f) + drift + trunk.mLean(prng, sStepLean);
                walk.push_back(
                    stepDown(walk.back(), direction, trunk.mStep * (0.6f + 0.8f * uniform(prng)), trunk.mSlope));
            }
            walk.back().z() = trunk.mSlope * level(walk.back());
            trunk.mPath = refined(walk, sFineStep, trunk.mSlope, prng);
            return trunk;
        }
    }

    BoltShape makeBolt(std::uint32_t seed, const osg::Vec3f& light, float ground)
    {
        Misc::Rng::Generator prng(seed);
        const Trunk walked = walkTrunk(prng, light, ground);
        const osg::Vec3f& top = walked.mTop;
        const float step = walked.mStep;
        const float width = walked.mWidth;
        const float slope = walked.mSlope;
        const Lean& lean = walked.mLean;

        BoltShape shape;
        shape.mTop = top;
        shape.mTop.normalize();
        shape.mPoints.reserve(sBoltPoints);
        const auto place = [&](const std::vector<osg::Vec3f>& path, std::uint32_t depth, auto&& look) {
            shape.mChannels.push_back(
                { static_cast<std::uint32_t>(shape.mPoints.size()), static_cast<std::uint32_t>(path.size()), depth });
            const float last = static_cast<float>(path.size() - 1);
            for (std::size_t index = 0; index < path.size(); ++index)
            {
                osg::Vec3f position = path[index];
                position.normalize();
                const auto [pointWidth, glow] = look(static_cast<float>(index) / last);
                shape.mPoints.push_back({ position * sBoltDistance, pointWidth, glow });
            }
        };

        // The trunk narrows and dims where it leaves the cloud.
        const std::vector<osg::Vec3f>& trunk = walked.mPath;
        place(trunk, 0, [&](float along) {
            const float cloud = 0.45f + 0.55f * smoothStep(0.f, sCloudFade, along);
            return std::pair(width * cloud, cloud);
        });

        // Forks thin and dim with depth and along their length.

        const std::size_t branches = pick(prng, sBoltFewestBranches, sBoltMostBranches);
        const std::size_t upper = std::max<std::size_t>(2, trunk.size() * 2 / 3);
        for (std::size_t branch = 0; branch < branches; ++branch)
        {
            const std::size_t from = pick(prng, 1, upper - 1);
            const std::size_t steps = pick(prng, sBranchFewest, sBranchMost);
            const std::vector<osg::Vec3f> path
                = refined(fork(trunk[from], steps, 0.8f * step, slope, lean, prng), sBranchFineStep, slope, prng);
            const std::size_t twigs = pick(prng, 0, sMostTwigs);
            if (path.size() < 2 || shape.mPoints.size() + path.size() > sBoltPoints)
                continue;
            const BoltPoint root = shape.mPoints[from];
            place(path, 1, [&](float along) {
                return std::pair(sForkShare * root.mWidth * (1.f - 0.7f * along),
                    sForkShare * root.mGlow * std::pow(1.f - along, 1.3f));
            });
            const BoltChannel parent = shape.mChannels.back();
            for (std::size_t twig = 0; twig < twigs; ++twig)
            {
                // Twigs leave the branch's first two thirds.
                const std::size_t at = pick(prng, 1, std::max<std::size_t>(1, path.size() * 2 / 3));
                const std::size_t twigSteps = pick(prng, sTwigFewest, sTwigMost);
                const std::vector<osg::Vec3f> twigPath
                    = refined(fork(path[at], twigSteps, 0.5f * step, slope, lean, prng), sTwigFineStep, slope, prng);
                if (twigPath.size() < 2 || shape.mPoints.size() + twigPath.size() > sBoltPoints)
                    continue;
                const BoltPoint twigRoot = shape.mPoints[parent.mFirst + at];
                place(twigPath, 2, [&](float along) {
                    return std::pair(sForkShare * twigRoot.mWidth * (1.f - 0.7f * along),
                        sForkShare * twigRoot.mGlow * std::pow(1.f - along, 1.3f));
                });
            }
        }

        // Glow centres evenly spaced along the trunk.
        const BoltChannel& main = shape.mChannels.front();
        float length = 0.f;
        for (std::uint32_t index = main.mFirst + 1; index < main.mFirst + main.mCount; ++index)
            length += angleBetween(shape.mPoints[index - 1].mPosition, shape.mPoints[index].mPosition);
        const float spacing = std::max(sHaloSpacing, length / static_cast<float>(sBoltHaloPoints - 1));
        shape.mHalo.push_back(shape.mPoints[main.mFirst].mPosition);
        float next = spacing;
        float travelled = 0.f;
        for (std::uint32_t index = main.mFirst + 1; index < main.mFirst + main.mCount; ++index)
        {
            const osg::Vec3f& from = shape.mPoints[index - 1].mPosition;
            const osg::Vec3f& to = shape.mPoints[index].mPosition;
            const float span = angleBetween(from, to);
            while (next <= travelled + span && shape.mHalo.size() + 1 < sBoltHaloPoints)
            {
                osg::Vec3f centre = from + (to - from) * ((next - travelled) / std::max(span, 1e-9f));
                centre.normalize();
                shape.mHalo.push_back(centre * sBoltDistance);
                next += spacing;
            }
            travelled += span;
        }
        shape.mHalo.push_back(shape.mPoints[main.mFirst + main.mCount - 1].mPosition);
        return shape;
    }

    namespace
    {
        /// The highest land along one heading, radians.
        float landHorizon(const BoltGround& ground, const osg::Vec3f& eye, float heading, float reach)
        {
            const float east = std::sin(heading);
            const float north = std::cos(heading);
            float highest = -std::numeric_limits<float>::max();
            float distance = sHorizonNearest;
            while (true)
            {
                const float height = ground(eye.x() + east * distance, eye.y() + north * distance);
                highest = std::max(highest, std::atan2(height - eye.z(), distance));
                if (distance >= reach)
                    break;
                distance = std::min(distance * sHorizonGrowth, reach);
            }
            return highest;
        }

        /// The lowest over grid headings, shared between passes.
        float lowestHorizon(const BoltGround& ground, const osg::Vec3f& eye, float from, float to, float reach,
            std::unordered_map<int, float>& known)
        {
            float lowest = std::numeric_limits<float>::max();
            const int last = static_cast<int>(std::ceil(to / sHorizonHeading));
            for (int index = static_cast<int>(std::floor(from / sHorizonHeading)); index <= last; ++index)
            {
                const auto [found, added] = known.try_emplace(index, 0.f);
                if (added)
                    found->second = landHorizon(ground, eye, static_cast<float>(index) * sHorizonHeading, reach);
                lowest = std::min(lowest, found->second);
            }
            return lowest;
        }
    }

    float boltHorizon(const BoltGround& ground, const osg::Vec3f& eye, float from, float to, float reach)
    {
        std::unordered_map<int, float> known;
        return lowestHorizon(ground, eye, from, to, reach, known);
    }

    BoltShape landBolt(
        std::uint32_t seed, const osg::Vec3f& light, const BoltGround& ground, const osg::Vec3f& eye, float reach)
    {
        std::unordered_map<int, float> known;
        const float heading = headingOf(light);
        float floor = std::min(lowestHorizon(ground, eye, heading, heading, reach, known), 0.f) - sBoltLanding;
        for (int pass = 0; pass < sLandingPasses; ++pass)
        {
            // The headings the trunk's lower quarter spans; forks aside.
            Misc::Rng::Generator prng(seed);
            const std::vector<osg::Vec3f> trunk = walkTrunk(prng, light, floor).mPath;
            float left = 0.f;
            float right = 0.f;
            for (std::size_t index = trunk.size() * 3 / 4; index < trunk.size(); ++index)
            {
                const float offset = std::remainder(headingOf(trunk[index]) - heading, sCircle);
                left = std::min(left, offset);
                right = std::max(right, offset);
            }
            const float horizon
                = lowestHorizon(ground, eye, heading + left - sLandingPad, heading + right + sLandingPad, reach, known);
            const float lowest = std::min(horizon, 0.f) - sBoltLanding;
            if (lowest >= floor)
                break;
            floor = lowest;
        }
        return makeBolt(seed, light, floor);
    }

    osg::Vec3f boltGlowColour(const osg::Vec3f& fog)
    {
        const osg::Vec3f violet(0.55f, 0.5f, 1.f);
        const float peak = std::max({ fog.x(), fog.y(), fog.z() });
        if (peak < 1e-3f)
            return violet;
        // The air's hue at full value, without its brightness.
        return violet * (1.f - sBoltFogTint) + fog * (sBoltFogTint / peak);
    }

    osg::ref_ptr<osg::Geometry> boltGeometry(const BoltShape& shape, float distance)
    {
        const float scale = distance / sBoltDistance;
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
        osg::ref_ptr<osg::Vec4ubArray> colours = new osg::Vec4ubArray;
        osg::ref_ptr<osg::Vec2Array> across = new osg::Vec2Array;
        osg::ref_ptr<osg::DrawElementsUShort> triangles = new osg::DrawElementsUShort(GL_TRIANGLES);
        const auto level
            = [](float value) { return static_cast<unsigned char>(std::lround(std::clamp(value, 0.f, 1.f) * 255.f)); };
        for (const BoltChannel& channel : shape.mChannels)
        {
            // Green marks a fork: it follows the branch glow.
            const unsigned char branch = channel.mDepth > 0 ? 255 : 0;
            for (std::uint32_t index = 0; index < channel.mCount; ++index)
            {
                const BoltPoint& point = shape.mPoints[channel.mFirst + index];
                const osg::Vec3f& before = shape.mPoints[channel.mFirst + (index > 0 ? index - 1 : 0)].mPosition;
                const osg::Vec3f& after
                    = shape.mPoints[channel.mFirst + std::min(index + 1, channel.mCount - 1)].mPosition;
                // Across each neighbouring segment as the eye sees it.
                osg::Vec3f into = (point.mPosition - before) ^ point.mPosition;
                osg::Vec3f outOf = (after - point.mPosition) ^ point.mPosition;
                into.normalize();
                outOf.normalize();
                if (index == 0)
                    into = outOf;
                if (index + 1 == channel.mCount)
                    outOf = into;
                // A mitred joint, bevelled past twice the width.
                osg::Vec3f side = into + outOf;
                if (side.normalize() <= 0.f)
                    side = into;
                side *= point.mWidth * distance / std::max(side * into, 0.5f);
                const auto base = static_cast<unsigned short>(vertices->size());
                vertices->push_back(point.mPosition * scale - side);
                vertices->push_back(point.mPosition * scale + side);
                colours->push_back(osg::Vec4ub(level(point.mGlow), branch, 0, 255));
                colours->push_back(osg::Vec4ub(level(point.mGlow), branch, 0, 255));
                across->push_back(osg::Vec2f(-1.f, 0.f));
                across->push_back(osg::Vec2f(1.f, 0.f));
                if (index == 0)
                    continue;
                const auto previous = static_cast<unsigned short>(base - 2);
                const auto shared = static_cast<unsigned short>(base - 1);
                const auto next = static_cast<unsigned short>(base + 1);
                for (const unsigned short corner : { previous, shared, base, shared, next, base })
                    triangles->push_back(corner);
            }
        }
        // Blue marks the halo: quads facing the eye.
        const BoltChannel& main = shape.mChannels.front();
        const float extent = sBoltHaloWidth * distance;
        for (std::size_t index = 0; index < shape.mHalo.size(); ++index)
        {
            const osg::Vec3f centre = shape.mHalo[index] * scale;
            osg::Vec3f toward = centre;
            toward.normalize();
            osg::Vec3f up = osg::Vec3f(0.f, 0.f, 1.f) - toward * toward.z();
            up.normalize();
            const osg::Vec3f right = toward ^ up;
            // The trunk's glow where the centre lies.
            const std::size_t along = main.mFirst
                + std::min<std::size_t>(
                    main.mCount - 1, index * main.mCount / std::max<std::size_t>(1, shape.mHalo.size() - 1));
            const unsigned char glow = level(shape.mPoints[along].mGlow);
            const auto base = static_cast<unsigned short>(vertices->size());
            for (const auto& [x, y] :
                { std::pair(-1.f, -1.f), std::pair(1.f, -1.f), std::pair(1.f, 1.f), std::pair(-1.f, 1.f) })
            {
                vertices->push_back(centre + (right * x + up * y) * extent);
                colours->push_back(osg::Vec4ub(glow, 0, 255, 255));
                across->push_back(osg::Vec2f(x, y));
            }
            for (const int corner : { 0, 1, 2, 0, 2, 3 })
                triangles->push_back(static_cast<unsigned short>(base + corner));
        }
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        geometry->setVertexArray(vertices);
        geometry->setColorArray(colours, osg::Array::BIND_PER_VERTEX);
        geometry->setTexCoordArray(0, across, osg::Array::BIND_PER_VERTEX);
        geometry->addPrimitiveSet(triangles);
        return geometry;
    }
}
