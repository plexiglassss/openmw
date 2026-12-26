#include <components/sceneutil/affineskinning.hpp>
#include <components/sceneutil/modelvertexbuffers.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/sceneutil/shadowsbin.hpp>
#include <components/sceneutil/skeleton.hpp>
#include <components/sceneutil/vertexattributes.hpp>

#include <gtest/gtest.h>

#include <osg/Geode>
#include <osg/MatrixTransform>
#include <osg/TriangleFunctor>
#include <osgUtil/CullVisitor>
#include <osgUtil/RenderLeaf>
#include <osgUtil/RenderStage>
#include <osgUtil/StateGraph>

#include <atomic>
#include <chrono>
#include <functional>
#include <limits>
#include <cmath>
#include <thread>
#include <utility>

namespace
{
    struct Triangles
    {
        std::vector<osg::Vec3f> vertices;
        void operator()(const osg::Vec3f& a, const osg::Vec3f& b, const osg::Vec3f& c)
        {
            vertices.insert(vertices.end(), { a, b, c });
        }
    };

    std::vector<osg::Vec3f> posedVertices(const osg::Drawable& drawable)
    {
        osg::TriangleFunctor<Triangles> collector;
        drawable.accept(collector);
        return collector.vertices;
    }

    class CaptureCull : public osgUtil::CullVisitor
    {
    public:
        CaptureCull()
        {
            setStateGraph(new osgUtil::StateGraph);
            setRenderStage(new osgUtil::RenderStage);
        }
        void apply(osg::Node& node) override { traverse(node); }
        void apply(osg::Group& node) override { traverse(node); }
        void apply(osg::Geode& node) override { traverse(node); }
        void apply(osg::MatrixTransform& node) override { traverse(node); }
        void apply(osg::Geometry& geometry) override { captured = &geometry; }
        osg::ref_ptr<osg::Geometry> captured;
    };

    struct RigFixture
    {
        osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
        osg::ref_ptr<osg::MatrixTransform> bone = new osg::MatrixTransform;
        osg::ref_ptr<osg::Geode> geode = new osg::Geode;
        osg::ref_ptr<osg::Geometry> source = new osg::Geometry;
        osg::ref_ptr<SceneUtil::RigGeometry> rig = new SceneUtil::RigGeometry;

        RigFixture()
        {
            auto* positions = new osg::Vec3Array;
            positions->push_back({ -0.8f, -0.3f, 0.f });
            positions->push_back({ -0.2f, -0.3f, 0.f });
            positions->push_back({ -0.5f, 0.3f, 0.f });
            auto* normals = new osg::Vec3Array;
            normals->assign(3, osg::Vec3f(0, 0, 1));
            auto* tangents = new osg::Vec4Array;
            tangents->assign(3, osg::Vec4f(1, 0, 0, -1));
            auto* fallback = new osg::Vec4Array;
            fallback->assign(3, osg::Vec4f(0, 1, 0, 1));
            fallback->setUserValue(SceneUtil::FallbackTangentUserValue, true);
            source->setVertexArray(positions);
            source->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
            source->setTexCoordArray(7, tangents, osg::Array::BIND_PER_VERTEX);
            source->setVertexAttribArray(SceneUtil::FallbackTangentAttribute, fallback, osg::Array::BIND_PER_VERTEX);
            source->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, 3));
            source->setUseVertexBufferObjects(true);
            source->setUseDisplayList(false);
            rig->setSourceGeometry(source);
            rig->setBoneInfo({ { "bone", osg::BoundingSpheref(osg::Vec3f(), 2.f), osg::Matrixf() } });
            rig->setInfluences({ { { 0, 1.f } }, { { 0, 1.f } }, { { 0, 1.f } } });
            rig->setTransform(osg::Matrixf());
            bone->setName("bone");
            skeleton->addChild(bone);
            skeleton->addChild(geode);
            geode->addDrawable(rig);
        }

        osg::ref_ptr<osg::Geometry> frame(unsigned int number)
        {
            osg::NodeVisitor update(osg::NodeVisitor::UPDATE_VISITOR, osg::NodeVisitor::TRAVERSE_ALL_CHILDREN);
            update.setTraversalNumber(number);
            skeleton->accept(update);
            CaptureCull cull;
            cull.setTraversalNumber(number);
            skeleton->accept(cull);
            return cull.captured;
        }
    };

    TEST(GpuSkinning, AffineSimdMatchesScalarAndPreservesProjectiveFallback)
    {
        const osg::Matrixf transforms[] = {
            osg::Matrixf(),
            osg::Matrixf(2.f, .3f, -.4f, 0.f, -.1f, 3.f, .2f, 0.f,
                .7f, -.8f, -2.f, 0.f, 5.f, -8.f, 9.f, 1.f),
            osg::Matrixf::translate(-4.f, 12.f, 1.f),
            osg::Matrixf::scale(0.f, -2.f, 100.f)
        };
        for (const auto& matrix : transforms)
        {
            const SceneUtil::AffineSkinning simd(matrix, true);
            const SceneUtil::AffineSkinning scalar(matrix, false);
            for (int i = -100; i <= 100; ++i)
            {
                const osg::Vec3f input(i * .021f, (i % 13) * -.17f, (i % 17) * .32f);
                for (int axis = 0; axis < 3; ++axis)
                {
                    EXPECT_FLOAT_EQ(simd.position(input)[axis], scalar.position(input)[axis]);
                    EXPECT_FLOAT_EQ(simd.direction(input)[axis], scalar.direction(input)[axis]);
                }
            }
        }
        osg::Matrixf projective;
        projective(0, 3) = .2f;
        const SceneUtil::AffineSkinning scalar(projective, false);
        const osg::Vec3f input(1.f, 2.f, 3.f);
        EXPECT_EQ(scalar.position(input), projective.preMult(input));
        const osg::Matrixf identity;
        const SceneUtil::AffineSkinning simd(identity, true);
        const osg::Vec3f bad(std::numeric_limits<float>::infinity(), 2.f, 3.f);
        const osg::Vec3f expected = identity.preMult(bad);
        const osg::Vec3f actual = simd.position(bad);
        for (int axis = 0; axis < 3; ++axis)
        {
            if (std::isnan(expected[axis]))
                EXPECT_TRUE(std::isnan(actual[axis]));
            else
                EXPECT_EQ(actual[axis], expected[axis]);
        }
    }

    TEST(GpuSkinning, OptionalModelVertexBuffersSkipDynamicAndSpecialGeometry)
    {
        struct SpecialGeometry : osg::Geometry {};
        osg::ref_ptr<osg::Geometry> plain = new osg::Geometry;
        osg::ref_ptr<osg::Geometry> dynamic = new osg::Geometry;
        osg::ref_ptr<osg::Geometry> special = new SpecialGeometry;
        for (auto* geometry : {plain.get(), dynamic.get(), special.get()})
        {
            geometry->setUseVertexBufferObjects(false);
            geometry->setUseDisplayList(true);
        }
        dynamic->setDataVariance(osg::Object::DYNAMIC);
        osg::ref_ptr<osg::Geode> root = new osg::Geode;
        root->addDrawable(plain);
        root->addDrawable(dynamic);
        root->addDrawable(special);
        SceneUtil::UseVertexBuffersVisitor visitor;
        root->accept(visitor);
        EXPECT_TRUE(plain->getUseVertexBufferObjects());
        EXPECT_FALSE(plain->getUseDisplayList());
        EXPECT_FALSE(dynamic->getUseVertexBufferObjects());
        EXPECT_TRUE(dynamic->getUseDisplayList());
        EXPECT_FALSE(special->getUseVertexBufferObjects());
        EXPECT_TRUE(special->getUseDisplayList());
    }

    TEST(GpuSkinning, PreservesCpuPickingAndDeferredPrimitiveBounds)
    {
        RigFixture fixture;
        const auto original = posedVertices(*fixture.rig);
        ASSERT_TRUE(fixture.rig->setGpuSkinning(true));
        EXPECT_EQ(posedVertices(*fixture.rig), original);
        fixture.bone->setMatrix(osg::Matrix::translate(1, 2, 3));
        auto rendered = fixture.frame(1);
        ASSERT_TRUE(rendered);
        // Render vertices stay immutable; both primitive interfaces expose the published skinned pose.
        EXPECT_EQ(rendered->getVertexArray(), fixture.source->getVertexArray());
        auto picked = posedVertices(*fixture.rig);
        ASSERT_EQ(picked.size(), original.size());
        for (std::size_t i = 0; i < original.size(); ++i)
            EXPECT_EQ(picked[i], original[i] + osg::Vec3f(1, 2, 3));
        EXPECT_EQ(posedVertices(*rendered), picked);
        fixture.bone->setMatrix(osg::Matrix::translate(9, 9, 9));
        EXPECT_EQ(posedVertices(*fixture.rig), picked); // no cull yet
        EXPECT_EQ(posedVertices(*rendered), picked);
        fixture.rig->setGpuSkinning(false);
        auto cpuFrame = fixture.frame(2);
        EXPECT_EQ(posedVertices(*cpuFrame), posedVertices(*fixture.rig));
        EXPECT_NE(posedVertices(*fixture.rig), picked);
    }

    // Models an attached osg::Array with an allocated object but no usable
    // backing storage, as observed in the 2026-12-08 Windows crash dump.
    class NullBackingVec4Array : public osg::Vec4Array
    {
    public:
        const GLvoid* getDataPointer() const override { return nullptr; }
    };

    TEST(GpuSkinning, ReplacesTangentArraysWithUnavailableBackingStorage)
    {
        RigFixture fixture;
        auto first = fixture.frame(1);
        ASSERT_TRUE(first);

        osg::ref_ptr<NullBackingVec4Array> tangent = new NullBackingVec4Array;
        tangent->assign(3, osg::Vec4f(1, 0, 0, -1));
        osg::ref_ptr<NullBackingVec4Array> fallback = new NullBackingVec4Array;
        fallback->assign(3, osg::Vec4f(0, 1, 0, 1));
        first->setTexCoordArray(7, tangent, osg::Array::BIND_PER_VERTEX);
        first->setVertexAttribArray(SceneUtil::FallbackTangentAttribute, fallback, osg::Array::BIND_PER_VERTEX);

        fixture.frame(2);
        auto repaired = fixture.frame(3);
        ASSERT_EQ(repaired, first);
        auto* repairedTangent = dynamic_cast<osg::Vec4Array*>(repaired->getTexCoordArray(7));
        auto* repairedFallback
            = dynamic_cast<osg::Vec4Array*>(repaired->getVertexAttribArray(SceneUtil::FallbackTangentAttribute));
        ASSERT_NE(repairedTangent, nullptr);
        ASSERT_NE(repairedFallback, nullptr);
        EXPECT_NE(repairedTangent, tangent.get());
        EXPECT_NE(repairedFallback, fallback.get());
        EXPECT_NE(repairedTangent->getDataPointer(), nullptr);
        EXPECT_NE(repairedFallback->getDataPointer(), nullptr);
        EXPECT_EQ(repairedTangent->getVertexBufferObject(), repaired->getVertexArray()->getVertexBufferObject());
        EXPECT_EQ(repairedFallback->getVertexBufferObject(), repaired->getVertexArray()->getVertexBufferObject());
        EXPECT_EQ((*repairedTangent)[2], osg::Vec4f(1, 0, 0, -1));
        EXPECT_EQ((*repairedFallback)[2], osg::Vec4f(0, 1, 0, 1));
    }

    TEST(GpuSkinning, RejectsSourceTangentsWithoutBackingStorage)
    {
        RigFixture fixture;
        osg::ref_ptr<NullBackingVec4Array> tangent = new NullBackingVec4Array;
        tangent->assign(3, osg::Vec4f(1, 0, 0, -1));
        osg::ref_ptr<NullBackingVec4Array> fallback = new NullBackingVec4Array;
        fallback->assign(3, osg::Vec4f(0, 1, 0, 1));
        fallback->setUserValue(SceneUtil::FallbackTangentUserValue, true);
        fixture.source->setTexCoordArray(7, tangent, osg::Array::BIND_PER_VERTEX);
        fixture.source->setVertexAttribArray(
            SceneUtil::FallbackTangentAttribute, fallback, osg::Array::BIND_PER_VERTEX);
        fixture.rig->setSourceGeometry(fixture.source);

        auto rendered = fixture.frame(1);
        ASSERT_TRUE(rendered);
        EXPECT_EQ(rendered->getTexCoordArray(7), nullptr);
        EXPECT_EQ(rendered->getVertexAttribArray(SceneUtil::FallbackTangentAttribute), nullptr);
        EXPECT_EQ(posedVertices(*rendered).size(), 3u);
    }

    TEST(GpuSkinning, RecoversClearedCpuTangentBuffers)
    {
        RigFixture fixture;
        auto first = fixture.frame(1);
        ASSERT_TRUE(first);
        auto* tangents = dynamic_cast<osg::Vec4Array*>(first->getTexCoordArray(7));
        auto* fallback
            = dynamic_cast<osg::Vec4Array*>(first->getVertexAttribArray(SceneUtil::FallbackTangentAttribute));
        ASSERT_NE(tangents, nullptr);
        ASSERT_NE(fallback, nullptr);
        // Reproduces the crash dump's condition: an allocated osg::Array
        // whose backing vector has become empty, while influences still
        // reference the last vertex.
        tangents->clear();
        fallback->clear();
        ASSERT_EQ(tangents->size(), 0u);
        fixture.frame(2);
        auto recovered = fixture.frame(3);
        ASSERT_EQ(recovered, first);
        ASSERT_EQ(tangents->size(), 3u);
        ASSERT_EQ(fallback->size(), 3u);
        EXPECT_EQ((*tangents)[2], osg::Vec4f(1, 0, 0, -1));
        EXPECT_EQ((*fallback)[2], osg::Vec4f(0, 1, 0, 1));
        EXPECT_EQ(tangents->getVertexBufferObject(), recovered->getVertexArray()->getVertexBufferObject());
        EXPECT_EQ(fallback->getVertexBufferObject(), recovered->getVertexArray()->getVertexBufferObject());
    }

    TEST(GpuSkinning, HandlesLateSourceTangentGenerationAndMalformedLengths)
    {
        RigFixture fixture;
        auto* sourceTangents = dynamic_cast<osg::Vec4Array*>(fixture.source->getTexCoordArray(7));
        auto* sourceFallback = dynamic_cast<osg::Vec4Array*>(
            fixture.source->getVertexAttribArray(SceneUtil::FallbackTangentAttribute));
        ASSERT_NE(sourceTangents, nullptr);
        ASSERT_NE(sourceFallback, nullptr);
        sourceTangents->clear();
        sourceFallback->clear();
        fixture.rig->setSourceGeometry(fixture.source);

        auto early = fixture.frame(1);
        ASSERT_TRUE(early);
        EXPECT_EQ(early->getTexCoordArray(7), nullptr);
        EXPECT_EQ(early->getVertexAttribArray(SceneUtil::FallbackTangentAttribute), nullptr);

        // A shader can fill the source after a CPU clone was first created.
        sourceTangents->assign(3, osg::Vec4f(1, 0, 0, -1));
        sourceFallback->assign(3, osg::Vec4f(0, 1, 0, 1));
        auto fresh = fixture.frame(2);
        auto repaired = fixture.frame(3);
        for (const auto& geometry : { fresh, repaired })
        {
            ASSERT_TRUE(geometry);
            auto* t = dynamic_cast<osg::Vec4Array*>(geometry->getTexCoordArray(7));
            auto* f = dynamic_cast<osg::Vec4Array*>(
                geometry->getVertexAttribArray(SceneUtil::FallbackTangentAttribute));
            ASSERT_NE(t, nullptr);
            ASSERT_NE(f, nullptr);
            ASSERT_EQ(t->size(), 3u);
            ASSERT_EQ(f->size(), 3u);
            EXPECT_EQ((*t)[2], osg::Vec4f(1, 0, 0, -1));
            EXPECT_EQ((*f)[2], osg::Vec4f(0, 1, 0, 1));
            EXPECT_EQ(t->getVertexBufferObject(), geometry->getVertexArray()->getVertexBufferObject());
            EXPECT_EQ(f->getVertexBufferObject(), geometry->getVertexArray()->getVertexBufferObject());
        }

        // An invalid partial tangent array is not indexed or bound.
        sourceTangents->resize(1);
        sourceFallback->resize(1);
        auto invalid = fixture.frame(4);
        ASSERT_TRUE(invalid);
        EXPECT_EQ(invalid->getTexCoordArray(7), nullptr);
        EXPECT_EQ(invalid->getVertexAttribArray(SceneUtil::FallbackTangentAttribute), nullptr);
        EXPECT_EQ(posedVertices(*invalid).size(), 3u);
    }

    TEST(GpuSkinning, PickingBeforeTangentGenerationCannotAliasSourceOnBufferReuse)
    {
        RigFixture fixture;
        auto* primary = static_cast<osg::Vec4Array*>(fixture.source->getTexCoordArray(7));
        auto* fallback = static_cast<osg::Vec4Array*>(
            fixture.source->getVertexAttribArray(SceneUtil::FallbackTangentAttribute));
        primary->clear();
        fallback->clear();
        ASSERT_EQ(posedVertices(*fixture.rig).size(), 3u); // buffer zero, before the first pose
        const osg::Vec4f p(1, 0, 0, -1);
        const osg::Vec4f f(0, 1, 0, 1);
        primary->assign(3, p);
        fallback->assign(3, f);
        fixture.bone->setMatrix(osg::Matrix::rotate(1.0, osg::Vec3(0, 0, 1)));
        auto first = fixture.frame(1);
        auto second = fixture.frame(2);
        for (const auto& cpu : { first, second })
        {
            ASSERT_TRUE(cpu);
            auto* t = dynamic_cast<osg::Vec4Array*>(cpu->getTexCoordArray(7));
            auto* u = dynamic_cast<osg::Vec4Array*>(cpu->getVertexAttribArray(SceneUtil::FallbackTangentAttribute));
            ASSERT_TRUE(t && u);
            EXPECT_NE(t, primary);
            EXPECT_NE(u, fallback);
            EXPECT_EQ(t->getVertexBufferObject(), cpu->getVertexArray()->getVertexBufferObject());
            EXPECT_EQ(u->getVertexBufferObject(), cpu->getVertexArray()->getVertexBufferObject());
            EXPECT_NE((*t)[2], p);
            EXPECT_NE((*u)[2], f);
        }
        EXPECT_EQ((*primary)[2], p);
        EXPECT_EQ((*fallback)[2], f);
    }

    // Swap an attachment from a data query. A test-only rescue reference prevents
    // undefined behavior on a regressed implementation and records the missing owner.
    class RebindingTangents : public osg::Vec4Array
    {
    public:
        mutable std::function<void()> onQuery;

        const GLvoid* getDataPointer() const override
        {
            if (onQuery)
            {
                auto invoke = std::exchange(onQuery, {});
                invoke();
            }
            return osg::Vec4Array::getDataPointer();
        }
    };

    TEST(GpuSkinning, KeepsBothTangentPairsAliveAcrossAttachmentReplacement)
    {
        for (bool fallback : { false, true })
        {
            RigFixture fixture;
            auto cpu = fixture.frame(1);
            ASSERT_TRUE(cpu);
            fixture.frame(2);
            auto attach = [fallback](osg::Geometry& geometry, osg::Vec4Array* array) {
                if (fallback)
                {
                    array->setUserValue(SceneUtil::FallbackTangentUserValue, true);
                    geometry.setVertexAttribArray(SceneUtil::FallbackTangentAttribute, array, osg::Array::BIND_PER_VERTEX);
                }
                else
                    geometry.setTexCoordArray(7, array, osg::Array::BIND_PER_VERTEX);
            };
            auto* src = new osg::Vec4Array(3);
            auto* dst = new RebindingTangents;
            dst->assign(3, osg::Vec4f(0, 1, 0, 1));
            attach(*fixture.source, src);
            attach(*cpu, dst);
            osg::ref_ptr<osg::Vec4Array> rescueSrc, rescueDst;
            osg::ref_ptr<osg::Vec4Array> nextSrc = new osg::Vec4Array(3);
            osg::ref_ptr<osg::Vec4Array> nextDst = new osg::Vec4Array(3);
            nextSrc->assign(3, osg::Vec4f(1, 0, 0, -1));
            bool rebound = false;
            dst->onQuery = [&] {
                if (src->referenceCount() == 1)
                    rescueSrc = src;
                if (dst->referenceCount() == 1)
                    rescueDst = dst;
                attach(*fixture.source, nextSrc);
                attach(*cpu, nextDst);
                rebound = true;
            };
            ASSERT_EQ(fixture.frame(3), cpu);
            EXPECT_TRUE(rebound);
            EXPECT_FALSE(rescueSrc.valid());
            EXPECT_FALSE(rescueDst.valid());
            fixture.frame(4);
            ASSERT_EQ(fixture.frame(5), cpu);
            EXPECT_EQ(fallback ? cpu->getVertexAttribArray(SceneUtil::FallbackTangentAttribute)
                               : cpu->getTexCoordArray(7), nextDst.get());
            EXPECT_EQ((*nextDst)[2], (*nextSrc)[2]);
        }
    }

    TEST(GpuSkinning, ConcurrentPickingSeesOnlyCompleteCpuPoses)
    {
        RigFixture fixture;
        const auto initial = posedVertices(*fixture.rig);
        ASSERT_EQ(initial.size(), 3u);
        ASSERT_TRUE(fixture.frame(1));
        std::atomic<bool> stop{ false };
        std::atomic<unsigned int> picks{ 0 };
        std::atomic<bool> torn{ false };
        std::thread picker([&] {
            do
            {
                const auto points = posedVertices(*fixture.rig);
                if (points.size() != initial.size())
                    torn = true;
                else
                {
                    const float shift = points[0].z();
                    for (std::size_t i = 0; i < points.size(); ++i)
                        if (points[i] != initial[i] + osg::Vec3f(0, 0, shift))
                            torn = true;
                }
                ++picks;
            } while (!stop.load());
        });
        while (!picks.load())
            std::this_thread::yield();
        for (unsigned int n = 2; n <= 301; ++n)
        {
            fixture.bone->setMatrix(osg::Matrix::translate(0, 0, n));
            fixture.frame(n);
        }
        stop = true;
        picker.join();
        EXPECT_FALSE(torn.load());
        EXPECT_GT(picks.load(), 0u);
        EXPECT_EQ(posedVertices(*fixture.rig).at(2).z(), 301.f);
    }

    TEST(GpuSkinning, PreservesEmptyMissingAndNonNormalizedInfluences)
    {
        RigFixture fixture;
        fixture.rig->setBoneInfo({ { "bone", osg::BoundingSpheref(osg::Vec3f(), 2.f), osg::Matrixf() },
            { "missing", osg::BoundingSpheref(osg::Vec3f(), 2.f), osg::Matrixf() } });
        fixture.rig->setInfluences({ {}, { { 0, .25f } }, { { 1, 1.f } } });
        fixture.rig->setTransform(osg::Matrixf::translate(2, 3, 4));
        ASSERT_TRUE(fixture.rig->setGpuSkinning(true));
        fixture.bone->setMatrix(osg::Matrix::translate(4, 0, 0));
        auto rendered = fixture.frame(1);
        const auto vertices = posedVertices(*fixture.rig);
        const auto& original = *static_cast<osg::Vec3Array*>(fixture.source->getVertexArray());
        EXPECT_EQ(vertices[0], original[0]);
        EXPECT_EQ(vertices[1], original[1] * .25f + osg::Vec3f(3, 3, 4));
        EXPECT_EQ(vertices[2], osg::Vec3f(2, 3, 4));
        EXPECT_EQ(posedVertices(*rendered), vertices);
        const auto* indices
            = static_cast<osg::Vec4Array*>(rendered->getVertexAttribArray(SceneUtil::SkinIndicesAttribute));
        EXPECT_EQ((*indices)[0].x(), -1.f);
        osg::Matrixf missing;
        ASSERT_TRUE(rendered->getStateSet()->getUniform("openmwRigPalette")->getElement(1, missing));
        EXPECT_EQ(missing, osg::Matrixf(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0));
    }

    TEST(GpuSkinning, FallsBackWithoutTruncatingInfluencesOrOverwritingAttributes)
    {
        RigFixture fixture;
        fixture.rig->setInfluences({ { { 0, .2f }, { 0, .2f }, { 0, .2f }, { 0, .2f }, { 0, .2f } }, {}, {} });
        EXPECT_FALSE(fixture.rig->setGpuSkinning(true));
        fixture.rig->setInfluences({ { { 0, 1.f } }, {}, {} });
        auto* custom = new osg::Vec4Array(3);
        fixture.source->setVertexAttribArray(SceneUtil::SkinWeightsAttribute, custom, osg::Array::BIND_PER_VERTEX);
        EXPECT_FALSE(fixture.rig->setGpuSkinning(true));
        EXPECT_EQ(fixture.source->getVertexAttribArray(SceneUtil::SkinWeightsAttribute), custom);
        fixture.source->setVertexAttribArray(SceneUtil::SkinWeightsAttribute, nullptr);
        fixture.rig->setBoneInfo(std::vector<SceneUtil::RigGeometry::BoneInfo>(65));
        EXPECT_FALSE(fixture.rig->setGpuSkinning(true));
    }

    TEST(GpuSkinning, KeepsClonePalettesAndSourceArraysIndependent)
    {
        RigFixture first;
        ASSERT_TRUE(first.rig->setGpuSkinning(true));
        RigFixture second;
        second.geode->removeDrawable(second.rig);
        second.rig = new SceneUtil::RigGeometry(*first.rig, osg::CopyOp::SHALLOW_COPY);
        second.geode->addDrawable(second.rig);
        ASSERT_TRUE(second.rig->getGpuSkinning());
        first.bone->setMatrix(osg::Matrix::translate(1, 0, 0));
        second.bone->setMatrix(osg::Matrix::translate(2, 0, 0));
        auto a = first.frame(1);
        auto b = second.frame(1);
        EXPECT_NE(a->getStateSet()->getUniform("openmwRigPalette"), b->getStateSet()->getUniform("openmwRigPalette"));
        EXPECT_NE(posedVertices(*a), posedVertices(*b));
        EXPECT_EQ(a->getVertexArray(), b->getVertexArray());
        EXPECT_EQ(first.source->getVertexAttribArray(SceneUtil::SkinWeightsAttribute), nullptr);
        EXPECT_EQ(first.source->getVertexAttribArray(SceneUtil::SkinIndicesAttribute), nullptr);
        EXPECT_EQ(first.source->getStateSet(), nullptr);
    }

    TEST(GpuSkinning, LazyCpuGeometryDoesNotMutateSharedSourceUserData)
    {
        RigFixture fixture;
        fixture.source->setUserValue("existing metadata", std::string("preserve"));
        const auto* original = fixture.source->getUserDataContainer();
        const auto count = original->getNumUserObjects();
        ASSERT_TRUE(fixture.rig->setGpuSkinning(true));
        auto rendered = fixture.frame(1);
        EXPECT_NE(rendered->getUserDataContainer(), original);
        posedVertices(*fixture.rig);
        posedVertices(*rendered);
        fixture.rig->setGpuSkinning(false);
        auto cpu = fixture.frame(2);
        EXPECT_NE(cpu->getUserDataContainer(), original);
        EXPECT_EQ(fixture.source->getUserDataContainer(), original);
        EXPECT_EQ(original->getNumUserObjects(), count);
        std::string value;
        EXPECT_TRUE(fixture.source->getUserValue("existing metadata", value));
        EXPECT_EQ(value, "preserve");
    }

    TEST(GpuSkinning, ReactivationDoesNotMutateSubmittedPoseWithSameFrameParity)
    {
        RigFixture fixture;
        ASSERT_TRUE(fixture.rig->setGpuSkinning(true));
        fixture.bone->setMatrix(osg::Matrix::translate(1, 0, 0));
        auto submitted = fixture.frame(1);
        const auto oldPose = posedVertices(*submitted);
        const auto oldPalette = submitted->getStateSet()->getUniform("openmwRigPalette");
        const auto modified = oldPalette->getModifiedCount();
        fixture.skeleton->setActive(SceneUtil::Skeleton::Inactive);
        EXPECT_EQ(fixture.frame(2), submitted);
        std::atomic_bool valid{ true };
        std::thread reader([&] {
            for (unsigned int i = 0; i < 2000; ++i)
                if (posedVertices(*submitted) != oldPose)
                    valid = false;
        });
        fixture.skeleton->setActive(SceneUtil::Skeleton::Active);
        fixture.bone->setMatrix(osg::Matrix::translate(3, 0, 0));
        auto next = fixture.frame(3);
        reader.join();
        EXPECT_TRUE(valid);
        EXPECT_NE(next, submitted);
        EXPECT_EQ(oldPalette->getModifiedCount(), modified);
        EXPECT_EQ(posedVertices(*submitted), oldPose);
        EXPECT_NE(posedVertices(*next), oldPose);
        EXPECT_EQ(fixture.frame(3), next); // second view/pass uses the same published pose
    }

    TEST(GpuSkinning, SourceReplacementAndGpuToggleKeepQueuedGeometryAlive)
    {
        RigFixture fixture;
        ASSERT_TRUE(fixture.rig->setGpuSkinning(true));
        fixture.bone->setMatrix(osg::Matrix::translate(1, 0, 0));
        auto old = fixture.frame(1);
        const auto oldPose = posedVertices(*old);
        osg::ref_ptr<osg::Geometry> replacement = new osg::Geometry(*fixture.source, osg::CopyOp::DEEP_COPY_ARRAYS);
        fixture.rig->setSourceGeometry(replacement);
        EXPECT_FALSE(fixture.rig->getGpuSkinning());
        EXPECT_EQ(posedVertices(*old), oldPose);
        ASSERT_TRUE(fixture.rig->setGpuSkinning(true));
        fixture.skeleton->setActive(SceneUtil::Skeleton::Inactive);
        auto next = fixture.frame(1);
        EXPECT_NE(next, old);
        EXPECT_EQ(posedVertices(*next), oldPose);
        fixture.rig->setGpuSkinning(false);
        EXPECT_EQ(posedVertices(*fixture.frame(1)), oldPose);
    }

    TEST(GpuSkinning, NonAffinePoseUsesCpuWithoutChangingSource)
    {
        RigFixture fixture;
        ASSERT_TRUE(fixture.rig->setGpuSkinning(true));
        osg::Matrix projective;
        projective(0, 3) = .5;
        fixture.bone->setMatrix(projective);
        auto rendered = fixture.frame(1);
        EXPECT_NE(rendered->getVertexArray(), fixture.source->getVertexArray());
        EXPECT_EQ(rendered->getVertexAttribArray(SceneUtil::SkinWeightsAttribute), nullptr);
        EXPECT_EQ(posedVertices(*rendered), posedVertices(*fixture.rig));
    }

    TEST(GpuSkinning, OpaqueShadowOptimizationPreservesPaletteThroughCachedAncestors)
    {
        RigFixture fixture;
        ASSERT_TRUE(fixture.rig->setGpuSkinning(true));
        auto rendered = fixture.frame(1);
        SceneUtil::ShadowsBin::CastingPrograms programs;
        for (auto& program : programs)
            program = new osg::Program;
        osg::ref_ptr<SceneUtil::ShadowsBin> bin = new SceneUtil::ShadowsBin(programs);
        osg::ref_ptr<osgUtil::StateGraph> root = new osgUtil::StateGraph;
        auto* owner = root->find_or_insert(rendered->getStateSet());
        std::unordered_set<osgUtil::StateGraph*> cache;
        for (int i = 0; i < 2; ++i)
        {
            osg::ref_ptr<osg::StateSet> childState = new osg::StateSet;
            auto* child = owner->find_or_insert(childState);
            osg::ref_ptr<osgUtil::RenderLeaf> leaf = new osgUtil::RenderLeaf(rendered, nullptr, nullptr);
            leaf->_parent = child;
            child->_leaves.push_back(leaf);
            auto* preserved = bin->cullStateGraph(child, root, cache, false);
            ASSERT_NE(preserved, nullptr);
            EXPECT_EQ(preserved->_parent, child);
            EXPECT_EQ(leaf->_parent, preserved);
            bool alphaTest = true;
            ASSERT_TRUE(preserved->getStateSet()->getUniform("alphaTestShadows")->get(alphaTest));
            EXPECT_FALSE(alphaTest);
            EXPECT_EQ(preserved->getStateSet()->getUniform("openmwRigEnabled"), nullptr);
            EXPECT_EQ(cache.count(owner), 0u);
        }
        osg::ref_ptr<osg::StateSet> staticState = new osg::StateSet;
        auto* ordinary = root->find_or_insert(staticState);
        EXPECT_EQ(bin->cullStateGraph(ordinary, root, cache, false), nullptr);
    }

    TEST(GpuSkinning, PreparationBenchmarkKeepsGpuVertexArraysImmutable)
    {
        constexpr unsigned int vertexCount = 30000;
        constexpr unsigned int frames = 120;
        auto measure = [](bool gpu) {
            RigFixture fixture;
            static_cast<osg::Vec3Array*>(fixture.source->getVertexArray())
                ->assign(vertexCount, osg::Vec3f(.1f, .2f, .3f));
            static_cast<osg::Vec3Array*>(fixture.source->getNormalArray())->assign(vertexCount, osg::Vec3f(0, 0, 1));
            static_cast<osg::Vec4Array*>(fixture.source->getTexCoordArray(7))
                ->assign(vertexCount, osg::Vec4f(1, 0, 0, -1));
            static_cast<osg::Vec4Array*>(fixture.source->getVertexAttribArray(SceneUtil::FallbackTangentAttribute))
                ->assign(vertexCount, osg::Vec4f(0, 1, 0, 1));
            fixture.rig->setSourceGeometry(fixture.source);
            fixture.rig->setInfluences(
                std::vector<SceneUtil::RigGeometry::BoneWeights>(vertexCount, { { 0, .5f }, { 0, .5f } }));
            EXPECT_EQ(fixture.rig->setGpuSkinning(gpu), gpu);
            for (unsigned int i = 1; i <= 10; ++i)
                fixture.frame(i);
            auto initial = fixture.frame(10);
            const auto modified = initial->getVertexArray()->getModifiedCount();
            const auto start = std::chrono::steady_clock::now();
            osg::ref_ptr<osg::Geometry> rendered;
            for (unsigned int i = 11; i < frames + 11; ++i)
            {
                fixture.bone->setMatrix(osg::Matrix::translate(i * .001, 0, 0));
                rendered = fixture.frame(i);
            }
            const auto elapsed = std::chrono::steady_clock::now() - start;
            if (gpu)
            {
                EXPECT_EQ(rendered->getVertexArray(), fixture.source->getVertexArray());
                EXPECT_EQ(rendered->getVertexArray()->getModifiedCount(), modified);
            }
            else
                EXPECT_GT(rendered->getVertexArray()->getModifiedCount(), modified);
            return std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() / frames;
        };
        // Report CPU preparation only. The test makes no assertion about time or in-game FPS.
        RecordProperty("vertices", vertexCount);
        RecordProperty("frames", frames);
        RecordProperty("cpu_preparation_ns_per_frame", std::to_string(measure(false)));
        RecordProperty("gpu_preparation_ns_per_frame", std::to_string(measure(true)));
    }
}
