#include "geometrybatch.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <utility>

namespace SceneUtil
{
    namespace
    {
        std::atomic<std::uint64_t> sPackVersions{ 0 };

        // Neighbours within two degrees share a plane.
        constexpr float sCoplanar = 0.99939f;
        // Cosine of 45 degrees: a corner normal spanning a crease.
        constexpr float sCreaseCosine = 0.70711f;
        // Cosine of 55 degrees: closer faces form soft edges.
        constexpr float sSoftCosine = 0.57358f;
        // Shares of area: crease triangles, then coplanar pairs.
        constexpr double sCreaseShare = 0.1;
        constexpr double sFlatShare = 0.6;

        /// Each vertex's first vertex at the same position.
        void weldPositions(const osg::Vec3Array& positions, std::vector<std::uint32_t>& twins)
        {
            std::size_t size = 16;
            while (size < positions.size() * 2)
                size *= 2;
            constexpr std::uint32_t empty = ~0u;
            thread_local std::vector<std::uint32_t> slots;
            slots.assign(size, empty);
            twins.resize(positions.size());
            for (std::size_t vertex = 0; vertex < positions.size(); ++vertex)
            {
                // Adding zero turns negative zero positive.
                const osg::Vec3f position = positions[vertex] + osg::Vec3f();
                std::uint32_t bits[3];
                std::memcpy(bits, position.ptr(), sizeof(bits));
                std::uint32_t hash = bits[0] ^ (bits[1] * 0x9e3779b1u) ^ (bits[2] * 0x85ebca77u);
                hash = (hash ^ (hash >> 16)) * 0x7feb352du;
                hash = (hash ^ (hash >> 15)) * 0x846ca68bu;
                std::size_t slot = (hash ^ (hash >> 16)) & (size - 1);
                while (slots[slot] != empty && !(positions[slots[slot]] == position))
                    slot = (slot + 1) & (size - 1);
                if (slots[slot] == empty)
                    slots[slot] = static_cast<std::uint32_t>(vertex);
                twins[vertex] = slots[slot];
            }
        }

        /// A triangle's welded corners beside its unit normal and area.
        struct Facet
        {
            std::uint32_t mCorners[3];
            float mArea;
            osg::Vec3f mFace;
        };

        /// Per vertex: one where flat faces meet only at creases.
        std::vector<std::uint8_t> findFacetedVertices(const osg::Vec3Array& positions, const osg::Vec3Array* normals,
            const osg::Vec3f& overallNormal, const std::vector<std::uint32_t>& indices)
        {
            std::vector<std::uint8_t> faceted(positions.size(), 0);
            const std::size_t triangles = indices.size() / 3;
            thread_local std::vector<Facet> facets;
            facets.assign(triangles, Facet{ {}, 0.f, osg::Vec3f() });
            double total = 0.0;
            double creased = 0.0;
            for (std::size_t t = 0; t < triangles; ++t)
            {
                const osg::Vec3f& a = positions[indices[t * 3]];
                const osg::Vec3f cross = (positions[indices[t * 3 + 1]] - a) ^ (positions[indices[t * 3 + 2]] - a);
                const float length = cross.length();
                if (!(length > 0.f) || !std::isfinite(length))
                    continue;
                Facet& facet = facets[t];
                facet.mFace = cross / length;
                facet.mArea = length;
                total += length;
                for (std::size_t corner = 0; corner < 3; ++corner)
                {
                    const std::uint32_t vertex = indices[t * 3 + corner];
                    const osg::Vec3f normal = normals != nullptr ? (*normals)[vertex] : overallNormal;
                    if (std::abs(normal * facet.mFace) < sCreaseCosine * normal.length())
                    {
                        creased += length;
                        break;
                    }
                }
            }
            // A lone triangle completes another shape's surface.
            const bool lone = triangles == 1;
            if (!(total > 0.0) || (!lone && creased < sCreaseShare * total))
                return faceted;

            // Each position's triangles, packed in one array.
            thread_local std::vector<std::uint32_t> twins;
            weldPositions(positions, twins);
            thread_local std::vector<std::uint32_t> welded;
            welded.resize(indices.size());
            for (std::size_t corner = 0; corner < indices.size(); ++corner)
                welded[corner] = twins[indices[corner]];
            for (std::size_t t = 0; t < triangles; ++t)
                std::memcpy(facets[t].mCorners, &welded[t * 3], sizeof(facets[t].mCorners));
            thread_local std::vector<std::uint32_t> first;
            first.assign(positions.size() + 1, 0);
            for (const std::uint32_t vertex : welded)
                ++first[vertex + 1];
            for (std::size_t vertex = 1; vertex < first.size(); ++vertex)
                first[vertex] += first[vertex - 1];
            thread_local std::vector<std::uint32_t> incident;
            incident.resize(indices.size());
            thread_local std::vector<std::uint32_t> filled;
            filled.assign(first.begin(), first.end() - 1);
            for (std::size_t corner = 0; corner < welded.size(); ++corner)
                incident[filled[welded[corner]]++] = static_cast<std::uint32_t>(corner / 3);

            double flat = 0.0;
            for (std::size_t t = 0; t < triangles && !lone; ++t)
            {
                const Facet& facet = facets[t];
                if (facet.mArea <= 0.f)
                    continue;
                bool planar = false;
                for (std::size_t corner = 0; corner < 3 && !planar; ++corner)
                {
                    std::uint32_t from = facet.mCorners[corner];
                    std::uint32_t to = facet.mCorners[(corner + 1) % 3];
                    // The shorter list finds the edge's other triangle.
                    if (first[to + 1] - first[to] < first[from + 1] - first[from])
                        std::swap(from, to);
                    for (std::uint32_t i = first[from]; i < first[from + 1] && !planar; ++i)
                    {
                        const std::uint32_t other = incident[i];
                        const Facet& neighbour = facets[other];
                        planar = other != t && neighbour.mArea > 0.f
                            && (neighbour.mCorners[0] == to || neighbour.mCorners[1] == to
                                || neighbour.mCorners[2] == to)
                            && std::abs(facet.mFace * neighbour.mFace) >= sCoplanar;
                    }
                }
                if (planar)
                    flat += facet.mArea;
            }
            if (!lone && flat < sFlatShare * total)
                return faceted;

            // Soft edges keep the smooth normals they average.
            for (std::size_t vertex = 0; vertex < positions.size(); ++vertex)
            {
                if (twins[vertex] != vertex)
                    continue;
                bool soft = false;
                for (std::uint32_t i = first[vertex]; i < first[vertex + 1] && !soft; ++i)
                    for (std::uint32_t j = i + 1; j < first[vertex + 1] && !soft; ++j)
                    {
                        const float agree = facets[incident[i]].mFace * facets[incident[j]].mFace;
                        soft = agree > sSoftCosine && agree < sCoplanar;
                    }
                faceted[vertex] = soft ? 0 : 1;
            }
            for (std::size_t vertex = 0; vertex < positions.size(); ++vertex)
                faceted[vertex] = faceted[twins[vertex]];
            return faceted;
        }

        // Reuse window and wave limits modelled on AMD GCN.
        constexpr std::uint32_t sReuseWindow = 14;
        constexpr std::uint32_t sWaveVertices = 64;
        constexpr std::uint32_t sGroupTriangles = 128;

        /// Triangle order from Sander et al.'s Tipsify.
        std::vector<std::uint32_t> tipsify(const std::vector<std::uint32_t>& indices, std::size_t vertexCount)
        {
            const std::size_t triangles = indices.size() / 3;
            std::vector<std::uint32_t> live(vertexCount, 0);
            for (const std::uint32_t index : indices)
                ++live[index];
            std::vector<std::uint32_t> first(vertexCount + 1, 0);
            for (std::size_t vertex = 0; vertex < vertexCount; ++vertex)
                first[vertex + 1] = first[vertex] + live[vertex];
            std::vector<std::uint32_t> adjacent(indices.size());
            std::vector<std::uint32_t> filled(first.begin(), first.end() - 1);
            for (std::size_t corner = 0; corner < indices.size(); ++corner)
                adjacent[filled[indices[corner]]++] = static_cast<std::uint32_t>(corner / 3);

            std::vector<std::uint32_t> stamp(vertexCount, 0);
            std::vector<bool> emitted(triangles, false);
            std::vector<std::uint32_t> deadEnds;
            std::vector<std::uint32_t> candidates;
            std::vector<std::uint32_t> order;
            order.reserve(triangles);
            std::uint32_t time = sReuseWindow + 1;
            std::size_t cursor = 0;
            std::int64_t fan = indices.empty() ? -1 : static_cast<std::int64_t>(indices[0]);
            while (fan >= 0)
            {
                candidates.clear();
                const auto center = static_cast<std::size_t>(fan);
                for (std::uint32_t i = first[center]; i < first[center + 1]; ++i)
                {
                    const std::uint32_t triangle = adjacent[i];
                    if (emitted[triangle])
                        continue;
                    emitted[triangle] = true;
                    order.push_back(triangle);
                    for (std::size_t corner = 0; corner < 3; ++corner)
                    {
                        const std::uint32_t vertex = indices[std::size_t{ triangle } * 3 + corner];
                        deadEnds.push_back(vertex);
                        candidates.push_back(vertex);
                        --live[vertex];
                        if (time - stamp[vertex] > sReuseWindow)
                            stamp[vertex] = time++;
                    }
                }
                // Prefer a cached vertex whose fan still fits.
                fan = -1;
                std::int64_t best = -1;
                for (const std::uint32_t vertex : candidates)
                {
                    if (live[vertex] == 0)
                        continue;
                    const std::uint32_t age = time - stamp[vertex];
                    const std::int64_t priority = age + 2 * live[vertex] <= sReuseWindow ? age : 0;
                    if (priority > best)
                    {
                        best = priority;
                        fan = vertex;
                    }
                }
                while (fan < 0 && !deadEnds.empty())
                {
                    const std::uint32_t vertex = deadEnds.back();
                    deadEnds.pop_back();
                    if (live[vertex] > 0)
                        fan = vertex;
                }
                for (; fan < 0 && cursor < vertexCount; ++cursor)
                    if (live[cursor] > 0)
                        fan = static_cast<std::int64_t>(cursor);
            }
            return order;
        }

        /// Triangles over the same three positions keep their order.
        void keepTies(std::vector<std::uint32_t>& order, const PackedVertex* vertices, std::size_t stride,
            const std::vector<std::uint32_t>& indices)
        {
            const auto bits = [&](std::uint32_t vertex) {
                std::array<std::uint32_t, 3> value;
                for (std::size_t axis = 0; axis < 3; ++axis)
                {
                    // Adding zero turns negative zero positive.
                    const float coordinate = vertices[vertex * stride].mPosition[axis] + 0.f;
                    std::memcpy(&value[axis], &coordinate, sizeof(float));
                }
                return value;
            };
            std::vector<std::pair<std::array<std::uint32_t, 9>, std::uint32_t>> keys(order.size());
            for (std::size_t triangle = 0; triangle < keys.size(); ++triangle)
            {
                std::array<std::array<std::uint32_t, 3>, 3> corners
                    = { bits(indices[triangle * 3]), bits(indices[triangle * 3 + 1]), bits(indices[triangle * 3 + 2]) };
                std::sort(corners.begin(), corners.end());
                for (std::size_t corner = 0; corner < 3; ++corner)
                    std::copy(
                        corners[corner].begin(), corners[corner].end(), keys[triangle].first.begin() + corner * 3);
                keys[triangle].second = static_cast<std::uint32_t>(triangle);
            }
            std::sort(keys.begin(), keys.end());
            std::vector<std::uint32_t> place(order.size());
            for (std::size_t slot = 0; slot < order.size(); ++slot)
                place[order[slot]] = static_cast<std::uint32_t>(slot);
            std::vector<std::uint32_t> slots;
            for (std::size_t begin = 0, end = 0; begin < keys.size(); begin = end)
            {
                for (end = begin + 1; end < keys.size() && keys[end].first == keys[begin].first; ++end)
                {
                }
                if (end - begin < 2)
                    continue;
                // Members sorted by source index take the sorted slots.
                slots.clear();
                for (std::size_t member = begin; member < end; ++member)
                    slots.push_back(place[keys[member].second]);
                std::sort(slots.begin(), slots.end());
                for (std::size_t member = begin; member < end; ++member)
                    order[slots[member - begin]] = keys[member].second;
            }
        }

        bool appendTriangles(const osg::PrimitiveSet& primitives, std::vector<std::uint32_t>& indices)
        {
            if (dynamic_cast<const osg::DrawArrayLengths*>(&primitives) != nullptr)
                return false;
            const unsigned int count = primitives.getNumIndices();
            switch (primitives.getMode())
            {
                case GL_TRIANGLES:
                    for (unsigned int i = 0; i + 2 < count; i += 3)
                    {
                        indices.push_back(primitives.index(i));
                        indices.push_back(primitives.index(i + 1));
                        indices.push_back(primitives.index(i + 2));
                    }
                    return true;
                case GL_QUADS:
                    for (unsigned int i = 0; i + 3 < count; i += 4)
                    {
                        indices.push_back(primitives.index(i));
                        indices.push_back(primitives.index(i + 1));
                        indices.push_back(primitives.index(i + 2));
                        indices.push_back(primitives.index(i));
                        indices.push_back(primitives.index(i + 2));
                        indices.push_back(primitives.index(i + 3));
                    }
                    return true;
                case GL_TRIANGLE_STRIP:
                    for (unsigned int i = 2; i < count; ++i)
                    {
                        const unsigned int a = (i % 2 == 0) ? i - 2 : i - 1;
                        const unsigned int b = (i % 2 == 0) ? i - 1 : i - 2;
                        indices.push_back(primitives.index(a));
                        indices.push_back(primitives.index(b));
                        indices.push_back(primitives.index(i));
                    }
                    return true;
                case GL_TRIANGLE_FAN:
                    for (unsigned int i = 2; i < count; ++i)
                    {
                        indices.push_back(primitives.index(0));
                        indices.push_back(primitives.index(i - 1));
                        indices.push_back(primitives.index(i));
                    }
                    return true;
                default:
                    return false;
            }
        }

        template <class Array>
        const Array* perVertexArray(const osg::Array* array, std::size_t vertices)
        {
            const Array* typed = dynamic_cast<const Array*>(array);
            if (typed == nullptr || typed->getBinding() != osg::Array::BIND_PER_VERTEX || typed->size() != vertices)
                return nullptr;
            return typed;
        }

        /// Feeds every input packGeometry reads, in fixed order.
        template <class Sink>
        bool visitInputs(const osg::Geometry& geometry, Sink&& sink)
        {
            const auto array = [&](const osg::Array* value) {
                const std::uint64_t header[5] = { reinterpret_cast<std::uintptr_t>(value),
                    value != nullptr ? static_cast<std::uint64_t>(value->getType()) : 0u,
                    value != nullptr ? static_cast<std::uint64_t>(value->getBinding()) : 0u,
                    value != nullptr ? value->getNumElements() : 0u,
                    value != nullptr ? value->getTotalDataSize() : 0u };
                sink(header, sizeof(header));
                if (header[4] != 0)
                    sink(value->getDataPointer(), header[4]);
            };
            const std::uint32_t counts[3] = { geometry.getNumTexCoordArrays(), geometry.getNumVertexAttribArrays(),
                geometry.getNumPrimitiveSets() };
            sink(counts, sizeof(counts));
            array(geometry.getVertexArray());
            array(geometry.getNormalArray());
            array(geometry.getColorArray());
            for (unsigned int unit = 0; unit < counts[0]; ++unit)
                array(geometry.getTexCoordArray(unit));
            for (unsigned int i = 0; i < counts[1]; ++i)
                array(geometry.getVertexAttribArray(i));
            for (unsigned int i = 0; i < counts[2]; ++i)
            {
                const osg::PrimitiveSet& primitives = *geometry.getPrimitiveSet(i);
                std::uint64_t header[5]
                    = { reinterpret_cast<std::uintptr_t>(&primitives), static_cast<std::uint64_t>(primitives.getType()),
                          primitives.getMode(), primitives.getNumIndices(), 0 };
                if (const osg::DrawElements* elements = primitives.getDrawElements())
                {
                    header[4] = elements->getTotalDataSize();
                    sink(header, sizeof(header));
                    if (header[4] != 0)
                        sink(elements->getDataPointer(), header[4]);
                }
                else if (primitives.getType() == osg::PrimitiveSet::DrawArraysPrimitiveType)
                {
                    header[4] = static_cast<std::uint64_t>(static_cast<const osg::DrawArrays&>(primitives).getFirst());
                    sink(header, sizeof(header));
                }
                else
                    return false;
            }
            return true;
        }
    }

    bool sharesFirstUv(const osg::Geometry& geometry)
    {
        const osg::Array* first = geometry.getTexCoordArray(0);
        for (unsigned int unit = 1; unit < 7 && unit < geometry.getNumTexCoordArrays(); ++unit)
        {
            const osg::Array* array = geometry.getTexCoordArray(unit);
            if (array == nullptr || array == first)
                continue;
            if (first == nullptr)
                return false;
            const auto* coordinates = dynamic_cast<const osg::Vec2Array*>(array);
            const auto* base = dynamic_cast<const osg::Vec2Array*>(first);
            if (coordinates == nullptr || base == nullptr || *coordinates != *base)
                return false;
        }
        return true;
    }

    const std::vector<std::uint8_t>& GeometryFacets::get(const osg::Vec3Array& positions, const osg::Vec3Array* normals,
        const osg::Vec3f& overallNormal, const std::vector<std::uint32_t>& indices)
    {
        if (std::equal(mPositions.begin(), mPositions.end(), positions.begin(), positions.end()) && mIndices == indices
            && (normals != nullptr ? std::equal(mNormals.begin(), mNormals.end(), normals->begin(), normals->end())
                                   : mNormals.empty() && mOverallNormal == overallNormal))
            return mFaceted;
        mFaceted = findFacetedVertices(positions, normals, overallNormal, indices);
        mPositions.assign(positions.begin(), positions.end());
        if (normals != nullptr)
            mNormals.assign(normals->begin(), normals->end());
        else
            mNormals.clear();
        mOverallNormal = overallNormal;
        mIndices = indices;
        return mFaceted;
    }

    bool packGeometry(const osg::Geometry& geometry, std::vector<std::uint8_t>& vertexBytes,
        std::vector<std::uint32_t>& indices, GeometryFacets* facets, bool wide)
    {
        const osg::Vec3Array* positions = dynamic_cast<const osg::Vec3Array*>(geometry.getVertexArray());
        if (positions == nullptr || positions->empty())
            return false;
        const std::size_t count = positions->size();
        const osg::Vec3Array* normals = perVertexArray<osg::Vec3Array>(geometry.getNormalArray(), count);
        osg::Vec3f overallNormal(0.f, 0.f, 1.f);
        if (geometry.getNormalArray() != nullptr && normals == nullptr)
        {
            const auto* overall = dynamic_cast<const osg::Vec3Array*>(geometry.getNormalArray());
            if (overall == nullptr || overall->getBinding() != osg::Array::BIND_OVERALL || overall->size() != 1)
                return false;
            overallNormal = (*overall)[0];
        }

        const osg::Array* colorArray = geometry.getColorArray();
        const osg::Vec4Array* colors = nullptr;
        const osg::Vec3Array* colorsRgb = nullptr;
        const osg::Vec4ubArray* colorsUb = nullptr;
        osg::Vec4f overallColor(1.f, 1.f, 1.f, 1.f);
        if (colorArray != nullptr)
        {
            if (colorArray->getBinding() == osg::Array::BIND_OVERALL && colorArray->getNumElements() == 1)
            {
                if (const auto* c = dynamic_cast<const osg::Vec4Array*>(colorArray))
                    overallColor = (*c)[0];
                else if (const auto* rgb = dynamic_cast<const osg::Vec3Array*>(colorArray))
                    overallColor = osg::Vec4f((*rgb)[0], 1.f);
                else if (const auto* cub = dynamic_cast<const osg::Vec4ubArray*>(colorArray))
                    overallColor = osg::Vec4f(
                        (*cub)[0].r() / 255.f, (*cub)[0].g() / 255.f, (*cub)[0].b() / 255.f, (*cub)[0].a() / 255.f);
                else
                    return false;
            }
            else
            {
                colors = perVertexArray<osg::Vec4Array>(colorArray, count);
                colorsRgb = perVertexArray<osg::Vec3Array>(colorArray, count);
                colorsUb = perVertexArray<osg::Vec4ubArray>(colorArray, count);
                if (colors == nullptr && colorsRgb == nullptr && colorsUb == nullptr)
                    return false;
            }
        }

        const osg::Vec2Array* uv[8] = {};
        const osg::Vec4Array* tangents = nullptr;
        for (unsigned int unit = 0; unit < geometry.getNumTexCoordArrays(); ++unit)
        {
            const osg::Array* array = geometry.getTexCoordArray(unit);
            if (array == nullptr)
                continue;
            if (unit < 7)
            {
                uv[unit] = perVertexArray<osg::Vec2Array>(array, count);
                if (uv[unit] == nullptr)
                    return false;
            }
            else if (unit == 7)
            {
                tangents = perVertexArray<osg::Vec4Array>(array, count);
                if (tangents == nullptr)
                {
                    uv[unit] = perVertexArray<osg::Vec2Array>(array, count);
                    if (uv[unit] == nullptr)
                        return false;
                }
            }
            else
                return false;
        }
        const osg::UIntArray* materials = perVertexArray<osg::UIntArray>(geometry.getVertexAttribArray(7), count);
        const auto* skin = perVertexArray<osg::Vec2uiArray>(geometry.getVertexAttribArray(8), count);
        for (unsigned int i = 0; i < geometry.getNumVertexAttribArrays(); ++i)
            if (geometry.getVertexAttribArray(i) != nullptr
                && !((i == 7 && materials != nullptr) || (i == 8 && skin != nullptr)))
                return false;

        for (unsigned int i = 0; i < geometry.getNumPrimitiveSets(); ++i)
            if (!appendTriangles(*geometry.getPrimitiveSet(i), indices))
                return false;
        // An index past the arrays would read another mesh.
        std::size_t kept = 0;
        for (std::size_t i = 0; i + 2 < indices.size(); i += 3)
        {
            if (indices[i] >= count || indices[i + 1] >= count || indices[i + 2] >= count)
                continue;
            std::copy_n(indices.begin() + static_cast<std::ptrdiff_t>(i), 3,
                indices.begin() + static_cast<std::ptrdiff_t>(kept));
            kept += 3;
        }
        indices.resize(kept);
        if (indices.empty())
            return false;
        const std::vector<std::uint8_t> uncached = facets == nullptr
            ? findFacetedVertices(*positions, normals, overallNormal, indices)
            : std::vector<std::uint8_t>{};
        const std::vector<std::uint8_t>& faceted
            = facets != nullptr ? facets->get(*positions, normals, overallNormal, indices) : uncached;

        wide = wide || !sharesFirstUv(geometry);
        const std::size_t stride = wide ? 2 : 1;
        vertexBytes.assign(count * stride * sizeof(PackedVertex), 0);
        PackedVertex* out = reinterpret_cast<PackedVertex*>(vertexBytes.data());
        for (std::size_t i = 0; i < count; ++i)
        {
            PackedVertex& v = out[i * stride];
            v.mMaterial = materials != nullptr ? (*materials)[i] : 0;
            if (skin != nullptr)
            {
                v.mPalette = (*skin)[i].x();
                v.mGroup = (*skin)[i].y();
            }
            v.mPalette |= std::uint32_t{ faceted[i] } << sFacetedBit;
            const osg::Vec3f& p = (*positions)[i];
            const osg::Vec3f n = normals != nullptr ? (*normals)[i] : overallNormal;
            v.mPosition[0] = p.x();
            v.mPosition[1] = p.y();
            v.mPosition[2] = p.z();
            v.mNormal[0] = n.x();
            v.mNormal[1] = n.y();
            v.mNormal[2] = n.z();
            osg::Vec4f c = overallColor;
            if (colors != nullptr)
                c = (*colors)[i];
            else if (colorsRgb != nullptr)
                c = osg::Vec4f((*colorsRgb)[i], 1.f);
            else if (colorsUb != nullptr)
            {
                const osg::Vec4ub& cub = (*colorsUb)[i];
                c = osg::Vec4f(cub.r() / 255.f, cub.g() / 255.f, cub.b() / 255.f, cub.a() / 255.f);
            }
            for (int k = 0; k < 4; ++k)
                v.mColor[k] = static_cast<unsigned char>(std::clamp(c[k], 0.f, 1.f) * 255.f + 0.5f);
            if (uv[0] != nullptr)
            {
                v.mUv[0] = (*uv[0])[i].x();
                v.mUv[1] = (*uv[0])[i].y();
            }
            for (int unit = 1; wide && unit < 7; ++unit)
            {
                if (uv[unit] == nullptr)
                    continue;
                const osg::Vec2f& t = (*uv[unit])[i];
                PackedUvs& sets = reinterpret_cast<PackedUvs&>(out[i * stride + 1]);
                sets.mUv[unit - 1][0] = t.x();
                sets.mUv[unit - 1][1] = t.y();
            }
            if (tangents != nullptr)
            {
                const osg::Vec4f& t = (*tangents)[i];
                for (int k = 0; k < 4; ++k)
                    v.mTexCoord7[k] = t[k];
            }
            else if (uv[7] != nullptr)
            {
                const osg::Vec2f& t = (*uv[7])[i];
                v.mTexCoord7[0] = t.x();
                v.mTexCoord7[1] = t.y();
            }
        }
        if (wide)
            for (std::uint32_t& index : indices)
                index *= 2;
        return true;
    }

    bool isWidePack(const osg::Geometry& geometry, std::size_t vertexBytes)
    {
        const osg::Array* positions = geometry.getVertexArray();
        return positions != nullptr && vertexBytes > positions->getNumElements() * sizeof(PackedVertex);
    }

    std::size_t countVertexRuns(const std::vector<std::uint32_t>& indices, std::size_t vertexCount)
    {
        std::vector<std::uint32_t> stamp(vertexCount, 0);
        std::uint32_t time = sReuseWindow + 1;
        std::uint32_t wave = 0;
        std::uint32_t group = 0;
        std::size_t runs = 0;
        const auto missing = [&](std::uint32_t vertex) { return time - stamp[vertex] > sReuseWindow ? 1u : 0u; };
        for (std::size_t i = 0; i + 2 < indices.size(); i += 3)
        {
            const std::uint32_t misses = missing(indices[i]) + missing(indices[i + 1]) + missing(indices[i + 2]);
            // A full wave or group starts with an empty window.
            if (wave + misses > sWaveVertices || group + 1 > sGroupTriangles)
            {
                time += sReuseWindow + 1;
                wave = 0;
                group = 0;
            }
            for (std::size_t corner = 0; corner < 3; ++corner)
            {
                const std::uint32_t vertex = indices[i + corner];
                if (missing(vertex) == 0)
                    continue;
                stamp[vertex] = time++;
                ++runs;
                ++wave;
            }
            ++group;
        }
        return runs;
    }

    void optimizeVertexReuse(std::vector<std::uint8_t>& vertices, std::vector<std::uint32_t>& indices, bool wide)
    {
        // A wide vertex moves as a record pair.
        const std::size_t stride = wide ? 2 : 1;
        const std::size_t vertexCount = vertices.size() / sizeof(PackedVertex) / stride;
        if (indices.size() < 6 || vertexCount == 0)
            return;
        if (wide)
            for (std::uint32_t& index : indices)
                index /= 2;
        const auto* packed = reinterpret_cast<const PackedVertex*>(vertices.data());
        std::vector<std::uint32_t> order = tipsify(indices, vertexCount);
        keepTies(order, packed, stride, indices);
        std::vector<std::uint32_t> reordered;
        reordered.reserve(indices.size());
        for (const std::uint32_t triangle : order)
            for (std::size_t corner = 0; corner < 3; ++corner)
                reordered.push_back(indices[std::size_t{ triangle } * 3 + corner]);
        // Vertices follow their first use; unused ones go last.
        constexpr std::uint32_t unset = ~0u;
        std::vector<std::uint32_t> remap(vertexCount, unset);
        std::uint32_t next = 0;
        for (std::uint32_t& index : reordered)
        {
            if (remap[index] == unset)
                remap[index] = next++;
            index = remap[index] * static_cast<std::uint32_t>(stride);
        }
        for (std::uint32_t& target : remap)
            if (target == unset)
                target = next++;
        const std::size_t recordBytes = stride * sizeof(PackedVertex);
        std::vector<std::uint8_t> moved(vertices.size());
        for (std::size_t vertex = 0; vertex < vertexCount; ++vertex)
            std::memcpy(moved.data() + std::size_t{ remap[vertex] } * recordBytes,
                vertices.data() + vertex * recordBytes, recordBytes);
        vertices.swap(moved);
        indices.swap(reordered);
    }

    bool PackedGeometry::pack(const osg::Geometry& geometry, GeometryFacets* facets)
    {
        std::size_t at = 0;
        bool same = mKnown;
        const bool known = visitInputs(geometry, [&](const void* data, std::size_t size) {
            same = same && size <= mInputs.size() - at && std::memcmp(mInputs.data() + at, data, size) == 0;
            at += same ? size : 0;
        });
        if (known && same && at == mInputs.size())
            return mPacked;
        mInputs.clear();
        mKnown = known && visitInputs(geometry, [&](const void* data, std::size_t size) {
            const auto* bytes = static_cast<const std::uint8_t*>(data);
            mInputs.insert(mInputs.end(), bytes, bytes + size);
        });
        mVertices.clear();
        mIndices.clear();
        mPacked = packGeometry(geometry, mVertices, mIndices, facets);
        mVersion = sPackVersions.fetch_add(1, std::memory_order_relaxed) + 1;
        mIndexEnd = mIndices.empty() ? 0 : *std::max_element(mIndices.begin(), mIndices.end()) + 1;
        return mPacked;
    }

    GeometryBatch::GeometryBatch()
    {
        mGeometry->setVertexArray(new osg::Vec3Array);
        mGeometry->setNormalArray(new osg::Vec3Array, osg::Array::BIND_PER_VERTEX);
        mGeometry->setColorArray(new osg::Vec4ubArray, osg::Array::BIND_PER_VERTEX);
        for (unsigned int unit = 0; unit < 7; ++unit)
            mGeometry->setTexCoordArray(unit, new osg::Vec2Array, osg::Array::BIND_PER_VERTEX);
        mGeometry->setTexCoordArray(7, new osg::Vec4Array, osg::Array::BIND_PER_VERTEX);
        mGeometry->setVertexAttribArray(7, new osg::UIntArray, osg::Array::BIND_PER_VERTEX);
        mGeometry->setVertexAttribArray(8, new osg::Vec2uiArray, osg::Array::BIND_PER_VERTEX);
        mGeometry->addPrimitiveSet(new osg::DrawElementsUInt(GL_TRIANGLES));
    }

    bool GeometryBatch::add(const osg::Geometry& geometry, std::uint32_t material, bool clockwise)
    {
        std::vector<std::uint8_t> bytes;
        std::vector<std::uint32_t> indices;
        if (!packGeometry(geometry, bytes, indices))
            return false;
        auto& positions = *static_cast<osg::Vec3Array*>(mGeometry->getVertexArray());
        auto& normals = *static_cast<osg::Vec3Array*>(mGeometry->getNormalArray());
        auto& colors = *static_cast<osg::Vec4ubArray*>(mGeometry->getColorArray());
        auto& materials = *static_cast<osg::UIntArray*>(mGeometry->getVertexAttribArray(7));
        auto& skin = *static_cast<osg::Vec2uiArray*>(mGeometry->getVertexAttribArray(8));
        auto& tangents = *static_cast<osg::Vec4Array*>(mGeometry->getTexCoordArray(7));
        const auto first = static_cast<std::uint32_t>(positions.size());
        const auto* vertices = reinterpret_cast<const PackedVertex*>(bytes.data());
        const std::size_t stride = isWidePack(geometry, bytes.size()) ? 2 : 1;
        for (std::size_t i = 0; i < bytes.size() / sizeof(PackedVertex) / stride; ++i)
        {
            const PackedVertex& v = vertices[i * stride];
            positions.push_back({ v.mPosition[0], v.mPosition[1], v.mPosition[2] });
            normals.push_back({ v.mNormal[0], v.mNormal[1], v.mNormal[2] });
            colors.push_back({ v.mColor[0], v.mColor[1], v.mColor[2], v.mColor[3] });
            materials.push_back(material);
            skin.push_back({ 0, 0 });
            tangents.push_back({ v.mTexCoord7[0], v.mTexCoord7[1], v.mTexCoord7[2], v.mTexCoord7[3] });
            static_cast<osg::Vec2Array*>(mGeometry->getTexCoordArray(0))->push_back({ v.mUv[0], v.mUv[1] });
            // A narrow part repeats its first UV set.
            const auto* sets = stride == 2 ? reinterpret_cast<const PackedUvs*>(&vertices[i * stride + 1]) : nullptr;
            for (unsigned int unit = 1; unit < 7; ++unit)
                static_cast<osg::Vec2Array*>(mGeometry->getTexCoordArray(unit))
                    ->push_back(sets != nullptr ? osg::Vec2f(sets->mUv[unit - 1][0], sets->mUv[unit - 1][1])
                                                : osg::Vec2f(v.mUv[0], v.mUv[1]));
        }
        if (stride == 2)
            for (std::uint32_t& index : indices)
                index /= 2;
        if (clockwise)
            for (std::size_t i = 0; i + 2 < indices.size(); i += 3)
                std::swap(indices[i + 1], indices[i + 2]);
        auto& output = *static_cast<osg::DrawElementsUInt*>(mGeometry->getPrimitiveSet(0));
        for (std::uint32_t index : indices)
            output.push_back(first + index);
        return true;
    }
}
