#include "utils/math.hlsl"
#include "include/shaders/types.hlsl.h"
#include "include/shaders/bindings/draw.hlsl"

struct VertexOutput
{
    float4 position: SV_Position;
    [[vk::location(0)]] float2 uv: TEXCOORD0;
    [[vk::location(1)]] nointerpolation uint instance_id: INSTANCE_ID;
};

struct PrimitiveOutput
{
    uint primitive_id: SV_PrimitiveID;
};

#ifdef FOR_TASK_PIPELINE
uint select_nth_bit32(uint v, uint n)
{
    uint pos = 0;
    uint c;

    c = countbits(v & 0xFFFFu); if (n >= c) { n -= c; v >>= 16; pos += 16; }
    c = countbits(v & 0x00FFu); if (n >= c) { n -= c; v >>=  8; pos +=  8; }
    c = countbits(v & 0x000Fu); if (n >= c) { n -= c; v >>=  4; pos +=  4; }
    c = countbits(v & 0x0003u); if (n >= c) { n -= c; v >>=  2; pos +=  2; }
    c = v & 1u;                       if (n >= c) {                   pos +=  1; }

    return pos;
}

uint select_nth_bit64(uint2 mask, uint n)
{
    const uint lo_count = countbits(mask.x);
    return n < lo_count ? select_nth_bit32(mask.x, n)
                        : 32 + select_nth_bit32(mask.y, n - lo_count);
}

uint get_meshlet_id(DrawMeshletsTask task, uint group_index)
{
    return task.base_meshlet + select_nth_bit64(task.meshlets_bitmask, group_index);
}
#endif

[shader("mesh")]
[outputtopology("triangle")]
[numthreads(kMeshWorkGroups, 1, 1)]
void main(uint3 group_id: SV_GroupID,
          uint3 local_id: SV_GroupThreadID,
#ifdef FOR_TASK_PIPELINE
          in payload DrawMeshletsTask meshlet_task,
#endif
          out vertices VertexOutput vs_out[kMaxVerticesPerMeshlet],
          out indices uint3 triangles[kMaxTrianglesPerMeshlet],
          out primitives PrimitiveOutput prims[kMaxTrianglesPerMeshlet]
)
{
    const uint t_idx = local_id.x;
#ifdef FOR_TASK_PIPELINE
    const bool submit = true;
    const uint i_idx  = meshlet_task.instance_id;
    const uint m_idx  = get_meshlet_id(meshlet_task, group_id.x);
#else
    const uint slot    = group_id.y * kMaxTaskDispatchDimension + group_id.x;

    const bool submit = slot < draw_mesh_count[pc.count_offset].w;
    const uint cmd_idx = pc.cmd_offset * kTaskWorkGroups + (submit ? slot : 0u);
    const uint m_idx   = draw_mesh_cmds[cmd_idx].meshlet_id;
    const uint i_idx   = draw_mesh_cmds[cmd_idx].instance_id;
#endif
    const uint mesh_base_vertex = mesh_instances[i_idx].base_vertex;

    const uint vertex_count   = submit * meshlets[m_idx].vertices_count();
    const uint triangle_count = submit * meshlets[m_idx].triangles_count();

    SetMeshOutputCounts(vertex_count, triangle_count);

    const uint base_vertex = submit * meshlets[m_idx].data_offset / 4;
    const uint base_index  = submit * meshlets[m_idx].data_offset + vertex_count * 4;

    // Each thread processes multiple vertices, striding by workgroup size
    for (uint i = t_idx; i < vertex_count; i += kMeshWorkGroups)
    {
        const uint vid = mesh_base_vertex + meshlet_data.Load((base_vertex + i) * 4);
        float4 world_pos = float4(transform_vec3(
            float3(vertices[vid].px, vertices[vid].py, vertices[vid].pz),
            mesh_instances[i_idx].pos_and_scale,
            mesh_instances[i_idx].rotation_quat), 1.0F);

        vs_out[i].instance_id = i_idx;
        vs_out[i].position = mul(pc.vp, world_pos);
        vs_out[i].uv = float2(vertices[vid].ux, vertices[vid].uy);
    }

    // Same for triangles
    for (uint i = t_idx; i < triangle_count; i += kMeshWorkGroups)
    {
        const uint iid = base_index + i * 3;
        triangles[i] = uint3(
            load_u8(meshlet_data, iid + 0),
            load_u8(meshlet_data, iid + 1),
            load_u8(meshlet_data, iid + 2)
        );

        prims[i].primitive_id = (m_idx << kMeshletIndexMaxSizeInBits) | i;
    }
}
