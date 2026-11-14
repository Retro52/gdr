#include "utils/cull.hlsl"
#include "utils/gather.hlsl"
#include "utils/parsers.hlsl"
#include "include/shaders/types.hlsl.h"

StructuredBuffer<Meshlet>      meshlets:       register(t0);
StructuredBuffer<MeshInstance> mesh_instances: register(t1);

StructuredBuffer<DrawTaskCommandIndirect> draw_task_cmds:  register(t2);
StructuredBuffer<uint4>                   draw_task_count: register(t3);
StructuredBuffer<FrameCullData>           frame_cull:      register(t4);

RWStructuredBuffer<uint4> emu_cmd_count: register(u5);
#ifdef FOR_MESH_PIPELINE
RWStructuredBuffer<DrawMeshletCommand>  mesh_commands:     register(u6);
#else
RWStructuredBuffer<DrawIndexedIndirect> indexed_commands:  register(u6);
#endif

#ifdef FOR_LATE_OCCLUSION_TEST
RWStructuredBuffer<uint> meshlets_visibility_buffer: register(u7);

[[vk::combinedImageSampler]] Texture2D    depth_pyramid:         register(t8);
[[vk::combinedImageSampler]] SamplerState depth_pyramid_sampler: register(s8);
#else
StructuredBuffer<uint> meshlets_visibility_buffer: register(t7);
#endif

#ifndef FOR_MESH_PIPELINE
static const uint kEmitMaskWords = (kTaskWorkGroups + 31) / 32;
groupshared uint s_emit_mask[kEmitMaskWords];
#endif

struct PushConstants
{
    uint cmd_offset;
    uint count_offset;
};

[[vk::push_constant]] ConstantBuffer<PushConstants> pc: register(b0);

[shader("compute")]
[numthreads(kTaskWorkGroups, 1, 1)]
void main(uint3 group_id: SV_GroupID, uint3 local_id: SV_GroupThreadID)
{
    uint group_idx = group_id.y * kMaxTaskDispatchDimension + group_id.x;
    if (group_idx >= draw_task_count[pc.count_offset].w)
        return;

    uint cmd_idx = group_idx + pc.cmd_offset;

    uint instance_id      = draw_task_cmds[cmd_idx].instance_id;
    uint meshlets_in_task = draw_task_cmds[cmd_idx].meshlet_count & 0x7FFFFFFFu;
    uint meshlet_id       = draw_task_cmds[cmd_idx].meshlet_offset + local_id.x;
    uint visibility_bit   = draw_task_cmds[cmd_idx].visibility_offset + local_id.x;

    float4 cone;
    float4 sphere;
    unpack_meshlet_data(
        meshlets[meshlet_id],
        frame_cull[0].view,
        mesh_instances[instance_id].pos_and_scale,
        mesh_instances[instance_id].rotation_quat,
        sphere,
        cone
    );

    bool visible = true;
#ifdef ENABLE_CONE_CULL
        visible = DBG_GET_BIT1(frame_cull[0].flags, kMeshletConeCullBit) == 0
                  || is_cone_aligned(sphere.xyz, sphere.w, cone.xyz, cone.w);
#endif
        visible = visible &&
                  (DBG_GET_BIT1(frame_cull[0].flags, kMeshletFrustumCullBit) == 0
                   || is_within_frustum(sphere.xyz, sphere.w, frame_cull[0].frustum));

        float4 extents;
        const bool is_valid_proj = project_sphere(sphere.xyz, sphere.w, frame_cull[0].frustum[4], frame_cull[0].p00, frame_cull[0].p11, extents);
        if (visible && DBG_GET_BIT1(frame_cull[0].flags, kSmallMeshletsCullBit) == 1 && is_valid_proj)
        {
            // TODO: I think this should be 1/(2^subPixPrecBits) or smth like that
            const float kPrec = 1.0 / 256.0;
            visible = is_over_thresh(extents, frame_cull[0].viewport_size, kPrec);
        }

    bool was_visible_last_frame = GET_BIT(meshlets_visibility_buffer[visibility_bit >> 5], visibility_bit & 31) == 1;
    bool emit = visible && local_id.x < meshlets_in_task;

#ifdef FOR_LATE_OCCLUSION_TEST
    bool drawn_in_early = was_visible_last_frame && visible && GET_BIT(draw_task_cmds[cmd_idx].meshlet_count, 31) == 1;
    if (visible && DBG_GET_BIT1(frame_cull[0].flags, kMeshletOcclusionCullBit) == 1 && is_valid_proj)
    {
        visible = !is_hizb_occluded(
                      extents,
                      sphere.xyz,
                      sphere.w,
                      frame_cull[0].frustum[4],
                      frame_cull[0].pyramid_size,
                      depth_pyramid,
                      depth_pyramid_sampler
                  );
    }

    if (local_id.x < meshlets_in_task)
    {
        if (visible)
            InterlockedOr(meshlets_visibility_buffer[visibility_bit >> 5], 1u << (visibility_bit & 31));
        else
            InterlockedAnd(meshlets_visibility_buffer[visibility_bit >> 5], ~(1u << (visibility_bit & 31)));
    }

    emit = emit && visible && (!drawn_in_early || DBG_GET_BIT1(frame_cull[0].flags, kMeshletOcclusionCullBit) == 0);
#else
    emit = emit && (was_visible_last_frame || DBG_GET_BIT1(frame_cull[0].flags, kMeshletOcclusionCullBit) == 0);
#endif

    const uint cmd_base = pc.cmd_offset * kTaskWorkGroups;
#ifdef FOR_MESH_PIPELINE
    const uint n    = WaveActiveCountBits(emit);
    const uint slot = WavePrefixCountBits(emit);

    uint base = 0;
    if (WaveIsFirstLane() && n > 0)
        InterlockedAdd(emu_cmd_count[pc.count_offset].w, n, base);

    base = WaveReadLaneFirst(base);
    if (emit)
    {
        const uint dci = cmd_base + base + slot;
        mesh_commands[dci].meshlet_id  = meshlet_id;
        mesh_commands[dci].instance_id = instance_id;
    }
#else
    const uint t = local_id.x;

    if (t < kEmitMaskWords)
        s_emit_mask[t] = 0;
    GroupMemoryBarrierWithGroupSync();

    if (emit)
        InterlockedOr(s_emit_mask[t >> 5], 1u << (t & 31));
    GroupMemoryBarrierWithGroupSync();

    const bool prev_emit = t > 0 && ((s_emit_mask[(t - 1) >> 5] >> ((t - 1) & 31)) & 1u);
    const bool is_start  = emit && !prev_emit;

    const uint run_count = WaveActiveCountBits(is_start);
    const uint run_slot  = WavePrefixCountBits(is_start);

    uint base_dci = 0;
    if (WaveIsFirstLane() && run_count > 0)
        InterlockedAdd(emu_cmd_count[pc.count_offset].w, run_count, base_dci);

    base_dci = WaveReadLaneFirst(base_dci);

    if (is_start)
    {
        uint w     = t >> 5;
        uint zeros = ~s_emit_mask[w] & ~((2u << (t & 31)) - 1u);   // t & 31 == 31 -> zeros == 0
        while (zeros == 0 && w + 1 < kEmitMaskWords)
        {
            ++w;
            zeros = ~s_emit_mask[w];
        }
        const uint last = (zeros != 0 ? w * 32 + firstbitlow(zeros) : kEmitMaskWords * 32) - 1;

        const uint last_meshlet = meshlet_id + (last - t);
        const uint first_index  = meshlets[meshlet_id].index_offset;
        const uint end_index    = meshlets[last_meshlet].index_offset + meshlets[last_meshlet].triangles_count() * 3;

        const uint dci = cmd_base + base_dci + run_slot;

#ifdef EMULATE_DRAW_ID
        indexed_commands[dci].first_instance = dci;
#else
        indexed_commands[dci].first_instance = 0;
#endif
        indexed_commands[dci].instance_count = 1;
        indexed_commands[dci].instance_id    = instance_id;
        indexed_commands[dci].vertex_offset  = int(mesh_instances[instance_id].base_vertex);

        indexed_commands[dci].first_index = first_index;
        indexed_commands[dci].index_count = end_index - first_index;
    }
#endif
}
