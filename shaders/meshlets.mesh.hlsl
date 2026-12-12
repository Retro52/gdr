#include "utils/math.hlsl"
#include "utils/parsers.hlsl"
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

[shader("mesh")]
[outputtopology("triangle")]
[numthreads(kMeshWorkGroups, 1, 1)]
void main(uint3 group_id: SV_GroupID,
          uint3 local_id: SV_GroupThreadID,
          out indices uint3 triangles[kMaxTrianglesPerMeshlet],
          out vertices VertexOutput vs_out[kMaxVerticesPerMeshlet],
          out primitives PrimitiveOutput prims[kMaxTrianglesPerMeshlet]
)
{
    const uint t_idx = local_id.x;

    const uint slot    = group_id.y * kMaxTaskDispatchDimension + group_id.x;
    const bool submit  = slot < draw_mesh_count[pc.count_offset].w;
    const uint cmd_idx = pc.cmd_offset + (submit ? slot : 0u);

    const uint m_idx = draw_mesh_cmds[cmd_idx].meshlet_id;
    const uint i_idx = draw_mesh_cmds[cmd_idx].instance_id;

    const uint vertex_count   = submit ? meshlets[m_idx].vertices_count() : 0u;
    const uint triangle_count = submit ? meshlets[m_idx].triangles_count() : 0u;

    const uint base_vertex = meshlets[m_idx].data_offset;

    const uint idx_size_bytes = meshlets[m_idx].index_size_bytes;
    const uint base_index  = meshlets[m_idx].data_offset + vertex_count * idx_size_bytes;

    const uint mesh_base_vertex = mesh_instances[i_idx].base_vertex;

    SetMeshOutputCounts(vertex_count, triangle_count);

    // Each thread processes multiple vertices, striding by workgroup size
    for (uint i = t_idx; i < vertex_count; i += kMeshWorkGroups)
    {
        uint addr = base_vertex + i * idx_size_bytes;
        uint vid  = read_meshlet_vertex(meshlet_data, addr, idx_size_bytes) + mesh_base_vertex;

        float4 world_pos = float4(transform_vec3(
            float3(vertices[vid].px, vertices[vid].py, vertices[vid].pz),
            mesh_instances[i_idx].pos_and_scale,
            mesh_instances[i_idx].rotation_quat), 1.0F);

        vs_out[i].instance_id = i_idx;
        vs_out[i].uv = float2(vertices[vid].ux, vertices[vid].uy);

        vs_out[i].position = mul(pc.vp, world_pos);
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
