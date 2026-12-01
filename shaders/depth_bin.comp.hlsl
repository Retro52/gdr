#include "utils/cull.hlsl"
#include "utils/parsers.hlsl"
#include "include/shaders/types.hlsl.h"

StructuredBuffer<FrameCullData>             frame_cull           : register(t0);
StructuredBuffer<MeshData>                  meshes_data          : register(t1);
StructuredBuffer<MeshInstance>              mesh_instances       : register(t2);
StructuredBuffer<uint>                      draw_commands_count  : register(t3);
StructuredBuffer<DrawTaskCommandIndirect>   draw_indirect_cmds   : register(t4);
StructuredBuffer<uint>                      draw_bins_count_psum : register(t5);

RWStructuredBuffer<uint>                    sorted_per_bin_offsets     : register(u6);
RWStructuredBuffer<DrawTaskCommandIndirect> sorted_draw_indirect_cmds  : register(u7);

struct PushConstants
{
    uint base_count;
    uint base_command;
    uint depth_bins_count;
};

[[vk::push_constant]] ConstantBuffer<PushConstants> pc: register(b0);

[shader("compute")]
[numthreads(32, 1, 1)]
void main(uint3 global_id: SV_DispatchThreadID)
{
    uint draw_id = global_id.x + pc.base_command;
    if (global_id.x >= draw_commands_count[pc.base_count])
    {
        return;
    }

    uint instance_id = draw_indirect_cmds[draw_id].instance_id;
    uint mesh_idx = mesh_instances[instance_id].mesh_data_index;

    float4 sphere;
    unpack_instance_data(
        meshes_data[mesh_idx],
        frame_cull[0].view,
        mesh_instances[instance_id].pos_and_scale,
        mesh_instances[instance_id].rotation_quat,
        sphere
    );

    uint depth_bin = get_depth_bin_id(sphere.xyz, sphere.w, frame_cull[0].frustum[4], frame_cull[0].frustum[5], pc.depth_bins_count);

    uint dci;
    InterlockedAdd(sorted_per_bin_offsets[depth_bin], 1, dci);

    uint slot = draw_bins_count_psum[depth_bin] + dci;
    sorted_draw_indirect_cmds[slot] = draw_indirect_cmds[draw_id];
}
