#ifndef OPENMW_COMPONENTS_VULKAN_BINDINGS_H
#define OPENMW_COMPONENTS_VULKAN_BINDINGS_H

#include <cstdint>

/// Sets: frame, images, pass, pyramid levels.
namespace Vulkan::Bindings
{
    /// The blocks of profile.glsl and scene.glsl.
    inline constexpr std::uint32_t sView = 0;
    inline constexpr std::uint32_t sScene = 1;

    /// Compute buffers under their shader names.
    inline constexpr std::uint32_t sInstances = 8;
    inline constexpr std::uint32_t sBatches = 9;
    inline constexpr std::uint32_t sPlacements = 10;
    inline constexpr std::uint32_t sCounts = 11;
    inline constexpr std::uint32_t sVisible = 12;
    inline constexpr std::uint32_t sCommands = 13;
    inline constexpr std::uint32_t sMaterials = 14;
    inline constexpr std::uint32_t sViews = 15;
    inline constexpr std::uint32_t sOcclusion = 16;
    inline constexpr std::uint32_t sSkinSource = 17;
    inline constexpr std::uint32_t sOrdered = 18;
    inline constexpr std::uint32_t sSkinGroups = 19;
    inline constexpr std::uint32_t sTasks = 20;
    inline constexpr std::uint32_t sSkinMatrices = 21;
    inline constexpr std::uint32_t sSkinRanges = 22;
    inline constexpr std::uint32_t sSkinInfluences = 23;

    /// The slots of lib/light/localshadows.glsl.
    inline constexpr std::uint32_t sLocalSlots = 24;

    /// Clustered section of lib/light/bindings.glsl.
    inline constexpr std::uint32_t sClusters = 25;
    inline constexpr std::uint32_t sPointLights = 26;
    inline constexpr std::uint32_t sLightGrid = 27;
    inline constexpr std::uint32_t sLightIndices = 28;
    inline constexpr std::uint32_t sLightCounter = 29;

    inline constexpr std::uint32_t sFirstStorage = sInstances;
    inline constexpr std::uint32_t sLastStorage = sLightCounter;

    /// Stored slot depth, without the compare.
    inline constexpr std::uint32_t sLocalDepth = 30;

    /// Slot planes, then cluster masks.
    inline constexpr std::uint32_t sSlotGrid = 31;

    /// Actor capsules, then cluster masks.
    inline constexpr std::uint32_t sCapsuleGrid = 36;

    /// Stored cascade depth, without the compare.
    inline constexpr std::uint32_t sCascadeDepth = 37;
    /// The nearest world surface behind each cascade's casters.
    inline constexpr std::uint32_t sCascadeBlockers = 49;

    /// Distant terrain horizon angles, then each cell's fade.
    inline constexpr std::uint32_t sHorizonAngles = 38;
    inline constexpr std::uint32_t sHorizonFades = 39;
    /// Caster distances and ground heights for lifted receivers.
    inline constexpr std::uint32_t sHorizonReaches = 40;
    inline constexpr std::uint32_t sHorizonGround = 41;

    /// The far sun map, then the one it replaces.
    inline constexpr std::uint32_t sFarShadow = 42;
    inline constexpr std::uint32_t sFarMaps = 2;

    /// Local light the fog scatters, summed.
    inline constexpr std::uint32_t sFogLightVolume = 43;

    /// Tiling noise the fog's wisps read.
    inline constexpr std::uint32_t sFogNoise = 44;

    /// The sky's cloud cover, one layer a channel.
    inline constexpr std::uint32_t sCloudCover = 45;

    /// Each cluster's drawn box and the lights reaching it.
    inline constexpr std::uint32_t sClusterBounds = 46;
    /// The tiles the light cull queues for that box.
    inline constexpr std::uint32_t sBoundWork = 47;

    /// Capsules one frame occludes with.
    inline constexpr std::uint32_t sAmbientCapsules = 48;

    /// The block of lib/light/shadowparams.glsl.
    inline constexpr std::uint32_t sShadow = 33;

    /// Stored world shadow cube depth.
    inline constexpr std::uint32_t sWorldAtlas = 32;
    /// The same, finer, for moving lights.
    inline constexpr std::uint32_t sWorldFine = 50;
    /// Each cube's room reach, coarse then fine.
    inline constexpr std::uint32_t sWorldRoom = 51;
    inline constexpr std::uint32_t sWorldFineRoom = 52;
    /// Point light bounce, half resolution.
    inline constexpr std::uint32_t sBounce = 53;
    /// The voxels the cubes see: occupancy, then reflected light.
    inline constexpr std::uint32_t sVoxelOccupancy = 54;
    inline constexpr std::uint32_t sVoxelLight = 55;
    /// World shadow shares the opaque surfaces read.
    inline constexpr std::uint32_t sWorldSoft = 56;
    /// Sun and sky shares layered surfaces read.
    inline constexpr std::uint32_t sLayerLight = 57;
    /// Actor slot shares prepassed opaque surfaces read.
    inline constexpr std::uint32_t sSlotShares = 58;
    inline constexpr std::uint32_t sSlotExtra = 59;
    /// Surface colours casters leave for the voxel bounce.
    inline constexpr std::uint32_t sGiAlbedo = 60;
    /// Coarse shadow tiles retain their depth range.
    inline constexpr std::uint32_t sWorldBounds = 61;
    /// Actor receiver rectangles and their packed indirect light.
    inline constexpr std::uint32_t sActorBounce = 62;
    /// The frame's world points the bounce traces once.
    inline constexpr std::uint32_t sBouncePoints = 63;

    /// The slot atlas and its light masks.
    inline constexpr std::uint32_t sLocalAtlas = 34;
    inline constexpr std::uint32_t sLightMasks = 35;

    /// The pass inputs of lib/core/passinputs.glsl.
    inline constexpr std::uint32_t sPassSky = 0;
    inline constexpr std::uint32_t sPassOpaqueDepth = 1;
    inline constexpr std::uint32_t sPassOpaqueColor = 2;
    inline constexpr std::uint32_t sPassLastShader = 3;
    inline constexpr std::uint32_t sPassReflection = 4;
    inline constexpr std::uint32_t sPassOrthoDepth = 5;
    inline constexpr std::uint32_t sMapDiffuse = 6;
    inline constexpr std::uint32_t sMapDark = 7;
    inline constexpr std::uint32_t sMapDetail = 8;
    inline constexpr std::uint32_t sMapDecal = 9;
    inline constexpr std::uint32_t sMapEmissive = 10;
    inline constexpr std::uint32_t sMapNormal = 11;
    inline constexpr std::uint32_t sMapEnv = 12;
    inline constexpr std::uint32_t sMapSpecular = 13;
    inline constexpr std::uint32_t sMapBump = 14;
    inline constexpr std::uint32_t sMapGloss = 15;
    inline constexpr std::uint32_t sMapBlend = 16;
    inline constexpr std::uint32_t sPassDepthPyramid = 17;

    inline constexpr std::uint32_t sLastPassInput = sPassDepthPyramid;

    /// Set 3: every pyramid level.
    inline constexpr std::uint32_t sHizLevels = 8;

    /// Levels one downsample dispatch reduces.
    inline constexpr std::uint32_t sHizStep = 2;

    /// Set 3: the occlusion targets.
    inline constexpr std::uint32_t sAmbientRaw = 2;
    inline constexpr std::uint32_t sAmbientBlur = 3;

    /// Set 3: the fog volume, filled then summed.
    inline constexpr std::uint32_t sFogScatter = 4;
    inline constexpr std::uint32_t sFogVolume = 5;
    /// Set 3: local light per cell, summed in place.
    inline constexpr std::uint32_t sFogLight = 6;
    /// Set 3: that light spread across the view, coarser.
    inline constexpr std::uint32_t sFogSpread = 7;
    /// Set 3: the room reach the cube pass writes.
    inline constexpr std::uint32_t sWorldRoomWrite = 8;
    inline constexpr std::uint32_t sWorldFineRoomWrite = 9;
    /// Set 3: the bounce the bounce pass writes.
    inline constexpr std::uint32_t sBounceWrite = 10;
    /// Set 3: world shadow shares, then their blur.
    inline constexpr std::uint32_t sWorldSoftWrite = 11;
    inline constexpr std::uint32_t sWorldSoftBlurWrite = 12;
    /// Set 3: traced bounce and its surfaces, before the blur.
    inline constexpr std::uint32_t sBounceRays = 13;
    /// Set 3: the blur's other image, levels alternating.
    inline constexpr std::uint32_t sBounceSwap = 14;
    /// Set 3: the layered surfaces' light volume.
    inline constexpr std::uint32_t sLayerLightWrite = 15;
    /// Set 3: actor slot shares per light, then extended reach.
    inline constexpr std::uint32_t sSlotSharesWrite = 16;
    inline constexpr std::uint32_t sSlotExtraWrite = 17;
    inline constexpr std::uint32_t sWorldBoundsWrite = 18;

    /// Set 3: levels sampled, then levels written.
    inline constexpr std::uint32_t sHizRead = 0;
    inline constexpr std::uint32_t sHizWrite = 1;

    /// The uniform blocks of the shared modules.
    inline constexpr std::uint32_t sBlockMaterial = 18;
    inline constexpr std::uint32_t sBlockLights = 19;
    inline constexpr std::uint32_t sBlockSun = 20;
    inline constexpr std::uint32_t sBlockCluster = 21;
    inline constexpr std::uint32_t sBlockFog = 22;

    /// One block per template stage.
    inline constexpr std::uint32_t sBlockVertex = 23;
    inline constexpr std::uint32_t sBlockFragment = 24;
    inline constexpr std::uint32_t sBlockParticle = 25;

    inline constexpr std::uint32_t sFirstBlock = sBlockMaterial;
    inline constexpr std::uint32_t sLastBlock = sBlockParticle;

    /// One shadow map sampler per cascade.
    inline constexpr std::uint32_t sFirstShadowMap = 26;
    inline constexpr std::uint32_t sLastShadowMap = 28;

    /// Screen occlusion of the ambient term.
    inline constexpr std::uint32_t sPassAmbient = 29;

    /// The summed fog volume.
    inline constexpr std::uint32_t sPassFog = 30;

    /// The water's ripple map; fills the push descriptor limit.
    inline constexpr std::uint32_t sPassRipple = 31;

    inline constexpr std::uint32_t sLastPassSlot = sPassRipple;

    /// Cascades the vertex output budget allows.
    inline constexpr std::uint32_t sShadowCascades = 3;

    /// Local actor shadow slots the atlas holds.
    inline constexpr std::uint32_t sShadowSlots = 18;

    /// Lights that may hold a cube.
    inline constexpr std::uint32_t sWorldRecords = 63;

    // Receivers decode slot bits and a record from a float.
    static_assert(sShadowSlots + 6 <= 24, "slot masks must stay exact in float");
    static_assert(sWorldRecords <= 63, "records must fit the 0x3f mask");

    /// Words one world shadow record holds.
    inline constexpr std::uint32_t sWorldWords = 9;

    /// Faces of one world shadow cube.
    inline constexpr std::uint32_t sWorldFaces = 6;

    /// Coarse atlas layers at most: every record, a step.
    inline constexpr std::uint32_t sWorldCoarseLayers = (sWorldRecords + 1) * sWorldFaces;

    /// Casters first, blockers second.
    inline constexpr std::uint32_t sShadowPasses = 2;

    /// Atlas cells across a row.
    inline constexpr std::uint32_t sShadowColumns = 4;

    /// The material image array of material_fragment_bindless.glsl.
    inline constexpr std::uint32_t sImageArray = 0;
}

#endif
