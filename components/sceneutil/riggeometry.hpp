#ifndef OPENMW_COMPONENTS_NIFOSG_RIGGEOMETRY_H
#define OPENMW_COMPONENTS_NIFOSG_RIGGEOMETRY_H

#include <osg/Geometry>
#include <osg/Matrixf>
#include <osg/Uniform>

#include <memory>
#include <mutex>
#include <cstdint>
#include <string_view>

namespace SceneUtil
{
    class Skeleton;
    class Bone;

    // TODO: This class has a lot of issues.
    // - We require too many workarounds to ensure safety.
    // - mSourceGeometry should be const, but can not be const because of a use case in shadervisitor.cpp.
    // - We create useless mGeometry clones in template RigGeometries.
    // - We do not support compileGLObjects.
    // - We duplicate some code in MorphGeometry.

    /// @brief Mesh skinning implementation.
    /// @note A RigGeometry may be attached directly to a Skeleton, or somewhere below a Skeleton.
    /// Note though that the RigGeometry ignores any transforms below the Skeleton, so the attachment point is not that
    /// important.
    /// @note The internal Geometry used for rendering is double buffered, this allows updates to be done in a thread
    /// safe way while not compromising rendering performance. This is crucial when using osg's default threading model
    /// of DrawThreadPerContext.
    class RigGeometry : public osg::Drawable
    {
    public:
        RigGeometry();
        RigGeometry(const RigGeometry& copy, const osg::CopyOp& copyop);

        META_Object(SceneUtil, RigGeometry)

        // Currently empty as this is difficult to implement. Technically we would need to compile both internal
        // geometries in separate frames but this method is only called once. Alternatively we could compile just the
        // static parts of the model.
        void compileGLObjects(osg::RenderInfo& renderInfo) const override {}

        struct BoneInfo
        {
            std::string mName;
            osg::BoundingSpheref mBoundSphere;
            osg::Matrixf mInvBindMatrix;
        };

        using BoneWeight = std::pair<size_t, float>;
        using BoneWeights = std::vector<BoneWeight>;

        void setBoneInfo(std::vector<BoneInfo>&& bones);
        // Convert influences in bone and weight list per vertex format
        void setInfluences(const std::vector<BoneWeights>& influences);

        /// Initialize this geometry from the source geometry.
        /// @note The source geometry will not be modified.
        void setSourceGeometry(osg::ref_ptr<osg::Geometry> sourceGeom);

        void setTransform(osg::Matrixf&& transform);

        void setRootBone(std::string_view name);

        osg::ref_ptr<osg::Geometry> getSourceGeometry() const;

        // Called after shader selection/geometry adjustment. Unsupported source layouts retain CPU skinning.
        bool setGpuSkinning(bool enabled);
        bool getGpuSkinning() const { return mGpuGeometry[0].valid(); }

        void accept(osg::NodeVisitor& nv) override;
        bool supports(const osg::PrimitiveFunctor&) const override { return true; }
        void accept(osg::PrimitiveFunctor&) const override;

        struct CopyBoundingBoxCallback : osg::Drawable::ComputeBoundingBoxCallback
        {
            osg::BoundingBox boundingBox;

            osg::BoundingBox computeBound(const osg::Drawable&) const override { return boundingBox; }
        };

        struct CopyBoundingSphereCallback : osg::Node::ComputeBoundingSphereCallback
        {
            osg::BoundingSphere boundingSphere;

            osg::BoundingSphere computeBound(const osg::Node&) const override { return boundingSphere; }
        };

    private:
        class GpuDrawCallback;
        class GpuGeometry;
        void disableGpuSkinning();
        void cull(osg::NodeVisitor* nv);
        void updateBounds(osg::NodeVisitor* nv);
        void skinCpu(osg::Geometry& geometry) const;
        osg::Geometry* getCpuGeometry() const;

        // Picking can lazily fill the same buffer as culling. Serialize pose publication,
        // CPU buffer creation and consumption per rig, never across the scene traversal.
        mutable std::mutex mPoseMutex;
        mutable osg::ref_ptr<osg::Geometry> mGeometry[2];
        osg::ref_ptr<osg::Geometry> createCpuGeometry() const;
        osg::ref_ptr<osg::Geometry> mGpuGeometry[2];
        osg::ref_ptr<osg::Uniform> mPaletteUniform[2];
        osg::ref_ptr<osg::Uniform> mTransformUniform[2];
        osg::Geometry* getGeometry() const;
        unsigned int mCurrentBuffer = 0;

        osg::ref_ptr<osg::Geometry> mSourceGeometry;
        Skeleton* mSkeleton{ nullptr };

        osg::ref_ptr<osg::RefMatrix> mSkinToSkelMatrix;

        using VertexList = std::vector<unsigned short>;
        struct InfluenceData
        {
            std::vector<BoneInfo> mBones;
            std::vector<std::pair<BoneWeights, VertexList>> mInfluences;
            osg::Matrixf mTransform;
            std::string mRootBone;
        };
        std::shared_ptr<InfluenceData> mData;
        std::vector<Bone*> mNodes;

        // Frozen at cull time. Picking must use the rendered pose, not newly updated skeleton matrices.
        std::vector<osg::Matrixf> mPoseMatrices;
        std::vector<bool> mPoseBonePresent;
        osg::Matrixf mPoseTransform;
        std::uint64_t mPoseGeneration = 0;
        mutable std::uint64_t mCpuGeneration[2] = { 0, 0 };
        bool mGpuPose = false;
        bool mNeedsPoseUpdate = false;

        unsigned int mLastFrameNumber{ 0 };
        bool mBoundsFirstFrame{ true };

        bool initFromParentSkeleton(osg::NodeVisitor* nv);

        void updateSkinToSkelMatrix(const osg::NodePath& nodePath);
    };

}

#endif
