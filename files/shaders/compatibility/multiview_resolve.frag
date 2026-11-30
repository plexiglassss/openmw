#version @glslVersion
#extension GL_EXT_texture_array : require
#include "lib/core/profile_fragment.glsl"

osg_Varying(vec2, uv)
osg_Sampler2DArray(lastShader, @lastShaderUnit)

void main()
{
    int view = 0;
    vec3 uvz = vec3(uv.x * 2., uv.y, 0);
    if(uvz.x > 1.)
    {
        uvz.x -= 1.;
        uvz.z = 1;
    }

    osg_FragColor = texture2DArray(lastShader, uvz);
}
