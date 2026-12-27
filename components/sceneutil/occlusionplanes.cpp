#include "occlusionplanes.hpp"

#include <osg/Matrixd>
#include <osg/Node>
#include <osg/ValueObject>

#include <components/misc/osguservalues.hpp>
#include <components/misc/strings/algorithm.hpp>
#include <components/nif/data.hpp>
#include <components/nif/property.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <unordered_map>

namespace
{
    constexpr std::size_t MaxPlanesPerMesh = SceneUtil::OcclusionPlaneSet::MaxPlanes;
    constexpr double PerimeterBand = 0.125;
    constexpr double PerimeterAreaWeight = 4.;

    // Model-space horizontal directions. A placed instance's rotation is applied later.
    constexpr double Diagonal = 0.7071067811865475;
    constexpr std::array<std::array<double, 2>, 4> PerimeterAxes{ { { 1., 0. }, { 0., 1. }, { Diagonal, Diagonal },
        { Diagonal, -Diagonal } } };

    enum class Winding
    {
        CounterClockwise,
        Clockwise,
        Both
    };

    // Use only property types whose geometry/depth behavior is established by the 0.51 Morrowind NIF loader.
    bool readOpaqueProperties(const Nif::NiAVObject& node, Winding& winding)
    {
        for (const auto& property : node.mProperties)
        {
            if (property.empty())
                continue;
            if (!property->mController.empty())
                return false;
            switch (property->mRecordType)
            {
                case Nif::RC_NiTexturingProperty:
                case Nif::RC_NiVertexColorProperty:
                case Nif::RC_NiSpecularProperty:
                    break;
                case Nif::RC_NiMaterialProperty:
                    if (static_cast<const Nif::NiMaterialProperty&>(property.get()).mAlpha != 1.f)
                        return false;
                    break;
                case Nif::RC_NiZBufferProperty:
                {
                    const auto& depth = static_cast<const Nif::NiZBufferProperty&>(property.get());
                    if (!depth.depthTest() || !depth.depthWrite())
                        return false;
                    break;
                }
                case Nif::RC_NiStencilProperty:
                {
                    const auto& stencil = static_cast<const Nif::NiStencilProperty&>(property.get());
                    if (stencil.mEnabled)
                        return false;
                    switch (stencil.mDrawMode)
                    {
                        case Nif::NiStencilProperty::DrawMode::Default:
                        case Nif::NiStencilProperty::DrawMode::CounterClockwise:
                            winding = Winding::CounterClockwise;
                            break;
                        case Nif::NiStencilProperty::DrawMode::Clockwise:
                            winding = Winding::Clockwise;
                            break;
                        case Nif::NiStencilProperty::DrawMode::Both:
                            winding = Winding::Both;
                            break;
                        default:
                            return false;
                    }
                    break;
                }
                default:
                    return false;
            }
        }
        return true;
    }

    struct Triangle
    {
        std::array<std::uint16_t, 3> mIndices;
        osg::Vec3d mNormal;
        double mDoubleArea;
        bool mUsed = false;
    };

    struct Candidate
    {
        SceneUtil::OcclusionPlane mPlane;
        osg::Vec3d mNormal;
        double mPriority;
        bool mGeneratedProxy = false;
    };

    struct Range
    {
        double mMin = std::numeric_limits<double>::infinity();
        double mMax = -std::numeric_limits<double>::infinity();

        void include(double value)
        {
            mMin = std::min(mMin, value);
            mMax = std::max(mMax, value);
        }
    };

    unsigned int vertexCount(const SceneUtil::OcclusionPlane& plane)
    {
        return plane.mHasSecondTriangle ? 4 : 3;
    }

    template <class Vector>
    double projectXY(const Vector& v, const std::array<double, 2>& axis)
    {
        return v.x() * axis[0] + v.y() * axis[1];
    }

    void weightPerimeterWalls(std::vector<Candidate>& candidates)
    {
        std::array<Range, PerimeterAxes.size()> bounds;
        for (const Candidate& candidate : candidates)
        {
            const auto& plane = candidate.mPlane;
            for (unsigned int i = 0; i < vertexCount(plane); ++i)
                for (std::size_t axis = 0; axis < PerimeterAxes.size(); ++axis)
                    bounds[axis].include(projectXY(plane.mVertices[i], PerimeterAxes[axis]));
        }

        // Favor opaque wall patches close to the outer edge in the direction they face.
        // Ranking keeps roofs and irregular meshes useful without creating any new triangles.
        for (Candidate& candidate : candidates)
        {
            if (std::abs(candidate.mNormal.z()) > 0.5)
                continue;
            const auto axis = std::max_element(PerimeterAxes.begin(), PerimeterAxes.end(), [&](auto a, auto b) {
                return std::abs(projectXY(candidate.mNormal, a)) < std::abs(projectXY(candidate.mNormal, b));
            });
            const Range& model = bounds[axis - PerimeterAxes.begin()];
            const double band = (model.mMax - model.mMin) * PerimeterBand;
            Range patch;
            for (unsigned int i = 0; i < vertexCount(candidate.mPlane); ++i)
                patch.include(projectXY(candidate.mPlane.mVertices[i], *axis));
            if (patch.mMax <= model.mMin + band || patch.mMin >= model.mMax - band)
                candidate.mPriority *= PerimeterAreaWeight;
        }
    }

    using Face = std::array<osg::Vec3f, 3>;

    Face sourceFace(const SceneUtil::OcclusionPlane& plane, unsigned int triangle)
    {
        return triangle == 0 ? Face{ plane.mVertices[0], plane.mVertices[1], plane.mVertices[2] }
                             : Face{ plane.mVertices[2], plane.mVertices[1], plane.mVertices[3] };
    }

    Face orientedFace(const SceneUtil::OcclusionPlane& plane, unsigned int triangle, bool reverse)
    {
        Face face = sourceFace(plane, triangle);
        if (reverse)
            std::swap(face[1], face[2]);
        std::rotate(face.begin(), std::min_element(face.begin(), face.end()), face.end());
        return face;
    }

    Face unorderedFace(Face face)
    {
        std::sort(face.begin(), face.end());
        return face;
    }

    // Boundary order of a patch: (0, 1, 2) for a triangle, (0, 1, 3, 2) for a pair.
    std::array<osg::Vec3d, 4> boundaryLoop(const SceneUtil::OcclusionPlane& plane)
    {
        const auto& v = plane.mVertices;
        if (plane.mHasSecondTriangle)
            return { osg::Vec3d(v[0]), osg::Vec3d(v[1]), osg::Vec3d(v[3]), osg::Vec3d(v[2]) };
        return { osg::Vec3d(v[0]), osg::Vec3d(v[1]), osg::Vec3d(v[2]), osg::Vec3d() };
    }

    osg::Vec3d faceNormal(const SceneUtil::OcclusionPlane& plane)
    {
        const osg::Vec3d a(plane.mVertices[0]), b(plane.mVertices[1]), c(plane.mVertices[2]);
        osg::Vec3d normal = (b - a) ^ (c - a);
        const double length = normal.length();
        return std::isfinite(length) && length > 0. ? normal / length : osg::Vec3d();
    }

    // True when every point lies on the convex patch, on the same plane. Points within a
    // hundredth of a unit of an edge count as inside, so dropping a covered patch can lose
    // at most a sliver of coverage and never adds any.
    bool patchContains(const SceneUtil::OcclusionPlane& outer, const osg::Vec3d& outerNormal, const osg::Vec3f* points,
        unsigned int pointCount)
    {
        constexpr double tolerance = 0.01;
        const auto loop = boundaryLoop(outer);
        const unsigned int count = vertexCount(outer);
        for (unsigned int p = 0; p < pointCount; ++p)
        {
            const osg::Vec3d point(points[p]);
            if (std::abs((point - loop[0]) * outerNormal) > tolerance)
                return false;
            for (unsigned int i = 0; i < count; ++i)
            {
                const osg::Vec3d edge = loop[(i + 1) % count] - loop[i];
                const double length = edge.length();
                if (length <= 0. || ((edge ^ (point - loop[i])) * outerNormal) < -tolerance * length)
                    return false;
            }
        }
        return true;
    }

    // A patch adds no depth when a selected patch facing the same way already covers it.
    bool coveredBySelected(const std::vector<SceneUtil::OcclusionPlane>& selected, const osg::Vec3f* points,
        unsigned int pointCount, const osg::Vec3d& normal, bool twoSided)
    {
        if (normal.length2() == 0.)
            return false;
        return std::any_of(selected.begin(), selected.end(), [&](const SceneUtil::OcclusionPlane& outer) {
            if (twoSided && !outer.mTwoSided)
                return false;
            const osg::Vec3d outerNormal = faceNormal(outer);
            return (outerNormal * normal) >= 0.999999 && patchContains(outer, outerNormal, points, pointCount);
        });
    }

    std::vector<SceneUtil::OcclusionPlane> selectUniquePatches(std::vector<Candidate>& candidates)
    {
        const auto less = [](const Candidate& a, const Candidate& b) { return a.mPriority < b.mPriority; };
        auto end = candidates.end();
        std::make_heap(candidates.begin(), end, less);
        std::array<Face, 2 * MaxPlanesPerMesh> used;
        std::size_t usedCount = 0;
        std::vector<SceneUtil::OcclusionPlane> selected;
        selected.reserve(std::min(MaxPlanesPerMesh, candidates.size()));
        const auto addUniqueFace = [&](Face face) {
            // The same triangle with reversed winding uses the same depth-buffer coverage.
            face = unorderedFace(face);
            if (std::find(used.begin(), used.begin() + usedCount, face) != used.begin() + usedCount)
                return false;
            used[usedCount++] = face;
            return true;
        };
        while (end != candidates.begin() && selected.size() < MaxPlanesPerMesh)
        {
            std::pop_heap(candidates.begin(), end, less);
            auto plane = (--end)->mPlane;
            // A surface proxy and the source pair it was built from, or a joined band and its
            // parts, cover the same pixels. Spend the per-mesh cap on distinct coverage only.
            if (coveredBySelected(
                    selected, plane.mVertices.data(), vertexCount(plane), faceNormal(plane), plane.mTwoSided))
                continue;
            const bool first = addUniqueFace(sourceFace(plane, 0));
            const bool second = plane.mHasSecondTriangle && addUniqueFace(sourceFace(plane, 1));
            if (first && second)
                selected.push_back(plane);
            else if (first || second)
            {
                const Face face = sourceFace(plane, second ? 1u : 0u);
                std::copy(face.begin(), face.end(), plane.mVertices.begin());
                plane.mHasSecondTriangle = false;
                selected.push_back(plane);
            }
        }
        return selected;
    }

    void selectSupplementalTriangles(const std::vector<Candidate>& candidates,
        const std::vector<SceneUtil::OcclusionPlane>& selected, std::vector<SceneUtil::OcclusionMeshTriangle>& output)
    {
        std::array<Face, 2 * MaxPlanesPerMesh> planeFaces;
        std::size_t planeCount = 0;
        for (const auto& plane : selected)
            for (unsigned int i = 0; i < (plane.mHasSecondTriangle ? 2u : 1u); ++i)
                planeFaces[planeCount++] = unorderedFace(sourceFace(plane, i));
        const auto planeEnd = planeFaces.begin() + planeCount;
        std::sort(planeFaces.begin(), planeEnd);

        struct RankedFace
        {
            SceneUtil::OcclusionMeshTriangle mTriangle;
            Face mKey;
            double mAreaSquared;
        };
        std::array<RankedFace, SceneUtil::OcclusionPlaneSet::MaxSupplementalTriangles> largest;
        std::size_t count = 0;
        for (const Candidate& candidate : candidates)
        {
            if (candidate.mGeneratedProxy)
                continue;
            for (unsigned int i = 0; i < (candidate.mPlane.mHasSecondTriangle ? 2u : 1u); ++i)
            {
                const auto vertices = sourceFace(candidate.mPlane, i);
                const osg::Vec3d a(vertices[0]), b(vertices[1]), c(vertices[2]);
                const double areaSquared = ((b - a) ^ (c - a)).length2();
                const auto end = largest.begin() + count;
                const auto place = std::upper_bound(largest.begin(), end, areaSquared,
                    [](double area, const RankedFace& face) { return area > face.mAreaSquared; });
                if (place == largest.end())
                    continue;
                const auto key = unorderedFace(vertices);
                if (std::binary_search(planeFaces.begin(), planeEnd, key)
                    || std::any_of(largest.begin(), end, [&](const RankedFace& face) { return face.mKey == key; }))
                    continue;
                // Also skip triangles inside a selected proxy or joined patch.
                const osg::Vec3d normal = (b - a) ^ (c - a);
                if (areaSquared > 0.
                    && coveredBySelected(
                        selected, vertices.data(), 3, normal / std::sqrt(areaSquared), candidate.mPlane.mTwoSided))
                    continue;
                // Keep each selected triangle and its winding exactly as extracted from the source.
                const auto moveEnd = std::min(end, largest.end() - 1);
                std::move_backward(place, moveEnd, moveEnd + 1);
                *place = { { vertices, candidate.mPlane.mTwoSided }, key, areaSquared };
                count = std::min(count + 1, largest.size());
            }
        }
        output.reserve(count);
        for (std::size_t i = 0; i < count; ++i)
            output.push_back(largest[i].mTriangle);
    }

    // A reverse-facing proxy is safe only when the source actually draws that coverage.
    // For a quad, independently match both original triangles, preserving openings and depth.
    void findReverseCoverage(const std::vector<Candidate>& candidates, std::vector<SceneUtil::OcclusionPlane>& selected)
    {
        struct Match
        {
            Face mReversed;
            std::size_t mPlane;
            bool mFound = false;
        };
        std::array<Match, 2 * MaxPlanesPerMesh> matches;
        std::array<unsigned int, MaxPlanesPerMesh> missing{};
        std::size_t count = 0;
        for (std::size_t i = 0; i < selected.size(); ++i)
        {
            const auto& plane = selected[i];
            if (plane.mTwoSided)
                continue;
            missing[i] = plane.mHasSecondTriangle ? 2u : 1u;
            for (unsigned int triangle = 0; triangle < missing[i]; ++triangle)
                matches[count++] = { orientedFace(plane, triangle, true), i };
        }
        if (count == 0)
            return;
        const auto end = matches.begin() + count;
        std::size_t remaining = count;
        std::sort(matches.begin(), end, [](const Match& a, const Match& b) { return a.mReversed < b.mReversed; });
        const auto recordCoverage = [&](const Face& face) {
            const auto match = std::lower_bound(
                matches.begin(), end, face, [](const Match& a, const Face& b) { return a.mReversed < b; });
            if (match == end || match->mFound || match->mReversed != face)
                return;
            match->mFound = true;
            --remaining;
            if (--missing[match->mPlane] == 0)
                selected[match->mPlane].mTwoSided = true;
        };

        for (const Candidate& candidate : candidates)
        {
            if (candidate.mGeneratedProxy)
                continue;
            const auto& plane = candidate.mPlane;
            for (unsigned int triangle = 0; triangle < (plane.mHasSecondTriangle ? 2u : 1u); ++triangle)
            {
                const Face face = orientedFace(plane, triangle, false);
                recordCoverage(face);
                if (plane.mTwoSided)
                    recordCoverage({ face[0], face[2], face[1] });
                if (remaining == 0)
                    return;
            }
        }
    }

    struct Edge
    {
        std::size_t mTriangle;
        unsigned int mStart;
        bool mSharedByMoreThanTwo = false;
    };

    std::uint32_t edgeKey(std::uint16_t a, std::uint16_t b)
    {
        return (static_cast<std::uint32_t>(std::min(a, b)) << 16) | std::max(a, b);
    }

    bool isFinite(const osg::Vec3f& v)
    {
        return std::isfinite(v.x()) && std::isfinite(v.y()) && std::isfinite(v.z());
    }

    bool isConvexPair(const std::array<osg::Vec3f, 4>& v, const osg::Vec3d& normal)
    {
        // The boundary of (0, 1, 2), (2, 1, 3) is (0, 1, 3, 2).
        const std::array<osg::Vec3d, 4> ordered{ v[0], v[1], v[3], v[2] };
        for (unsigned int i = 0; i < ordered.size(); ++i)
        {
            const osg::Vec3d a = ordered[(i + 1) % 4] - ordered[i];
            const osg::Vec3d b = ordered[(i + 2) % 4] - ordered[(i + 1) % 4];
            if (((a ^ b) * normal) <= 0.)
                return false;
        }
        return true;
    }

    double quadDoubleArea(const std::array<osg::Vec3f, 4>& v)
    {
        const osg::Vec3d a(v[0]), b(v[1]), c(v[2]), d(v[3]);
        return ((b - a) ^ (c - a)).length() + ((b - c) ^ (d - c)).length();
    }

    // Join two coplanar convex pairs that face the same way and share one whole edge when their
    // union is itself a convex quad, such as a wall split into stacked bands. The union covers
    // exactly the pixels of its parts, so no new occluding coverage is created. The parts stay
    // candidates; selection skips any part a selected union already covers.
    void appendJoinedBands(std::vector<Candidate>& candidates)
    {
        constexpr std::size_t maxJoinedPerMesh = 64;
        constexpr unsigned int maxRounds = 3;
        using EdgeKey = std::array<float, 6>;
        // Boundary points come from float vertices, so the conversion back is exact.
        const auto makeKey = [](const osg::Vec3d& a, const osg::Vec3d& b) {
            return EdgeKey{ float(a.x()), float(a.y()), float(a.z()), float(b.x()), float(b.y()), float(b.z()) };
        };
        // Index edges by a hash of their key in one sorted flat list. A hit is accepted only when the full key
        // compares equal, the test the original map used. Ties sort by candidate, then edge, which is the order
        // the map's per-key lists were filled in, so joins are found in the same order as before.
        const auto hashKey = [](const EdgeKey& key) {
            std::uint64_t hash = 0x9E3779B97F4A7C15ull;
            for (float value : key)
            {
                // Adding zero turns -0 into +0, so values that compare equal hash equally.
                const float normalized = value + 0.f;
                std::uint32_t bits;
                std::memcpy(&bits, &normalized, sizeof(bits));
                hash ^= bits + 0x9E3779B97F4A7C15ull + (hash << 6) + (hash >> 2);
            }
            hash ^= hash >> 31;
            hash *= 0xBF58476D1CE4E5B9ull;
            return hash ^ (hash >> 29);
        };
        struct EdgeEntry
        {
            std::uint64_t mHash;
            std::uint32_t mCandidate;
            std::uint32_t mEdge;
            bool operator<(const EdgeEntry& other) const
            {
                if (mHash != other.mHash)
                    return mHash < other.mHash;
                return mCandidate != other.mCandidate ? mCandidate < other.mCandidate : mEdge < other.mEdge;
            }
        };
        struct HashLess
        {
            bool operator()(const EdgeEntry& a, std::uint64_t b) const { return a.mHash < b; }
            bool operator()(std::uint64_t a, const EdgeEntry& b) const { return a < b.mHash; }
        };
        if (candidates.size() + maxJoinedPerMesh > std::numeric_limits<std::uint32_t>::max())
            return;
        std::vector<EdgeEntry> edges;
        // Face normals, computed once per candidate rather than once per visit.
        std::vector<osg::Vec3d> normals;
        const auto addEdges = [&](std::size_t begin, std::size_t end) {
            const std::size_t sortedEnd = edges.size();
            for (std::size_t i = begin; i < end; ++i)
            {
                normals.push_back(faceNormal(candidates[i].mPlane));
                if (!candidates[i].mPlane.mHasSecondTriangle)
                    continue;
                const auto loop = boundaryLoop(candidates[i].mPlane);
                for (std::uint32_t e = 0; e < 4; ++e)
                    edges.push_back({ hashKey(makeKey(loop[e], loop[(e + 1) % 4])), static_cast<std::uint32_t>(i), e });
            }
            std::sort(edges.begin() + sortedEnd, edges.end());
            std::inplace_merge(edges.begin(), edges.begin() + sortedEnd, edges.end());
        };
        edges.reserve(candidates.size() * 4);
        normals.reserve(candidates.size() + maxJoinedPerMesh);

        std::size_t joined = 0;
        std::size_t roundBegin = 0;
        std::size_t indexed = 0;
        for (unsigned int round = 0; round < maxRounds && joined < maxJoinedPerMesh; ++round)
        {
            const std::size_t count = candidates.size();
            addEdges(indexed, count);
            indexed = count;

            std::vector<Candidate> added;
            for (std::size_t i = roundBegin; i < count && joined < maxJoinedPerMesh; ++i)
            {
                const Candidate& a = candidates[i];
                if (!a.mPlane.mHasSecondTriangle)
                    continue;
                const osg::Vec3d normal = normals[i];
                if (normal.length2() == 0.)
                    continue;
                const auto loopA = boundaryLoop(a.mPlane);
                const double areaA = quadDoubleArea(a.mPlane.mVertices);
                for (unsigned int e = 0; e < 4 && joined < maxJoinedPerMesh; ++e)
                {
                    // A neighbour facing the same way runs the shared edge in the opposite direction.
                    const EdgeKey wanted = makeKey(loopA[(e + 1) % 4], loopA[e]);
                    const auto [first, last]
                        = std::equal_range(edges.begin(), edges.end(), hashKey(wanted), HashLess{});
                    for (auto entry = first; entry != last; ++entry)
                    {
                        const std::size_t j = entry->mCandidate;
                        const unsigned int f = entry->mEdge;
                        // Visit each pair once: new candidates pair with older ones or lower new ones.
                        if (j == i || (j >= roundBegin && j > i) || joined >= maxJoinedPerMesh)
                            continue;
                        const Candidate& b = candidates[j];
                        const auto loopB = boundaryLoop(b.mPlane);
                        // Different edges can share a hash; only an equal key is the same edge.
                        if (makeKey(loopB[f], loopB[(f + 1) % 4]) != wanted)
                            continue;
                        if (b.mPlane.mTwoSided != a.mPlane.mTwoSided || (normals[j] * normal) < 0.999999)
                            continue;
                        if (std::any_of(loopB.begin(), loopB.end(),
                                [&](const osg::Vec3d& v) { return std::abs((v - loopA[0]) * normal) > 0.01; }))
                            continue;

                        // Walk A from the shared edge's end back to its start, then the rest of B.
                        std::array<osg::Vec3d, 6> loop{ loopA[(e + 1) % 4], loopA[(e + 2) % 4], loopA[(e + 3) % 4],
                            loopA[e], loopB[(f + 2) % 4], loopB[(f + 3) % 4] };
                        std::size_t size = loop.size();
                        bool changed = true;
                        while (changed && size > 4)
                        {
                            changed = false;
                            for (std::size_t k = 0; k < size; ++k)
                            {
                                const osg::Vec3d in = loop[k] - loop[(k + size - 1) % size];
                                const osg::Vec3d out = loop[(k + 1) % size] - loop[k];
                                if ((in ^ out).length2() <= in.length2() * out.length2() * 1e-10 && (in * out) > 0.)
                                {
                                    std::move(loop.begin() + k + 1, loop.begin() + size, loop.begin() + k);
                                    --size;
                                    changed = true;
                                    break;
                                }
                            }
                        }
                        if (size != 4)
                            continue;

                        SceneUtil::OcclusionPlane plane;
                        plane.mVertices
                            = { osg::Vec3f(loop[0]), osg::Vec3f(loop[1]), osg::Vec3f(loop[3]), osg::Vec3f(loop[2]) };
                        plane.mHasSecondTriangle = true;
                        plane.mTwoSided = a.mPlane.mTwoSided;
                        if (!isConvexPair(plane.mVertices, normal))
                            continue;
                        // The union must cover exactly its two parts.
                        const double parts = areaA + quadDoubleArea(b.mPlane.mVertices);
                        if (std::abs(quadDoubleArea(plane.mVertices) - parts) > std::max(1e-4, parts * 1e-5))
                            continue;
                        added.push_back({ plane, normal, a.mPriority + b.mPriority, true });
                        ++joined;
                    }
                }
            }
            if (added.empty())
                break;
            roundBegin = count;
            candidates.insert(candidates.end(), added.begin(), added.end());
        }
    }

    struct ComponentEdge
    {
        std::size_t mTriangle = 0;
        unsigned int mStart = 0;
        std::size_t mOtherTriangle = 0;
        unsigned int mOtherStart = 0;
        unsigned int mCount = 0;
    };

    void appendRectangularSurfaceProxies(const std::vector<osg::Vec3f>& positions,
        const std::vector<Triangle>& triangles, Winding winding, std::vector<Candidate>& output)
    {
        std::vector<Triangle> wallTriangles;
        wallTriangles.reserve(std::min<std::size_t>(triangles.size(), 64));
        for (const Triangle& triangle : triangles)
        {
            const double horizontal = std::max(std::abs(triangle.mNormal.x()), std::abs(triangle.mNormal.y()));
            if (std::abs(triangle.mNormal.z()) <= 0.15 && horizontal >= 0.985)
                wallTriangles.push_back(triangle);
        }
        if (wallTriangles.size() < 2)
            return;

        std::unordered_map<std::uint32_t, ComponentEdge> edges;
        edges.reserve(wallTriangles.size() * 3);
        for (std::size_t i = 0; i < wallTriangles.size(); ++i)
        {
            for (unsigned int j = 0; j < 3; ++j)
            {
                const auto a = wallTriangles[i].mIndices[j];
                const auto b = wallTriangles[i].mIndices[(j + 1) % 3];
                auto [it, inserted] = edges.try_emplace(edgeKey(a, b), ComponentEdge{ i, j, 0, 0, 1 });
                if (inserted)
                    continue;
                ComponentEdge& edge = it->second;
                if (edge.mCount == 1)
                {
                    edge.mOtherTriangle = i;
                    edge.mOtherStart = j;
                }
                ++edge.mCount;
            }
        }

        std::vector<std::size_t> parent(wallTriangles.size());
        for (std::size_t i = 0; i < parent.size(); ++i)
            parent[i] = i;
        const auto findRoot = [&](std::size_t value, const auto& self) -> std::size_t {
            if (parent[value] != value)
                parent[value] = self(parent[value], self);
            return parent[value];
        };
        const auto unite = [&](std::size_t a, std::size_t b) {
            a = findRoot(a, findRoot);
            b = findRoot(b, findRoot);
            if (a != b)
                parent[b] = a;
        };

        for (const auto& [key, edge] : edges)
        {
            (void)key;
            if (edge.mCount != 2)
                continue;
            const Triangle& a = wallTriangles[edge.mTriangle];
            const Triangle& b = wallTriangles[edge.mOtherTriangle];
            const auto aStart = a.mIndices[edge.mStart];
            const auto aEnd = a.mIndices[(edge.mStart + 1) % 3];
            const auto bStart = b.mIndices[edge.mOtherStart];
            const auto bEnd = b.mIndices[(edge.mOtherStart + 1) % 3];
            if (aStart != bEnd || aEnd != bStart || (a.mNormal * b.mNormal) < 0.999999)
                continue;
            if (std::abs((osg::Vec3d(positions[b.mIndices[0]]) - osg::Vec3d(positions[a.mIndices[0]])) * a.mNormal)
                > 0.01)
                continue;
            unite(edge.mTriangle, edge.mOtherTriangle);
        }

        std::unordered_map<std::size_t, std::vector<std::size_t>> components;
        components.reserve(wallTriangles.size());
        for (std::size_t i = 0; i < wallTriangles.size(); ++i)
            components[findRoot(i, findRoot)].push_back(i);

        osg::Vec3d meshMin(std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity(),
            std::numeric_limits<double>::infinity());
        osg::Vec3d meshMax(-std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
            -std::numeric_limits<double>::infinity());
        for (const Triangle& triangle : triangles)
            for (const auto index : triangle.mIndices)
                for (unsigned int axis = 0; axis < 3; ++axis)
                {
                    meshMin[axis] = std::min(meshMin[axis], double(positions[index][axis]));
                    meshMax[axis] = std::max(meshMax[axis], double(positions[index][axis]));
                }

        for (const auto& [root, component] : components)
        {
            (void)root;
            const osg::Vec3d normal = wallTriangles[component.front()].mNormal;
            unsigned int axis = 0;
            if (std::abs(normal.y()) > std::abs(normal.x()))
                axis = 1;
            if (std::abs(normal.z()) > std::abs(normal[axis]))
                axis = 2;
            if (axis == 2 || std::abs(normal[axis]) < 0.985 || std::abs(normal.z()) > 0.15)
                continue;

            double sourceDoubleArea = 0.;
            double planeCoordinate = 0.;
            bool planar = true;
            for (const std::size_t index : component)
            {
                const Triangle& triangle = wallTriangles[index];
                if ((triangle.mNormal * normal) < 0.999999
                    || std::abs((osg::Vec3d(positions[triangle.mIndices[0]])
                                    - osg::Vec3d(positions[wallTriangles[component.front()].mIndices[0]]))
                           * normal)
                        > 0.01)
                {
                    planar = false;
                    break;
                }
                sourceDoubleArea += triangle.mDoubleArea;
                for (const auto vertex : triangle.mIndices)
                    planeCoordinate += positions[vertex][axis];
            }
            if (!planar || !std::isfinite(sourceDoubleArea) || sourceDoubleArea <= 0.)
                continue;

            const double componentCoordinate = planeCoordinate / (component.size() * 3.);
            const double extent = meshMax[axis] - meshMin[axis];
            const double outerBand = std::max(0.01, extent * 0.25);
            if (normal[axis] > 0. && meshMax[axis] - componentCoordinate > outerBand)
                continue;
            if (normal[axis] < 0. && componentCoordinate - meshMin[axis] > outerBand)
                continue;

            struct BoundaryEdge
            {
                std::uint16_t mStart;
                std::uint16_t mEnd;
            };
            std::vector<BoundaryEdge> boundary;
            bool nonManifold = false;
            for (const std::size_t index : component)
            {
                const Triangle& triangle = wallTriangles[index];
                for (unsigned int j = 0; j < 3; ++j)
                {
                    const auto start = triangle.mIndices[j];
                    const auto end = triangle.mIndices[(j + 1) % 3];
                    const auto edgeIt = edges.find(edgeKey(start, end));
                    if (edgeIt == edges.end())
                    {
                        nonManifold = true;
                        break;
                    }
                    const ComponentEdge& edge = edgeIt->second;
                    if (edge.mCount > 2)
                    {
                        nonManifold = true;
                        break;
                    }
                    if (edge.mCount == 2
                        && findRoot(edge.mTriangle, findRoot) == findRoot(edge.mOtherTriangle, findRoot))
                        continue;
                    boundary.push_back({ start, end });
                }
                if (nonManifold)
                    break;
            }
            if (nonManifold || boundary.size() < 4)
                continue;

            std::vector<std::size_t> outgoing(positions.size(), std::numeric_limits<std::size_t>::max());
            std::vector<unsigned int> incomingCount(positions.size(), 0);
            bool simpleBoundary = true;
            for (std::size_t i = 0; i < boundary.size(); ++i)
            {
                const auto start = boundary[i].mStart;
                const auto end = boundary[i].mEnd;
                if (outgoing[start] != std::numeric_limits<std::size_t>::max())
                    simpleBoundary = false;
                outgoing[start] = i;
                if (++incomingCount[end] != 1)
                    simpleBoundary = false;
            }
            if (!simpleBoundary)
                continue;

            std::vector<osg::Vec3f> loop;
            std::vector<bool> visited(boundary.size(), false);
            std::size_t edgeIndex = 0;
            const auto firstVertex = boundary.front().mStart;
            for (std::size_t count = 0; count < boundary.size(); ++count)
            {
                if (visited[edgeIndex])
                    break;
                visited[edgeIndex] = true;
                const BoundaryEdge& edge = boundary[edgeIndex];
                loop.push_back(positions[edge.mStart]);
                if (edge.mEnd == firstVertex)
                {
                    if (count + 1 != boundary.size())
                        loop.clear();
                    break;
                }
                edgeIndex = outgoing[edge.mEnd];
                if (edgeIndex == std::numeric_limits<std::size_t>::max())
                {
                    loop.clear();
                    break;
                }
            }
            if (loop.size() != boundary.size())
                continue;

            bool changed = true;
            while (changed && loop.size() > 3)
            {
                changed = false;
                for (std::size_t i = 0; i < loop.size(); ++i)
                {
                    const osg::Vec3d a = osg::Vec3d(loop[i]) - osg::Vec3d(loop[(i + loop.size() - 1) % loop.size()]);
                    const osg::Vec3d b = osg::Vec3d(loop[(i + 1) % loop.size()]) - osg::Vec3d(loop[i]);
                    if (((a ^ b).length2()) <= a.length2() * b.length2() * 1e-10)
                    {
                        loop.erase(loop.begin() + i);
                        changed = true;
                        break;
                    }
                }
            }
            if (loop.size() != 4)
                continue;

            SceneUtil::OcclusionPlane plane;
            plane.mVertices = { loop[0], loop[1], loop[3], loop[2] };
            plane.mHasSecondTriangle = true;
            plane.mTwoSided = winding == Winding::Both;
            if (!isConvexPair(plane.mVertices, normal))
                continue;

            const osg::Vec3d a(plane.mVertices[0]), b(plane.mVertices[1]), c(plane.mVertices[2]), d(plane.mVertices[3]);
            const double proxyDoubleArea = ((b - a) ^ (c - a)).length() + ((b - c) ^ (d - c)).length();
            if (std::abs(sourceDoubleArea - proxyDoubleArea) > std::max(1e-4, proxyDoubleArea * 1e-5))
                continue;
            output.push_back({ plane, normal, sourceDoubleArea, true });
        }
    }

    void appendCandidatePlanes(
        const Nif::NiTriShapeData& data, const osg::Matrixd& transform, Winding winding, std::vector<Candidate>& output)
    {
        std::vector<osg::Vec3f> positions;
        positions.reserve(data.mVertices.size());
        for (const osg::Vec3f& vertex : data.mVertices)
            positions.emplace_back(osg::Vec3d(vertex) * transform);

        std::vector<Triangle> triangles;
        triangles.reserve(data.mTriangles.size() / 3);
        for (std::size_t i = 0; i + 2 < data.mTriangles.size(); i += 3)
        {
            std::array<std::uint16_t, 3> indices{ data.mTriangles[i], data.mTriangles[i + 1], data.mTriangles[i + 2] };
            if (std::any_of(indices.begin(), indices.end(), [&](std::uint16_t index) {
                    return index >= positions.size() || !isFinite(positions[index])
                        || (!data.mColors.empty() && (index >= data.mColors.size() || data.mColors[index].a() != 1.f));
                }))
                continue;
            if (winding == Winding::Clockwise)
                std::swap(indices[1], indices[2]);
            const osg::Vec3d a(positions[indices[0]]), b(positions[indices[1]]), c(positions[indices[2]]);
            const osg::Vec3d cross = (b - a) ^ (c - a);
            const double area = cross.length();
            if (std::isfinite(area) && area > 0.)
                triangles.push_back({ indices, cross / area, area });
        }

        appendRectangularSurfaceProxies(positions, triangles, winding, output);

        // Pair faces across an existing shared edge. The two source triangles are kept verbatim,
        // including their diagonal, so no new occluding coverage is created.
        std::unordered_map<std::uint32_t, Edge> edges;
        edges.reserve(triangles.size() * 3);
        for (std::size_t i = 0; i < triangles.size(); ++i)
        {
            Triangle& triangle = triangles[i];
            for (unsigned int j = 0; j < 3; ++j)
            {
                const auto a = triangle.mIndices[j], b = triangle.mIndices[(j + 1) % 3];
                auto [it, inserted] = edges.try_emplace(edgeKey(a, b), Edge{ i, j });
                if (inserted || it->second.mSharedByMoreThanTwo)
                    continue;

                Edge& edge = it->second;
                edge.mSharedByMoreThanTwo = true;
                Triangle& previous = triangles[edge.mTriangle];
                if (triangle.mUsed || previous.mUsed || previous.mIndices[edge.mStart] != b
                    || (previous.mNormal * triangle.mNormal) < 0.999999)
                    continue;

                SceneUtil::OcclusionPlane plane;
                plane.mVertices = { positions[previous.mIndices[(edge.mStart + 2) % 3]], positions[b], positions[a],
                    positions[triangle.mIndices[(j + 2) % 3]] };
                if (std::abs((osg::Vec3d(plane.mVertices[3]) - osg::Vec3d(plane.mVertices[1])) * previous.mNormal)
                        > 0.01
                    || !isConvexPair(plane.mVertices, previous.mNormal))
                    continue;
                plane.mHasSecondTriangle = true;
                plane.mTwoSided = winding == Winding::Both;
                triangle.mUsed = previous.mUsed = true;
                output.push_back({ plane, previous.mNormal, previous.mDoubleArea + triangle.mDoubleArea });
            }
        }

        for (const Triangle& triangle : triangles)
        {
            if (triangle.mUsed)
                continue;
            SceneUtil::OcclusionPlane plane;
            for (unsigned int i = 0; i < 3; ++i)
                plane.mVertices[i] = positions[triangle.mIndices[i]];
            plane.mTwoSided = winding == Winding::Both;
            output.push_back({ plane, triangle.mNormal, triangle.mDoubleArea });
        }
    }

    void walk(const Nif::NiAVObject& node, const osg::Matrixd& parentTransform, Winding winding,
        std::vector<Candidate>& output, unsigned int depth, unsigned int& remainingNodes)
    {
        if (depth >= 64 || remainingNodes == 0)
            return;
        --remainingNodes;
        if (node.isHidden() || node.mIsBone || !node.mController.empty() || !node.mExtra.empty()
            || !node.mExtraList.empty() || !std::isfinite(node.mTransform.mScale) || node.mTransform.mScale <= 0.f
            || (depth != 0 && Misc::StringUtils::ciEqual(node.mName, "Bounding Box"))
            || Misc::StringUtils::ciStartsWith(node.mName, "shadow")
            || Misc::StringUtils::ciStartsWith(node.mName, "tri shadow")
            || Misc::StringUtils::ciStartsWith(node.mName, "tri editormarker") || !readOpaqueProperties(node, winding))
            return;

        const osg::Matrixd transform = osg::Matrixd(node.mTransform.toMatrix()) * parentTransform;
        if (!std::all_of(transform.ptr(), transform.ptr() + 16, [](double value) { return std::isfinite(value); }))
            return;
        if (node.mRecordType == Nif::RC_NiNode)
        {
            const auto& group = static_cast<const Nif::NiNode&>(node);
            if (!group.mEffects.empty())
                return;
            for (const auto& child : group.mChildren)
                if (!child.empty())
                    walk(child.get(), transform, winding, output, depth + 1, remainingNodes);
        }
        else if (node.mRecordType == Nif::RC_NiTriShape)
        {
            const auto& shape = static_cast<const Nif::NiTriShape&>(node);
            if (shape.mSkin.empty() && shape.mShaderProperty.empty() && shape.mAlphaProperty.empty()
                && !shape.mData.empty() && shape.mData->mRecordType == Nif::RC_NiTriShapeData)
                appendCandidatePlanes(
                    static_cast<const Nif::NiTriShapeData&>(shape.mData.get()), transform, winding, output);
        }
    }
}

namespace SceneUtil
{
    bool OcclusionPlaneSet::matches(const osg::Node& node) const
    {
        std::string currentHash;
        return !mFileHash.empty() && node.getUserValue(Misc::OsgUserValues::sFileHash, currentHash)
            && currentHash == mFileHash;
    }

    void OcclusionPlaneSet::computeDirectionalArea()
    {
        std::array<double, 6> area{};
        for (const OcclusionPlane& plane : mPlanes)
        {
            for (unsigned int triangle = 0; triangle < (plane.mHasSecondTriangle ? 2u : 1u); ++triangle)
            {
                const auto face = sourceFace(plane, triangle);
                const osg::Vec3d a(face[0]), b(face[1]), c(face[2]);
                const osg::Vec3d areaNormal = ((b - a) ^ (c - a)) * 0.5;
                for (unsigned int axis = 0; axis < 3; ++axis)
                {
                    const double component = areaNormal[axis];
                    area[axis * 2] += plane.mTwoSided ? std::abs(component) : std::max(0., component);
                    area[axis * 2 + 1] += plane.mTwoSided ? std::abs(component) : std::max(0., -component);
                }
            }
        }
        for (unsigned int i = 0; i < area.size(); ++i)
            mDirectionalArea[i] = static_cast<float>(std::min(area[i], double(std::numeric_limits<float>::max())));
    }

    double OcclusionPlaneSet::directionalArea(const osg::Vec3d& towardEye) const
    {
        unsigned int axis = 0;
        for (unsigned int i = 1; i < 3; ++i)
            if (std::abs(towardEye[i]) > std::abs(towardEye[axis]))
                axis = i;
        return mDirectionalArea[axis * 2 + (towardEye[axis] < 0.)];
    }

    std::vector<OcclusionPlane> extractOcclusionPlanes(
        const Nif::NIFFile& file, std::vector<OcclusionMeshTriangle>* supplementalTriangles)
    {
        if (supplementalTriangles)
            supplementalTriangles->clear();
        if (file.mVersion != Nif::NIFFile::VER_MW || file.mUseSkinning)
            return {};
        std::vector<Candidate> candidates;
        unsigned int remainingNodes = 65536;
        for (const auto* root : file.mRoots)
            if (const auto* node = dynamic_cast<const Nif::NiAVObject*>(root))
                walk(*node, osg::Matrixd::identity(), Winding::CounterClockwise, candidates, 0, remainingNodes);
        weightPerimeterWalls(candidates);
        appendJoinedBands(candidates);
        auto result = selectUniquePatches(candidates);
        findReverseCoverage(candidates, result);
        if (supplementalTriangles && !result.empty())
            selectSupplementalTriangles(candidates, result, *supplementalTriangles);
        return result;
    }
}
