#define SHADOWS @shadows_enabled

#if SHADOWS
#if __VERSION__ < 450
    @foreach shadow_texture_unit_index @shadow_texture_unit_list
        uniform mat4 shadowSpaceMatrix@shadow_texture_unit_index;
        osg_Varying(vec4, shadowSpaceCoords@shadow_texture_unit_index)

#if @perspectiveShadowMaps
        uniform mat4 validRegionMatrix@shadow_texture_unit_index;
        osg_Varying(vec4, shadowRegionCoords@shadow_texture_unit_index)
#endif
    @endforeach
#else
#include "lib/light/shadowparams.glsl"
    // One offset position; fragments apply each cascade matrix.
    osg_Varying(vec3, shadowOffsetPos)
    @foreach shadow_texture_unit_index @shadow_texture_unit_list

#if @perspectiveShadowMaps && !defined(SHADOW_REGION_FROM_VIEW)
#define validRegionMatrix@shadow_texture_unit_index validRegionMatrices[@shadow_texture_unit_index]
        osg_Varying(vec4, shadowRegionCoords@shadow_texture_unit_index)
#endif
    @endforeach
#endif

    // Enabling this may reduce peter panning. Probably unnecessary.
    const bool onlyNormalOffsetUV = false;
#endif // SHADOWS

void setupShadowCoords(vec4 viewPos, vec3 viewNormal)
{
#if SHADOWS
#if __VERSION__ >= 450
#if @perspectiveShadowMaps && !defined(SHADOW_REGION_FROM_VIEW)
    @foreach shadow_texture_unit_index @shadow_texture_unit_list
        shadowRegionCoords@shadow_texture_unit_index = validRegionMatrix@shadow_texture_unit_index * viewPos;
    @endforeach
#endif
#if @disableNormalOffsetShadows
    shadowOffsetPos = viewPos.xyz;
#else
    shadowOffsetPos = viewPos.xyz + viewNormal * @shadowNormalOffset;
#endif
    return;
#else
    vec4 shadowOffset;
    @foreach shadow_texture_unit_index @shadow_texture_unit_list
#if @perspectiveShadowMaps
        shadowRegionCoords@shadow_texture_unit_index = validRegionMatrix@shadow_texture_unit_index * viewPos;
#endif

#if @disableNormalOffsetShadows
        shadowSpaceCoords@shadow_texture_unit_index = shadowSpaceMatrix@shadow_texture_unit_index * viewPos;
#else
        shadowOffset = vec4(viewNormal * @shadowNormalOffset, 0.0);

        if (onlyNormalOffsetUV)
        {
            vec4 lightSpaceXY = viewPos + shadowOffset;
            lightSpaceXY = shadowSpaceMatrix@shadow_texture_unit_index * lightSpaceXY;

            shadowSpaceCoords@shadow_texture_unit_index.xy = lightSpaceXY.xy;
        }
        else
        {
            vec4 offsetViewPosition = viewPos + shadowOffset;
            shadowSpaceCoords@shadow_texture_unit_index = shadowSpaceMatrix@shadow_texture_unit_index * offsetViewPosition;
        }
#endif
    @endforeach
#endif
#endif // SHADOWS
}
