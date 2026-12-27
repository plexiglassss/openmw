#ifndef OPENMW_COMPONENTS_SCENEUTIL_OCCLUSIONPLANES_H
#define OPENMW_COMPONENTS_SCENEUTIL_OCCLUSIONPLANES_H

#include <osg/Object>
#include <osg/Vec3d>
#include <osg/Vec3f>

#include <array>
#include <cstddef>
#include <string>
#include <vector>

namespace osg
{
    class Node;
}

namespace Nif
{
    struct NIFFile;
}

namespace SceneUtil
{
    struct OcclusionPlane
    {
        // A pair retains the shared edge (1, 2) and uses triangles (0, 1, 2) and (2, 1, 3).
        std::array<osg::Vec3f, 4> mVertices;
        bool mHasSecondTriangle = false;
        bool mTwoSided = false;
    };

    struct OcclusionMeshTriangle
    {
        std::array<osg::Vec3f, 3> mVertices;
        bool mTwoSided = false;
    };

    class OcclusionPlaneSet : public osg::Object
    {
    public:
        static inline const std::string Name = "occlusion planes";
        static constexpr std::size_t MaxPlanes = 16;
        static constexpr std::size_t MaxSupplementalTriangles = 24;

        OcclusionPlaneSet() { setName(Name); }
        OcclusionPlaneSet(const OcclusionPlaneSet& other, const osg::CopyOp& copyOp)
            : osg::Object(other, copyOp)
            , mFileHash(other.mFileHash)
            , mPlanes(other.mPlanes)
            , mSupplementalTriangles(other.mSupplementalTriangles)
            , mDirectionalArea(other.mDirectionalArea)
        {
        }
        META_Object(SceneUtil, OcclusionPlaneSet)

        bool matches(const osg::Node& node) const;
        void computeDirectionalArea();
        double directionalArea(const osg::Vec3d& towardEye) const;
        std::string mFileHash;
        std::vector<OcclusionPlane> mPlanes;
        std::vector<OcclusionMeshTriangle> mSupplementalTriangles;

    private:
        // Positive then negative along each mesh-local axis. Used only to rank sources.
        std::array<float, 6> mDirectionalArea{};
    };

    /// Select conservative patches from supported, opaque and static Morrowind NIF geometry.
    std::vector<OcclusionPlane> extractOcclusionPlanes(
        const Nif::NIFFile& file, std::vector<OcclusionMeshTriangle>* supplementalTriangles = nullptr);
}

#endif
