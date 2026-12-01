#include "utils/cull.hlsl"
#include "utils/parsers.hlsl"
#include "include/shaders/types.hlsl.h"

StructuredBuffer<FrameCullData>             frame_cull           : register(t0);
StructuredBuffer<MeshData>                  meshes_data          : register(t1);
StructuredBuffer<MeshInstance>              mesh_instances       : register(t2);
StructuredBuffer<uint4>                     draw_commands_count  : register(t3);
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
    if (global_id.x >= draw_commands_count[pc.base_count].w)
    {
        return;
    }

    // Bin id was written by cull_pass into bits [8, 16) of meshlet_count
    uint depth_bin = min((draw_indirect_cmds[draw_id].meshlet_count >> 8) & 0xFFu, pc.depth_bins_count - 1);

    uint dci;
    InterlockedAdd(sorted_per_bin_offsets[depth_bin], 1, dci);

    uint slot = pc.base_command + draw_bins_count_psum[depth_bin] + dci;
    sorted_draw_indirect_cmds[slot] = draw_indirect_cmds[draw_id];
}
