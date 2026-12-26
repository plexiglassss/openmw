#ifndef OPENMW_COMPONENTS_SCENEUTIL_MOCUNAVAILABLE_H
#define OPENMW_COMPONENTS_SCENEUTIL_MOCUNAVAILABLE_H

// Stand-in for Intel Masked Occlusion Culling in builds without it (OPENMW_USE_MOC off, which is the default on
// processors other than x86-64). It declares only what occlusionculling.cpp uses, and Create() always fails, so
// OcclusionCuller::isActive() is false and the renderer runs without occlusion culling. None of the other members
// is ever reached; they exist so the culler compiles unchanged.
//
// To support another processor, build the real library there instead (see FORK-NOTES.md) and turn OPENMW_USE_MOC on.

class MaskedOcclusionCulling
{
public:
    enum Implementation
    {
        SSE2,
    };
    enum BackfaceWinding
    {
        BACKFACE_NONE,
    };
    enum CullingResult
    {
        VISIBLE,
        OCCLUDED,
        VIEW_CULLED,
    };
    enum ClipPlanes
    {
        CLIP_PLANE_ALL,
    };
    struct VertexLayout
    {
        VertexLayout(int, int, int) {}
    };

    static MaskedOcclusionCulling* Create() { return nullptr; }
    static MaskedOcclusionCulling* Create(Implementation) { return nullptr; }
    static void Destroy(MaskedOcclusionCulling*) {}

    void SetResolution(unsigned int, unsigned int) {}
    void GetResolution(unsigned int& width, unsigned int& height) const { width = height = 0; }
    void SetNearClipPlane(float) {}
    float GetNearClipPlane() const { return 0.f; }
    void ClearBuffer() {}
    void MergeBuffer(MaskedOcclusionCulling*) {}
    CullingResult RenderTriangles(
        const float*, const unsigned int*, int, const float*, BackfaceWinding, ClipPlanes, const VertexLayout&)
    {
        return VIEW_CULLED;
    }
    CullingResult TestRect(float, float, float, float, float) const { return VISIBLE; }
    void ComputePixelDepthBuffer(float*, bool) {}
    Implementation GetImplementation() const { return SSE2; }
};

#endif
