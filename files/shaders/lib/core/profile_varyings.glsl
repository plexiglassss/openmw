#ifndef OPENMW_PROFILE_VARYINGS_GLSL
#define OPENMW_PROFILE_VARYINGS_GLSL
// clockwork profile begin
// Names that never meet share a location.
// Names sharing a location share type and interpolation.
#define OSG_VARYING_normalToViewMatrix 0
// normalToViewMatrix takes three locations.
#define OSG_VARYING_alphaMapUV 0
#define OSG_VARYING_alphaPassthrough 0
#define OSG_VARYING_passFalloff 0
#define OSG_VARYING_position 0
#define OSG_VARYING_vertexNormal 0
#define OSG_VARYING_rippleMapUV 1
#define OSG_VARYING_worldPos 2
#define OSG_VARYING_gpuInstanceFlags 3, component = 0
#define OSG_VARYING_gpuMaterialId 3, component = 1
#define OSG_VARYING_gpuLightRangeData 3, component = 2
#define OSG_VARYING_gpuFade 3, component = 3
#define OSG_VARYING_passViewPos 4
#define OSG_VARYING_linearDepth 4, component = 3
#define OSG_VARYING_waterDepth 4, component = 3
#define OSG_VARYING_passNormal 5
#define OSG_VARYING_euclideanDepth 5, component = 3
#define OSG_VARYING_passFaceted 5, component = 3
#define OSG_VARYING_diffuseMapUV 6
#define OSG_VARYING_uv 6
#define OSG_VARYING_normalMapUV 6, component = 2
#define OSG_VARYING_terrainPair 7
#define OSG_VARYING_emissiveMapUV 7
#define OSG_VARYING_darkMapUV 7, component = 2
#define OSG_VARYING_uberCoord 7, component = 2
#define OSG_VARYING_detailMapUV 8
#define OSG_VARYING_decalMapUV 8, component = 2
#define OSG_VARYING_envMapUV 9
#define OSG_VARYING_bumpMapUV 9, component = 2
#define OSG_VARYING_specularMapUV 10
#define OSG_VARYING_glossMapUV 10, component = 2
#define OSG_VARYING_passColor 11
#define OSG_VARYING_passTangent 12
#define OSG_VARYING_passLighting 13
#define OSG_VARYING_passSpecular 14
#define OSG_VARYING_shadedLighting 15
#define OSG_VARYING_shadedSpecular 16
#define OSG_VARYING_passAmbient 17
#define OSG_VARYING_shadowSpaceCoords0 18
#define OSG_VARYING_shadowOffsetPos 18
#define OSG_VARYING_shadowSpaceCoords1 19
#define OSG_VARYING_shadowSpaceCoords2 20
#define OSG_VARYING_shadowRegionCoords0 21
#define OSG_VARYING_shadowRegionCoords1 22
#define OSG_VARYING_shadowRegionCoords2 23
// Weather drops and snow lighting never share variants.
#define OSG_VARYING_orthoDepthMapCoord 24
#define OSG_VARYING_shadedSnow 24
// Grass draws none of the snow terms.
#define OSG_VARYING_grassRise 24, component = 3
#define OSG_VARYING_passSnow 25
#define OSG_VARYING_snowAmbient 12
#define OSG_VARYING_fallbackNormalMapUV 26
#define OSG_VARYING_fallbackSpecularMapUV 26, component = 2
// clockwork profile end
#endif
