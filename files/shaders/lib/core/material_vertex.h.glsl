#ifndef LIB_CORE_MATERIAL_VERTEX_H
#define LIB_CORE_MATERIAL_VERTEX_H

@link "lib/core/material_vertex_legacy.glsl" if !@gpuMaterial
@link "lib/core/material_vertex_gpu.glsl" if @gpuMaterial

#include "lib/material/struct.glsl"

Material getMaterial();
bool hasMap(int map);
#if @gpuMaterial
vec2 getMaterialTransparency();
#endif
#if __VERSION__ >= 450 && @gpuMaterial
vec4 materialSunAmbient();
#endif
vec2 mapUV(int map, int unit, vec4 coord);

#endif
