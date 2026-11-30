#ifndef LIB_CORE_FRAGMENT_EXTENSIONS
#define LIB_CORE_FRAGMENT_EXTENSIONS

#if @useGPUShader4 && !defined(GL_ES)
#extension GL_EXT_gpu_shader4 : require
#endif

#if @gpuBindlessBindings
#if __VERSION__ < 450
#extension GL_ARB_bindless_texture : require
#ifdef GL_NV_gpu_shader5
#extension GL_NV_gpu_shader5 : require
#else
#extension GL_EXT_nonuniform_qualifier : require
#endif
#else
#extension GL_EXT_nonuniform_qualifier : require
#endif
#endif

#if @useOVR_multiview && __VERSION__ >= 300
#extension GL_OVR_multiview : require
#extension GL_OVR_multiview2 : require
#extension GL_EXT_texture_array : require
#endif

#endif
