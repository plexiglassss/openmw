#if @useGPUShader4
    #extension GL_EXT_gpu_shader4: require
#endif

#if @lightingMethodClustered
    #include "lib/light/bindings.glsl"
#else
    #include "lib/light/bindings-legacy.glsl"
#endif

#include "lib/light/util.glsl"

uniform float near;
uniform vec2 screenRes;
uniform vec3 gridSize;

void directionalLighting(vec3 viewDir, vec3 viewNormal, float shininess, bool needsSpecular,
    out vec3 diffuseLight, out vec3 ambientLight, out vec3 specularLight)
{
    diffuseLight = vec3(0.0);
    ambientLight = vec3(0.0);
    specularLight = vec3(0.0);

    // Copied member by member: Intel's Gen8 Windows GL driver reads a uniform struct copied whole as zeros.
    calcDirectionalLighting(DirectionalLight(sun.position, sun.diffuse, sun.ambient, sun.specular), viewDir, viewNormal,
        shininess, needsSpecular, diffuseLight, ambientLight, specularLight);
}

#if !@lightingMethodClustered
PointLight readVertexPointLight(int i)
{
    return PointLight(
        vec4(lcalcPosition(i), 1.0),
        vec4(lcalcDiffuse(i), 0.0),
        vec4(lcalcAmbient(i), 0.0),
        lcalcSpecular(i),
        lcalcConstantAttenuation(i),
        lcalcLinearAttenuation(i),
        lcalcQuadraticAttenuation(i),
        lcalcRadius(i)
    );
}
#endif

void pointLighting(vec2 screenCoord, vec3 viewDir, vec3 viewPos, vec3 viewNormal, float shininess, bool needsSpecular,
    out vec3 diffuseLight, out vec3 ambientLight, out vec3 specularLight)
{
    diffuseLight = vec3(0.0);
    ambientLight = vec3(0.0);
    specularLight = vec3(0.0);

#if @simpleLighting || (@particle && !@particlePointLighting)
    return;
#endif

#if @lightingMethodClustered
    LightGrid grid = lightGrid[getClusterTileIndex(screenRes, gridSize, near, screenCoord, viewPos.z)];
    for (uint i = 0u; i < grid.count; ++i) {
        PointLight light = pointLight[lightIndexList[grid.offset + i]];
#else
    // Use fixed uniform offsets for the most common light slots. Keep the
    // same accumulation order, falloff and specular path for every light.
    if (PointLightCount <= 0)
        return;
    calcPointLighting(readVertexPointLight(0), viewDir, viewPos, viewNormal, shininess, needsSpecular,
        diffuseLight, ambientLight, specularLight);
#if @maxLights > 1
    if (PointLightCount <= 1)
        return;
    calcPointLighting(readVertexPointLight(1), viewDir, viewPos, viewNormal, shininess, needsSpecular,
        diffuseLight, ambientLight, specularLight);
#endif
#if @maxLights > 2
    if (PointLightCount <= 2)
        return;
    calcPointLighting(readVertexPointLight(2), viewDir, viewPos, viewNormal, shininess, needsSpecular,
        diffuseLight, ambientLight, specularLight);
#endif
    for (int i = 3; i < PointLightCount; ++i) {
        PointLight light = readVertexPointLight(i);
#endif

        calcPointLighting(light, viewDir, viewPos, viewNormal, shininess, needsSpecular,
            diffuseLight, ambientLight, specularLight);
    }
}

void directionalLighting(vec3 viewDir, vec3 viewNormal, float shininess, out vec3 diffuseLight, out vec3 ambientLight, out vec3 specularLight)
{
    directionalLighting(viewDir, viewNormal, shininess, true, diffuseLight, ambientLight, specularLight);
}

void pointLighting(vec2 screenCoord, vec3 viewDir, vec3 viewPos, vec3 viewNormal, float shininess, out vec3 diffuseLight, out vec3 ambientLight, out vec3 specularLight)
{
    pointLighting(screenCoord, viewDir, viewPos, viewNormal, shininess, true, diffuseLight, ambientLight, specularLight);
}
