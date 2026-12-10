#include "waterutil.hpp"

#include <algorithm>
#include <cmath>

#include <osg/Depth>
#include <osg/Geometry>
#include <osg/StateSet>

#include <components/sceneutil/material.hpp>

#include "depth.hpp"

namespace SceneUtil
{
    // disable nonsense test against a worldsize bb what will always pass
    class WaterBoundCallback : public osg::Drawable::ComputeBoundingBoxCallback
    {
        osg::BoundingBox computeBound(const osg::Drawable&) const override { return osg::BoundingBox(); }
    };

    osg::ref_ptr<osg::Geometry> createWaterGeometry(float size, int segments, float textureRepeats)
    {
        osg::ref_ptr<osg::Vec3Array> verts(new osg::Vec3Array);
        osg::ref_ptr<osg::Vec2Array> texcoords(new osg::Vec2Array);

        // some drivers don't like huge triangles, so we do some subdivisons
        // a paged solution would be even better
        const float step = size / segments;
        const float texCoordStep = textureRepeats / segments;
        for (int x = 0; x < segments; ++x)
        {
            for (int y = 0; y < segments; ++y)
            {
                float x1 = -size / 2.f + x * step;
                float y1 = -size / 2.f + y * step;
                float x2 = x1 + step;
                float y2 = y1 + step;

                verts->push_back(osg::Vec3f(x1, y2, 0.f));
                verts->push_back(osg::Vec3f(x1, y1, 0.f));
                verts->push_back(osg::Vec3f(x2, y1, 0.f));
                verts->push_back(osg::Vec3f(x2, y2, 0.f));

                float u1 = x * texCoordStep;
                float v1 = textureRepeats - y * texCoordStep;
                float u2 = u1 + texCoordStep;
                float v2 = v1 - texCoordStep;

                texcoords->push_back(osg::Vec2f(u1, v2));
                texcoords->push_back(osg::Vec2f(u1, v1));
                texcoords->push_back(osg::Vec2f(u2, v1));
                texcoords->push_back(osg::Vec2f(u2, v2));
            }
        }

        osg::ref_ptr<osg::Geometry> waterGeom(new osg::Geometry);
        waterGeom->setVertexArray(verts);
        waterGeom->setTexCoordArray(0, texcoords);

        osg::ref_ptr<osg::Vec3Array> normal(new osg::Vec3Array);
        normal->push_back(osg::Vec3f(0, 0, 1));
        waterGeom->setNormalArray(normal, osg::Array::BIND_OVERALL);

        waterGeom->addPrimitiveSet(
            new osg::DrawArrays(osg::PrimitiveSet::QUADS, 0, static_cast<GLsizei>(verts->size())));
        waterGeom->setComputeBoundingBoxCallback(new WaterBoundCallback);
        waterGeom->setCullingActive(false);
        return waterGeom;
    }

    osg::ref_ptr<osg::Geometry> createDisplacedWaterGeometry(float radius, int quality)
    {
        quality = std::clamp(quality, 1, 3);
        const unsigned int sectors = 64u * static_cast<unsigned int>(quality);
        const float nearStep = 96.f / static_cast<float>(quality);

        osg::ref_ptr<osg::Vec3Array> vertices(new osg::Vec3Array);
        osg::ref_ptr<osg::DrawElementsUInt> indices(new osg::DrawElementsUInt(osg::PrimitiveSet::TRIANGLES));
        vertices->push_back(osg::Vec3f(0.f, 0.f, 0.f));

        // Shared ring vertices and seam; progressively coarser towards the horizon.
        float r = 0.f;
        unsigned int previous = 0;
        while (r < radius)
        {
            const float step = r < 8000.f ? std::max(nearStep, r * 0.025f) : r * 0.18f;
            r = std::min(radius, r + step);
            const unsigned int first = static_cast<unsigned int>(vertices->size());
            for (unsigned int i = 0; i < sectors; ++i)
            {
                const float angle = 6.283185307179586f * static_cast<float>(i) / static_cast<float>(sectors);
                vertices->push_back(osg::Vec3f(r * std::cos(angle), r * std::sin(angle), 0.f));
            }
            for (unsigned int i = 0; i < sectors; ++i)
            {
                const unsigned int next = (i + 1u) % sectors;
                if (previous == 0)
                {
                    indices->push_back(0);
                    indices->push_back(first + i);
                    indices->push_back(first + next);
                }
                else
                {
                    indices->push_back(previous + i);
                    indices->push_back(first + i);
                    indices->push_back(first + next);
                    indices->push_back(previous + i);
                    indices->push_back(first + next);
                    indices->push_back(previous + next);
                }
            }
            previous = first;
        }

        osg::ref_ptr<osg::Geometry> geometry(new osg::Geometry);
        geometry->setVertexArray(vertices);
        osg::ref_ptr<osg::Vec3Array> normal(new osg::Vec3Array);
        normal->push_back(osg::Vec3f(0.f, 0.f, 1.f));
        geometry->setNormalArray(normal, osg::Array::BIND_OVERALL);
        geometry->addPrimitiveSet(indices);
        geometry->setUseDisplayList(false);
        geometry->setUseVertexBufferObjects(true);
        geometry->setComputeBoundingBoxCallback(new WaterBoundCallback);
        geometry->setCullingActive(false);
        return geometry;
    }

    osg::ref_ptr<osg::StateSet> createSimpleWaterStateSet(float alpha, int renderBin)
    {
        osg::ref_ptr<osg::StateSet> stateset(new osg::StateSet);

        osg::ref_ptr<SceneUtil::Material> material(new SceneUtil::Material);
        material->setEmission(osg::Vec4f(0.f, 0.f, 0.f, 1.f));
        material->setDiffuse(osg::Vec4f(1.f, 1.f, 1.f, alpha));
        material->setAmbient(osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        material->setVertexColorMode(SceneUtil::VertexColorModes::None);
        stateset->setAttributeAndModes(material, osg::StateAttribute::ON);

        stateset->setMode(GL_BLEND, osg::StateAttribute::ON);
        stateset->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);

        // LESS keeps water clamped to the far plane from drawing over the sky.
        osg::ref_ptr<osg::Depth> depth = new SceneUtil::AutoDepth(osg::Depth::LESS);
        depth->setWriteMask(false);
        stateset->setAttributeAndModes(depth, osg::StateAttribute::ON);

        stateset->addUniform(new osg::Uniform("waterSurface", true));
        stateset->setRenderBinDetails(renderBin, "DepthSortedBin");

        return stateset;
    }
}
