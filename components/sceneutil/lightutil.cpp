#include "lightutil.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <utility>
#include <vector>

#include <osg/Geometry>
#include <osg/Group>
#include <osg/Image>
#include <osg/PositionAttitudeTransform>
#include <osg/TriangleFunctor>
#include <osg/TriangleIndexFunctor>

#include <osgParticle/ParticleSystem>

#include <components/esm3/loadligh.hpp>
#include <components/fallback/fallback.hpp>
#include <components/sceneutil/lightcommon.hpp>

#include "lightcontroller.hpp"
#include "lightmanager.hpp"
#include "positionattitudetransform.hpp"
#include "visitor.hpp"

namespace
{
    class CheckEmptyLightVisitor : public osg::NodeVisitor
    {
    public:
        CheckEmptyLightVisitor()
            : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
        {
        }

        void apply(osg::Drawable& drawable) override
        {
            if (!mEmpty)
                return;

            if (dynamic_cast<const osgParticle::ParticleSystem*>(&drawable))
                mEmpty = false;
            else
                traverse(drawable);
        }

        void apply(osg::Geometry& geometry) override { mEmpty = false; }

        bool mEmpty = true;
    };

    // Larger meshes keep an open light.
    constexpr std::size_t sFixtureTriangles = 4096;
    // Rings of rays, ten degrees apart.
    constexpr int sFixtureRings = 9;
    constexpr int sFixtureSpokes = 8;
    // One piece hides this share of a housing's cone.
    constexpr float sFixtureShare = 0.7f;
    // Rays that measure a lamp's inner radius.
    constexpr int sReachRays = 64;
    // Most ray tests allowed for one fixture.
    constexpr std::size_t sReachTests = std::size_t{ 1 } << 20;
    // Blended hits nearer than this are flame cards.
    constexpr float sGlassDistance = 1.f;
    // Nearer hits are marker quads through the light.
    constexpr float sMarkerDistance = 1e-3f;

    struct CollectTriangle
    {
        void operator()(const osg::Vec3& a, const osg::Vec3& b, const osg::Vec3& c, bool = false)
        {
            mTriangles->push_back({ a * mMatrix, b * mMatrix, c * mMatrix });
        }

        std::vector<std::array<osg::Vec3f, 3>>* mTriangles = nullptr;
        osg::Matrixf mMatrix;
    };

    using Triangle = std::array<osg::Vec3f, 3>;

    /// One drawable's triangles, the light at the origin.
    struct FixturePart
    {
        const osg::Drawable* mDrawable = nullptr;
        /// Glass and flames let light through.
        bool mBlend = false;
        std::vector<Triangle> mTriangles;
    };

    /// A fixture's parts and the light among them.
    class FixtureVisitor : public osg::NodeVisitor
    {
    public:
        explicit FixtureVisitor(const osg::Node& light)
            : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
            , mLight(&light)
        {
        }

        void apply(osg::Node& node) override
        {
            if (&node == mLight)
                mOrigin = osg::Vec3f() * osg::computeLocalToWorld(getNodePath());
            else
                traverse(node);
        }

        void apply(osg::Geometry& geometry) override
        {
            if (mOpaque > sFixtureTriangles)
                return;
            FixturePart& part = mParts.emplace_back();
            part.mDrawable = &geometry;
            for (const osg::Node* node : getNodePath())
                if (node->getStateSet() != nullptr
                    && (node->getStateSet()->getMode(GL_BLEND) & osg::StateAttribute::ON) != 0)
                    part.mBlend = true;
            osg::TriangleFunctor<CollectTriangle> functor;
            functor.mTriangles = &part.mTriangles;
            functor.mMatrix = osg::computeLocalToWorld(getNodePath());
            geometry.accept(functor);
            if (!part.mBlend)
                mOpaque += part.mTriangles.size();
        }

        /// Moves triangles into the light's frame; false if too many.
        bool centre()
        {
            if (mOpaque > sFixtureTriangles)
                return false;
            for (FixturePart& part : mParts)
                for (Triangle& triangle : part.mTriangles)
                    for (osg::Vec3f& corner : triangle)
                        corner -= mOrigin;
            return true;
        }

        std::vector<FixturePart> mParts;
        std::size_t mOpaque = 0;
        osg::Vec3f mOrigin;

    private:
        const osg::Node* mLight;
    };

    /// Distance to a two-sided hit, or zero.
    float hitDistance(const Triangle& triangle, const osg::Vec3f& direction)
    {
        const osg::Vec3f edge1 = triangle[1] - triangle[0];
        const osg::Vec3f edge2 = triangle[2] - triangle[0];
        const osg::Vec3f p = direction ^ edge2;
        const float det = edge1 * p;
        if (std::abs(det) < 1e-6f)
            return 0.f;
        const osg::Vec3f t = -triangle[0];
        const float u = (t * p) / det;
        const osg::Vec3f q = t ^ edge1;
        const float v = (direction * q) / det;
        if (u < 0.f || v < 0.f || u + v > 1.f)
            return 0.f;
        return std::max((edge2 * q) / det, 0.f);
    }

    /// Connected pieces of a mesh, one id per triangle.
    std::vector<std::size_t> findPieces(const std::vector<Triangle>& triangles)
    {
        std::vector<std::size_t> pieces(triangles.size());
        std::iota(pieces.begin(), pieces.end(), std::size_t{ 0 });
        const auto root = [&](std::size_t index) {
            while (pieces[index] != index)
                index = pieces[index] = pieces[pieces[index]];
            return index;
        };
        // Corners rounding to the same hundredth of a unit match.
        std::vector<std::pair<std::array<long, 3>, std::size_t>> corners;
        corners.reserve(triangles.size() * 3);
        for (std::size_t index = 0; index < triangles.size(); ++index)
            for (const osg::Vec3f& corner : triangles[index])
                corners.push_back({ { std::lround(corner.x() * 100.f), std::lround(corner.y() * 100.f),
                                        std::lround(corner.z() * 100.f) },
                    index });
        std::sort(corners.begin(), corners.end());
        for (std::size_t corner = 1; corner < corners.size(); ++corner)
            if (corners[corner].first == corners[corner - 1].first)
                pieces[root(corners[corner].second)] = root(corners[corner - 1].second);
        for (std::size_t index = 0; index < triangles.size(); ++index)
            pieces[index] = root(index);
        return pieces;
    }

    /// Emitted luma a triangle needs to glow.
    constexpr float sGlowLuma = 0.3f;
    /// Glowing triangles merge within cells this wide.
    constexpr float sGlowCell = 256.f;
    /// A patch's least flux; eyes and runes stay out.
    constexpr float sGlowFlux = 400.f;
    /// Wider UV spans read the map's mean.
    constexpr float sGlowSpan = 0.5f;
    /// Bigger meshes read map means only.
    constexpr std::size_t sGlowSampled = 4096;
    /// A particle's least luma where its map is drawn.
    constexpr float sParticleLuma = 0.1f;

    float glowLuma(const osg::Vec3f& colour)
    {
        return 0.2126f * colour.x() + 0.7152f * colour.y() + 0.0722f * colour.z();
    }

    osg::Vec3f texelAt(const osg::Image& image, const osg::Vec2f& uv)
    {
        const auto wrap = [](float value, int size) {
            const float unit = value - std::floor(value);
            return static_cast<unsigned int>(
                std::clamp(static_cast<int>(unit * static_cast<float>(size)), 0, size - 1));
        };
        const osg::Vec4f texel = image.getColor(wrap(uv.x(), image.s()), wrap(uv.y(), image.t()));
        return osg::Vec3f(texel.r(), texel.g(), texel.b());
    }

    /// One map's colours over the mesh's triangles.
    class GlowMap
    {
    public:
        GlowMap(const osg::Geometry& geometry, const osg::Image* image, unsigned int unit)
        {
            if (image == nullptr || image->data() == nullptr || image->s() <= 0 || image->t() <= 0)
                return;
            mImage = image;
            mUvs = dynamic_cast<const osg::Vec2Array*>(geometry.getTexCoordArray(unit));
            constexpr int side = 8;
            mMean = osg::Vec3f();
            for (int y = 0; y < side; ++y)
                for (int x = 0; x < side; ++x)
                    mMean += texelAt(*image, osg::Vec2f((x + 0.5f) / side, (y + 0.5f) / side));
            mMean /= static_cast<float>(side * side);
        }

        /// White without an image.
        osg::Vec3f colour(const std::array<unsigned int, 3>& corners, bool sampled) const
        {
            if (mImage == nullptr || mUvs == nullptr || !sampled
                || std::ranges::any_of(corners, [&](unsigned int index) { return index >= mUvs->size(); }))
                return mMean;
            const std::array<osg::Vec2f, 3> uvs{ (*mUvs)[corners[0]], (*mUvs)[corners[1]], (*mUvs)[corners[2]] };
            for (int axis = 0; axis < 2; ++axis)
            {
                const auto [low, high] = std::minmax({ uvs[0][axis], uvs[1][axis], uvs[2][axis] });
                if (high - low > sGlowSpan)
                    return mMean;
            }
            // The centre, then halfway to each corner.
            constexpr std::array<std::array<float, 3>, 4> weights{ { { 1.f / 3, 1.f / 3, 1.f / 3 },
                { 2.f / 3, 1.f / 6, 1.f / 6 }, { 1.f / 6, 2.f / 3, 1.f / 6 }, { 1.f / 6, 1.f / 6, 2.f / 3 } } };
            osg::Vec3f sum;
            for (const auto& weight : weights)
                sum += texelAt(*mImage, uvs[0] * weight[0] + uvs[1] * weight[1] + uvs[2] * weight[2]);
            return sum / static_cast<float>(weights.size());
        }

    private:
        const osg::Image* mImage = nullptr;
        const osg::Vec2Array* mUvs = nullptr;
        osg::Vec3f mMean{ 1.f, 1.f, 1.f };
    };

    struct TriangleList
    {
        std::vector<std::array<unsigned int, 3>>* mOut = nullptr;
        void operator()(unsigned int a, unsigned int b, unsigned int c) const { mOut->push_back({ a, b, c }); }
    };

    /// Glowing triangles of one cell and facing.
    struct GlowCell
    {
        osg::Vec3f mCentre;
        osg::Vec3f mNormal;
        osg::Vec3f mFlux;
        float mArea = 0.f;
        std::vector<std::array<unsigned int, 3>> mTriangles;
    };
}

namespace SceneUtil
{

    std::uint64_t pagedLightId(ESM::RefNum refNum)
    {
        if (!refNum.hasContentFile())
            return 0;
        return (static_cast<std::uint64_t>(refNum.mContentFile) + 1) << 32 | refNum.mIndex;
    }

    float physicalAttenuation(
        float constant, float linear, float quadratic, float ownRadius, float radius, float distance)
    {
        // Gain and window fit the pool at the shipped multiplier.
        const float fitted = ownRadius * sDefaultLightRadiusMultiplier;
        const float reference = fitted / 3.f;
        const float vanilla = 1.f / (constant + linear * reference + quadratic * reference * reference);
        const float intensity = sPhysicalGain * vanilla * reference * reference;
        // Past the shared part the window stretches to the radius.
        const float inner = ownRadius * sPhysicalShared;
        const float reach = radius - inner;
        const float past = std::clamp((distance - inner) / reach, 0.f, 1.f);
        const float bend = (reach / (fitted - inner) - 1.f) * past;
        const float edge
            = distance <= inner ? distance / fitted : 1.f - (1.f - inner / fitted) * (1.f - past) / (1.f + bend);
        const float open = 1.f - edge * edge * edge * edge;
        constexpr float referenceOpen = 1.f - 1.f / 81.f;
        // The window holds its reference value at the reference.
        const float kept = (open * open) / (referenceOpen * referenceOpen);
        return std::min(intensity / std::max(distance * distance, 1e-6f) * kept, sPhysicalCap);
    }

    osg::Vec4f scaleInteriorFill(const osg::Vec4f& colour, float fill, bool interior)
    {
        if (!interior)
            return colour;
        return osg::Vec4f(colour.r() * fill, colour.g() * fill, colour.b() * fill, colour.a());
    }

    void configureLight(SceneUtil::Light& light, float radius, bool isExterior)
    {
        float quadraticAttenuation = 0.f;
        float linearAttenuation = 0.f;
        float constantAttenuation = 0.f;

        static const bool useConstant = Fallback::Map::getBool("LightAttenuation_UseConstant");
        static const bool useLinear = Fallback::Map::getBool("LightAttenuation_UseLinear");
        static const bool useQuadratic = Fallback::Map::getBool("LightAttenuation_UseQuadratic");
        // User file might provide nonsense values
        // Clamp these settings to prevent badness (e.g. illegal OpenGL calls)
        static const float constantValue = std::max(Fallback::Map::getFloat("LightAttenuation_ConstantValue"), 0.f);
        static const float linearValue = std::max(Fallback::Map::getFloat("LightAttenuation_LinearValue"), 0.f);
        static const float quadraticValue = std::max(Fallback::Map::getFloat("LightAttenuation_QuadraticValue"), 0.f);
        static const float linearRadiusMult
            = std::max(Fallback::Map::getFloat("LightAttenuation_LinearRadiusMult"), 0.f);
        static const float quadraticRadiusMult
            = std::max(Fallback::Map::getFloat("LightAttenuation_QuadraticRadiusMult"), 0.f);
        static const int linearMethod = Fallback::Map::getInt("LightAttenuation_LinearMethod");
        static const int quadraticMethod = Fallback::Map::getInt("LightAttenuation_QuadraticMethod");
        static const bool outQuadInLin = Fallback::Map::getBool("LightAttenuation_OutQuadInLin");

        if (useConstant)
            constantAttenuation = constantValue;

        if (useLinear)
        {
            linearAttenuation = linearMethod == 0 ? linearValue : 0.01f;
            float r = radius * linearRadiusMult;
            if (r > 0.f && (linearMethod == 1 || linearMethod == 2))
                linearAttenuation = linearValue / std::pow(r, static_cast<float>(linearMethod));
        }

        if (useQuadratic && (!outQuadInLin || isExterior))
        {
            quadraticAttenuation = quadraticMethod == 0 ? quadraticValue : 0.01f;
            float r = radius * quadraticRadiusMult;
            if (r > 0.f && (quadraticMethod == 1 || quadraticMethod == 2))
                quadraticAttenuation = quadraticValue / std::pow(r, static_cast<float>(quadraticMethod));
        }

        // If the values are still nonsense, try to at least prevent UB and disable attenuation
        if (constantAttenuation == 0.f && linearAttenuation == 0.f && quadraticAttenuation == 0.f)
            constantAttenuation = 1.f;

        light.setConstantAttenuation(constantAttenuation);
        light.setLinearAttenuation(linearAttenuation);
        light.setQuadraticAttenuation(quadraticAttenuation);
    }

    osg::ref_ptr<LightSource> addLight(
        osg::Group* node, const SceneUtil::LightCommon& esmLight, unsigned int lightMask, bool isExterior)
    {
        SceneUtil::FindByNameVisitor visitor("AttachLight");
        node->accept(visitor);

        osg::Group* attachTo = visitor.mFoundNode ? visitor.mFoundNode : node;
        osg::ref_ptr<LightSource> lightSource
            = createLightSource(esmLight, lightMask, isExterior, osg::Vec4f(0, 0, 0, 1));
        attachTo->addChild(lightSource);

        CheckEmptyLightVisitor emptyVisitor;
        node->accept(emptyVisitor);

        lightSource->setEmpty(emptyVisitor.mEmpty);

        return lightSource;
    }

    bool isEmptyLightMesh(osg::Node& node)
    {
        CheckEmptyLightVisitor visitor;
        node.accept(visitor);
        return visitor.mEmpty;
    }

    FixtureCone findFixtureCone(osg::Node& fixture, const LightSource& light)
    {
        FixtureVisitor visitor(light);
        fixture.accept(visitor);
        FixtureCone cone;
        if (!visitor.centre())
            return cone;
        std::vector<Triangle> triangles;
        for (const FixturePart& part : visitor.mParts)
            if (!part.mBlend)
                triangles.insert(triangles.end(), part.mTriangles.begin(), part.mTriangles.end());
        if (triangles.empty())
            return cone;
        // The axis follows the mesh's solid angle.
        osg::Vec3f axis;
        for (const Triangle& triangle : triangles)
        {
            const osg::Vec3f centre = (triangle[0] + triangle[1] + triangle[2]) / 3.f;
            const float distance = centre.length();
            if (distance < 1.f)
                continue;
            const osg::Vec3f normal = (triangle[1] - triangle[0]) ^ (triangle[2] - triangle[0]);
            axis += centre * (std::abs(normal * centre) / (distance * distance * distance * distance));
        }
        if (axis.normalize() == 0.f)
            return cone;
        osg::Vec3f side = axis ^ (std::abs(axis.z()) < 0.9f ? osg::Vec3f(0.f, 0.f, 1.f) : osg::Vec3f(1.f, 0.f, 0.f));
        side.normalize();
        const osg::Vec3f up = axis ^ side;
        struct Ring
        {
            int mHits = 0;
            float mFirst = 0.f;
            float mLast = 0.f;
        };
        const std::vector<std::size_t> pieces = findPieces(triangles);
        // Rays of the last ring each piece stops.
        std::vector<int> stopped(triangles.size());
        std::vector<int> lastSpoke(triangles.size());
        // First and last hits along a ring.
        const auto castRing = [&](float polar) {
            Ring ring;
            std::fill(stopped.begin(), stopped.end(), 0);
            std::fill(lastSpoke.begin(), lastSpoke.end(), -1);
            for (int spoke = 0; spoke < sFixtureSpokes; ++spoke)
            {
                const float turn = osg::PIf * 2.f * spoke / sFixtureSpokes;
                const osg::Vec3f direction
                    = axis * std::cos(polar) + (side * std::cos(turn) + up * std::sin(turn)) * std::sin(polar);
                float first = 0.f;
                for (std::size_t index = 0; index < triangles.size(); ++index)
                {
                    const float distance = hitDistance(triangles[index], direction);
                    if (distance < sMarkerDistance)
                        continue;
                    first = first > 0.f ? std::min(first, distance) : distance;
                    ring.mLast = std::max(ring.mLast, distance);
                    const std::size_t piece = pieces[index];
                    stopped[piece] += lastSpoke[piece] == spoke ? 0 : 1;
                    lastSpoke[piece] = spoke;
                }
                ring.mHits += first > 0.f ? 1 : 0;
                ring.mFirst = std::max(ring.mFirst, first);
            }
            return ring;
        };
        int solid = 0;
        // Solid angle each piece hides, and all of them.
        std::vector<float> hidden(triangles.size());
        float hiddenTotal = 0.f;
        // A gapped ring lets the light out.
        for (; solid < sFixtureRings; ++solid)
        {
            const float polar = osg::DegreesToRadians(5.f + 10.f * solid);
            const Ring ring = castRing(polar);
            if (ring.mHits < sFixtureSpokes - 1)
                break;
            for (std::size_t piece = 0; piece < hidden.size(); ++piece)
                hidden[piece] += stopped[piece] * std::sin(polar);
            hiddenTotal += ring.mHits * std::sin(polar);
            cone.mInner = std::max(cone.mInner, ring.mFirst);
            cone.mRange = std::max(cone.mRange, ring.mLast * 4.f);
        }
        // Handles hide too little, lanterns glow through.
        if (solid < 2 || castRing(osg::DegreesToRadians(175.f)).mHits >= sFixtureSpokes - 1)
            return FixtureCone();
        // Open unless one piece hides most of the cone.
        if (*std::max_element(hidden.begin(), hidden.end()) < sFixtureShare * hiddenTotal)
            return FixtureCone();
        cone.mAxis = axis;
        cone.mCosine = std::cos(osg::DegreesToRadians(10.f * solid));
        return cone;
    }

    std::vector<const osg::Drawable*> findFixtureReach(osg::Node& fixture, const LightSource& light)
    {
        FixtureVisitor visitor(light);
        fixture.accept(visitor);
        std::vector<const osg::Drawable*> reach;
        const auto glass = [](const FixturePart& part) { return part.mBlend; };
        if (std::none_of(visitor.mParts.begin(), visitor.mParts.end(), glass) || !visitor.centre())
            return reach;
        // The median first hit is the lamp's inner radius.
        std::vector<float> hits;
        for (int ray = 0; ray < sReachRays; ++ray)
        {
            const float z = 1.f - 2.f * (static_cast<float>(ray) + 0.5f) / sReachRays;
            const float turn = static_cast<float>(ray) * osg::PIf * (3.f - std::sqrt(5.f));
            const float side = std::sqrt(1.f - z * z);
            const osg::Vec3f direction(side * std::cos(turn), side * std::sin(turn), z);
            float first = std::numeric_limits<float>::max();
            for (const FixturePart& part : visitor.mParts)
                for (const Triangle& triangle : part.mTriangles)
                    if (const float hit = hitDistance(triangle, direction); hit > (part.mBlend ? sGlassDistance : 0.f))
                        first = std::min(first, hit);
            if (first < std::numeric_limits<float>::max())
                hits.push_back(first);
        }
        if (hits.empty())
            return reach;
        std::nth_element(hits.begin(), hits.begin() + hits.size() / 2, hits.end());
        const float inner = hits[hits.size() / 2];
        // Most of a strut lies past the housing.
        std::vector<const FixturePart*> candidates;
        std::size_t triangles = 0;
        std::size_t tested = 0;
        std::vector<float> distances;
        for (const FixturePart& part : visitor.mParts)
        {
            triangles += part.mTriangles.size();
            if (part.mBlend || part.mTriangles.empty())
                continue;
            distances.clear();
            for (const Triangle& triangle : part.mTriangles)
                for (const osg::Vec3f& corner : triangle)
                    distances.push_back(corner.length());
            std::nth_element(distances.begin(), distances.begin() + distances.size() / 2, distances.end());
            if (distances[distances.size() / 2] <= 2.f * inner)
                continue;
            candidates.push_back(&part);
            tested += part.mTriangles.size();
        }
        if (tested * triangles > sReachTests)
            return reach;
        for (const FixturePart* candidate : candidates)
        {
            const FixturePart& part = *candidate;
            // Keep parts the light reaches only through glass.
            bool behindGlass = false;
            bool clear = false;
            for (const Triangle& triangle : part.mTriangles)
            {
                const osg::Vec3f centre = (triangle[0] + triangle[1] + triangle[2]) / 3.f;
                const float length = centre.length() * 0.999f;
                if (length <= 0.f)
                    continue;
                const osg::Vec3f direction = centre / centre.length();
                bool blended = false;
                bool opaque = false;
                for (const FixturePart& other : visitor.mParts)
                    for (const Triangle& blocker : other.mTriangles)
                        if (&blocker != &triangle)
                            if (const float hit = hitDistance(blocker, direction);
                                hit > (other.mBlend ? sGlassDistance : 0.f) && hit < length)
                                (other.mBlend ? blended : opaque) = true;
                clear = !blended && !opaque;
                if (clear)
                    break;
                behindGlass = behindGlass || !opaque;
            }
            if (behindGlass && !clear)
                reach.push_back(part.mDrawable);
        }
        return reach;
    }

    osg::ref_ptr<LightSource> createLightSource(
        const SceneUtil::LightCommon& esmLight, unsigned int lightMask, bool isExterior, const osg::Vec4f& ambient)
    {
        osg::ref_ptr<SceneUtil::LightSource> lightSource(new SceneUtil::LightSource);
        SceneUtil::Light light;
        lightSource->setNodeMask(lightMask);

        // The minimum scene light radius is 16 in Morrowind
        const float radius = std::max(esmLight.mRadius, 16.f);
        lightSource->setRadius(radius);

        configureLight(light, radius, isExterior);

        osg::Vec4f diffuse = esmLight.mColor;
        osg::Vec4f specular = esmLight.mColor; // ESM format doesn't provide specular
        lightSource->setNegative(esmLight.mNegative);
        if (esmLight.mNegative)
        {
            diffuse *= -1;
            diffuse.a() = 1;
            // Using specular lighting for negative lights is unreasonable
            specular = osg::Vec4f();
        }
        light.setDiffuse(diffuse);
        light.setAmbient(ambient);
        light.setSpecular(specular);

        lightSource->setLight(light);

        osg::ref_ptr<SceneUtil::LightController> ctrl(new SceneUtil::LightController);
        ctrl->setDiffuse(light.getDiffuse());
        ctrl->setSpecular(light.getSpecular());
        if (esmLight.mFlicker)
            ctrl->setType(SceneUtil::LightController::LT_Flicker);
        if (esmLight.mFlickerSlow)
            ctrl->setType(SceneUtil::LightController::LT_FlickerSlow);
        if (esmLight.mPulse)
            ctrl->setType(SceneUtil::LightController::LT_Pulse);
        if (esmLight.mPulseSlow)
            ctrl->setType(SceneUtil::LightController::LT_PulseSlow);

        lightSource->addUpdateCallback(ctrl);

        return lightSource;
    }

    bool mayGlow(const GlowSurface& surface)
    {
        // Blended cards without depth writes are painted light.
        if (surface.mBlended && !surface.mDepthWrite)
            return false;
        const osg::Vec3f lit(std::min(surface.mEmission.x(), 1.f), std::min(surface.mEmission.y(), 1.f),
            std::min(surface.mEmission.z(), 1.f));
        return surface.mGlow != nullptr || glowLuma(lit) >= sGlowLuma;
    }

    osg::Vec4f particleGlow(const ParticleSurface& surface)
    {
        const osg::Vec3f emission(std::min(surface.mEmission.x(), 1.f), std::min(surface.mEmission.y(), 1.f),
            std::min(surface.mEmission.z(), 1.f));
        // Added light glows; blended cards paint over the scene.
        const bool unblended = !surface.mBlended && glowLuma(emission) >= sGlowLuma;
        if (surface.mLit || !(surface.mAdditive || surface.mGlowMap || unblended))
            return osg::Vec4f();
        const osg::Image* image = surface.mDiffuse;
        osg::Vec3f colour(1.f, 1.f, 1.f);
        float cover = 1.f;
        if (image != nullptr && image->data() != nullptr && image->s() > 0 && image->t() > 0)
        {
            constexpr int side = 32;
            osg::Vec3f sum;
            float weights = 0.f;
            for (int y = 0; y < side; ++y)
                for (int x = 0; x < side; ++x)
                {
                    const osg::Vec4f texel = image->getColor(x * image->s() / side, y * image->t() / side);
                    const float weight = surface.mAlphaWeighted ? texel.a() : 1.f;
                    sum += osg::Vec3f(texel.r(), texel.g(), texel.b()) * weight;
                    weights += weight;
                }
            colour = weights > 0.f ? sum / weights : osg::Vec3f();
            cover = weights / static_cast<float>(side * side);
        }
        if (unblended)
            colour = osg::componentMultiply(colour, emission);
        return glowLuma(colour) >= sParticleLuma ? osg::Vec4f(colour, cover) : osg::Vec4f();
    }

    bool carriesLight(const osg::NodePath& path)
    {
        // Objects and projectiles sit under their first transform.
        const auto root = std::find_if(path.begin(), path.end(), [](const osg::Node* node) {
            return dynamic_cast<const PositionAttitudeTransform*>(node) != nullptr
                || dynamic_cast<const osg::PositionAttitudeTransform*>(node) != nullptr;
        });
        if (root == path.end())
            return false;
        struct LightFinder : osg::NodeVisitor
        {
            LightFinder()
                : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
            {
            }
            void apply(osg::Node& node) override
            {
                mFound = mFound || dynamic_cast<LightSource*>(&node) != nullptr;
                if (!mFound)
                    traverse(node);
            }
            bool mFound = false;
        } finder;
        (*root)->accept(finder);
        return finder.mFound;
    }

    std::vector<GlowPatch> findGlowPatches(const osg::Geometry& geometry, const GlowSurface& surface)
    {
        std::vector<GlowPatch> result;
        const auto* vertices = dynamic_cast<const osg::Vec3Array*>(geometry.getVertexArray());
        if (vertices == nullptr || !mayGlow(surface))
            return result;
        std::vector<std::array<unsigned int, 3>> triangles;
        osg::TriangleIndexFunctor<TriangleList> functor;
        functor.mOut = &triangles;
        geometry.accept(functor);
        const auto* normals = dynamic_cast<const osg::Vec3Array*>(geometry.getNormalArray());
        if (normals != nullptr && normals->size() != vertices->size())
            normals = nullptr;
        // Lighting clamps; emission alone saturates at one.
        const osg::Vec3f emission(std::min(surface.mEmission.x(), 1.f), std::min(surface.mEmission.y(), 1.f),
            std::min(surface.mEmission.z(), 1.f));
        const GlowMap diffuse(geometry, surface.mDiffuse, surface.mDiffuseUnit);
        const GlowMap glow(geometry, surface.mGlow, surface.mGlowUnit);
        const bool sampled = triangles.size() <= sGlowSampled;
        std::map<std::array<int, 4>, GlowCell> cells;
        for (const std::array<unsigned int, 3>& corners : triangles)
        {
            if (std::ranges::any_of(corners, [&](unsigned int index) { return index >= vertices->size(); }))
                continue;
            const osg::Vec3f& a = (*vertices)[corners[0]];
            const osg::Vec3f& b = (*vertices)[corners[1]];
            const osg::Vec3f& c = (*vertices)[corners[2]];
            osg::Vec3f normal = (b - a) ^ (c - a);
            const float area = 0.5f * normal.normalize();
            if (!(area > 0.f))
                continue;
            if (normals != nullptr
                && normal * ((*normals)[corners[0]] + (*normals)[corners[1]] + (*normals)[corners[2]]) < 0.f)
                normal = -normal;
            osg::Vec3f colour = osg::componentMultiply(emission, diffuse.colour(corners, sampled));
            if (surface.mGlow != nullptr)
                colour += glow.colour(corners, sampled);
            if (glowLuma(colour) < sGlowLuma)
                continue;
            const osg::Vec3f centre = (a + b + c) / 3.f;
            // Facing by the dominant axis, then the cell.
            int axis = 0;
            for (int other = 1; other < 3; ++other)
                if (std::abs(normal[other]) > std::abs(normal[axis]))
                    axis = other;
            const std::array<int, 4> key{ axis * 2 + (normal[axis] < 0.f ? 1 : 0),
                static_cast<int>(std::floor(centre.x() / sGlowCell)),
                static_cast<int>(std::floor(centre.y() / sGlowCell)),
                static_cast<int>(std::floor(centre.z() / sGlowCell)) };
            GlowCell& cell = cells[key];
            cell.mCentre += centre * area;
            cell.mNormal += normal * area;
            cell.mFlux += colour * area;
            cell.mArea += area;
            cell.mTriangles.push_back(corners);
        }
        for (const auto& [key, cell] : cells)
        {
            osg::Vec3f normal = cell.mNormal;
            if (glowLuma(cell.mFlux) < sGlowFlux || normal.normalize() == 0.f)
                continue;
            const osg::Vec3f centre = cell.mCentre / cell.mArea;
            // Walls span horizontally, floors along x.
            const osg::Vec3f up = std::abs(normal.z()) < 0.9f ? osg::Vec3f(0.f, 0.f, 1.f) : osg::Vec3f(1.f, 0.f, 0.f);
            osg::Vec3f across = up ^ normal;
            across.normalize();
            const osg::Vec3f along = normal ^ across;
            osg::Vec2f low(std::numeric_limits<float>::max(), std::numeric_limits<float>::max());
            osg::Vec2f high = -low;
            for (const std::array<unsigned int, 3>& corners : cell.mTriangles)
                for (const unsigned int index : corners)
                {
                    const osg::Vec3f away = (*vertices)[index] - centre;
                    const osg::Vec2f at(away * across, away * along);
                    low = osg::Vec2f(std::min(low.x(), at.x()), std::min(low.y(), at.y()));
                    high = osg::Vec2f(std::max(high.x(), at.x()), std::max(high.y(), at.y()));
                }
            GlowPatch patch;
            patch.mCentre = centre + across * (0.5f * (low.x() + high.x())) + along * (0.5f * (low.y() + high.y()));
            patch.mNormal = normal;
            patch.mAcross = across * (0.5f * (high.x() - low.x()));
            patch.mAlong = along * (0.5f * (high.y() - low.y()));
            patch.mFlux = cell.mFlux;
            result.push_back(patch);
        }
        return result;
    }
}
