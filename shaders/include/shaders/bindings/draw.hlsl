#pragma once

#ifdef __cplusplus
namespace shader_bindings::draw
{
    using uint = unsigned int;

    const uint kVertexBinding      = 0;
    const uint kMaterialBinding    = 1;
    const uint kMeshletBinding     = 2;
    const uint kMeshletDataBinding = 3;
    const uint kPrimitiveBinding   = 4;
    const uint kInstanceBinding    = 5;
    const uint kTextureBinding     = 6;
    const uint kDrawBinding        = 7;
    const uint kCountBinding       = 8;
}
#endif

#ifndef __cplusplus
#include "include/shaders/types.hlsl.h"

StructuredBuffer<Vertex>              vertices:                  register(t0);
StructuredBuffer<MeshMaterial>        materials:                 register(t1);
StructuredBuffer<Meshlet>             meshlets:                  register(t2);
ByteAddressBuffer                     meshlet_data:              register(t3);
StructuredBuffer<MeshData>            meshes_data:               register(t4);
StructuredBuffer<MeshInstance>        mesh_instances:            register(t5);
SamplerState                          textures_sampler:          register(s6);
#ifdef FOR_MESH_PIPELINE
StructuredBuffer<DrawMeshletCommand>  draw_mesh_cmds:            register(t7);
StructuredBuffer<uint4>               draw_mesh_count:           register(t8);
#else
StructuredBuffer<DrawIndexedIndirect> draw_cmds:                 register(t7);
#endif

[[vk::push_constant]] ConstantBuffer<DrawPushConstants> pc: register(b0);
#endif

