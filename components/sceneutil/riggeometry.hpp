#ifndef OPENMW_COMPONENTS_NIFOSG_RIGGEOMETRY_H
#define OPENMW_COMPONENTS_NIFOSG_RIGGEOMETRY_H

#include <osg/Geometry>
#include <osg/Matrixf>
#include <osg/Uniform>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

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

        struct SkinRange
        {
            std::uint32_t mFirst;
            std::uint32_t mCount;
        };

        struct SkinWeight
        {
            std::uint32_t mBone;
            float mWeight;
        };

        void setBoneInfo(std::vector<BoneInfo>&& bones);
        void setInfluences(const std::vector<BoneWeights>& influences);

        /// Initialize this geometry from the source geometry.
        /// @note The source geometry will not be modified.
        void setSourceGeometry(osg::ref_ptr<osg::Geometry> sourceGeom);

        void setTransform(osg::Matrixf&& transform);

        void setRootBone(std::string_view name);

        osg::ref_ptr<osg::Geometry> getSourceGeometry() const;
        osg::Geometry* getGpuGeometry() const;
        /// Skeleton-space palette; the update pass writes its inputs.
        bool getLatestPalette(unsigned int& frame, std::vector<osg::Matrixf>& out, osg::Matrixf* local = nullptr) const;
        /// Palettes and these bounds use skeleton space.
        bool getLatestBound(unsigned int& frame, osg::BoundingBox& out) const;
        /// The palette's first entry; generation steps on change.
        bool getSkinTransform(unsigned int& frame, osg::Matrixf& out, unsigned int& generation) const;
        const std::vector<std::uint32_t>& getSkinGroups() const;
        std::size_t getSkinData(std::vector<SkinRange>& ranges, std::vector<SkinWeight>& weights) const;
        const std::vector<BoneInfo>& getBoneInfo() const;
        /// Zero until the skeleton resolves the bones.
        std::size_t getBoneCount() const { return mNodes.size(); }
        /// Null where the skeleton lacks the bone.
        const osg::Node* getBoneNode(std::size_t index) const;
        /// The bone's flat skeleton index, or ~0u.
        unsigned int getBoneIndex(std::size_t index) const;
        const Skeleton* getSkeleton() const { return mSkeleton; }
        /// Enables Clockwork palette extraction without changing the OpenGL draw path.
        void setGpuSceneSkinning(bool enabled) { mGpuSceneSkinning.store(enabled, std::memory_order_relaxed); }
        void setCpuSkinning(bool enabled);
        void setOuterCull(osg::DrawableCullCallback* callback) { mOuterCull = callback; }
        osg::DrawableCullCallback* getOuterCull() { return mOuterCull; }

        // Called after shader selection/geometry adjustment. Unsupported source layouts retain CPU skinning.
        bool setGpuSkinning(bool enabled);
        bool getGpuSkinning() const { return mGpuGeometry[0].valid(); }

        void accept(osg::NodeVisitor& nv) override;
        bool supports(const osg::PrimitiveFunctor&) const override { return true; }
        void accept(osg::PrimitiveFunctor&) const override;
        osg::BoundingBox computeBoundingBox() const override;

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
        void cull(osg::NodeVisitor* nv);
        void updateBounds(osg::NodeVisitor* nv);
        void skinCpu(osg::Geometry& geometry) const;
        osg::Geometry* getCpuGeometry() const;

        mutable osg::ref_ptr<osg::Geometry> mGeometry[2];
        osg::ref_ptr<osg::Geometry> createCpuGeometry() const;
        osg::ref_ptr<osg::Geometry> mGpuGeometry[2];
        osg::ref_ptr<osg::Uniform> mPaletteUniform[2];
        osg::ref_ptr<osg::Uniform> mTransformUniform[2];
        osg::Geometry* getGeometry() const;
        unsigned int mCurrentBuffer = 0;
        mutable osg::ref_ptr<osg::Geometry> mGpuSceneGeometry;
        osg::ref_ptr<osg::Geometry> makeGpuSceneGeometry() const;
        bool acceptQuery(osg::PrimitiveFunctor& func) const;
        bool queryPalette(unsigned int& frame, std::vector<osg::Matrixf>& palette, osg::Matrixf& local) const;
        bool poseQuery(unsigned int frame, const std::vector<osg::Matrixf>& palette, const osg::Matrixf& local) const;
        bool poseBound(osg::BoundingBox& box) const;
        void sortDrawnVertices() const;
        osg::ref_ptr<osg::DrawableCullCallback> mOuterCull;

        osg::ref_ptr<osg::Geometry> mSourceGeometry;
        osg::ref_ptr<const osg::Vec4Array> mSourceTangents;
        osg::ref_ptr<const osg::Vec4Array> mSourceFallbackTangents;
        Skeleton* mSkeleton{ nullptr };

        osg::ref_ptr<osg::RefMatrix> mSkinToSkelMatrix;
        std::vector<osg::Matrixf> mCpuMatrices;
        struct GpuSkinFrame
        {
            unsigned int mFrame{ 0 };
            /// Skin transform in skeleton space.
            osg::Matrixf mTransform;
            /// Skin transform in the geometry frame.
            osg::Matrixf mLocalTransform;
            osg::BoundingBox mBounds;
            unsigned int mGeneration{ 0 };
            bool mValid{ false };
        };
        GpuSkinFrame mGpuFrame;
        std::atomic<bool> mGpuSceneSkinning{ false };
        bool mCpuSkinning{ true };
        mutable std::mutex mQueryMutex;
        mutable osg::ref_ptr<osg::Geometry> mQueryGeometry;
        mutable unsigned int mQueryFrame{ 0 };
        mutable bool mQueryValid{ false };
        mutable osg::BoundingBox mQueryBox;
        mutable unsigned int mQueryBoxFrame{ 0 };
        mutable bool mQueryBoxValid{ false };
        mutable std::vector<std::vector<unsigned short>> mDrawnGroups;
        mutable osg::BoundingBox mStillBox;
        mutable bool mDrawnKnown{ false };
        mutable bool mDrawnValid{ false };

        using VertexList = std::vector<unsigned short>;
        struct InfluenceData
        {
            std::vector<BoneInfo> mBones;
            std::vector<std::pair<BoneWeights, VertexList>> mInfluences;
            std::vector<std::uint32_t> mGroups;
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
        void buildSkinMatrices(std::vector<osg::Matrixf>& out) const;
        void buildSkinPalette(std::vector<osg::Matrixf>& out, const osg::Matrixf& transform) const;

        osg::Matrixf updateSkinToSkelMatrix(const osg::NodePath& nodePath);
    };

}

#endif
