#pragma once

#include <bytes.hpp>
#include <core/containers/heap_array.hpp>
#include <fs/fs.hpp>

#include <array>
#include <shaders/constants.hlsl.h>
#include <shaders/types.hlsl.h>

class scene;
struct cgltf_primitive;

namespace mesh
{
    struct raw_mesh;
}

namespace loader
{
    constexpr static u32 kLODCount = shader_constants::kLODCount;

    using vertex           = shader_types::Vertex;
    using lod              = shader_types::MeshLod;
    using meshlet          = shader_types::Meshlet;
    using primitive        = shader_types::MeshData;
    using material         = shader_types::MeshMaterial;
    using instance         = shader_types::MeshInstance;
    using material_buckets = std::array<u32, shader_constants::kMatClassCount>;

    // clang-format off
    REGISTER_ENUM(texture_usage,
        unknown,
        omr,
        albedo,
        normal,
        gloss_spec
    )
    // clang-format on

    struct texture_desc
    {
        uvec3 dimensions              = uvec3(0);
        u16 mips_count                = 0;
        u16 arrays_count              = 0;
        u32 block_size                = 0;
        u32 bits_per_block            = 0;
        texture_usage usage           = texture_usage::unknown;
        rhi::image_format format      = rhi::image_format::none;
        core::stack_string debug_name = "";
        bytes pdata;
    };

    struct draw_buckets
    {
        material_buckets counts {};
        material_buckets offsets {};

        [[nodiscard]] u32 end(const u32 material_class) const
        {
            return offsets[material_class] + counts[material_class];
        }

        [[nodiscard]] u32 total() const { return offsets.back() + counts.back(); }
    };

    struct scene_counters
    {
        u64 vertices   = 0;
        u64 meshlets   = 0;
        u64 materials  = 0;
        u64 instances  = 0;
        u64 primitives = 0;

        u64 max_onscreen_meshlets  = 0;
        u64 max_onscreen_triangles = 0;

        draw_buckets tasks;
        draw_buckets meshlet_draws;
        draw_buckets indexed_draws;
    };

    struct prim_layout
    {
        u64 vertex_offset;

        struct lod_layout
        {
            u64 meshlet_offset;
            u64 meshlet_data_offset;
        };

        u32 prim_index;  // index into ctx.primitives
        std::array<lod_layout, shader_constants::kLODCount> lod_array;
    };

    struct mesh_info
    {
        u32 offset;
        u32 prim_count;
    };

    struct prim_info
    {
        u64 id;
        const cgltf_primitive* ptr;
    };

    struct meshes_data
    {
        core::heap_array<mesh_info> meshes;
        core::heap_array<mesh::raw_mesh> primitives;
    };

    struct scene_data
    {
        scene_counters counters;

        core::heap_array<loader::vertex> vertices;

        core::heap_array<loader::meshlet> meshlets;
        core::heap_array<u8> meshlets_data;

        core::heap_array<loader::instance> instances;
        core::heap_array<loader::material> materials;
        core::heap_array<loader::primitive> primitives;
        core::heap_array<loader::texture_desc> textures;
    };

    u32 get_max_lod_tris(const mesh::raw_mesh& mesh);

    u32 get_max_lod_meshlets(const loader::primitive& prim);

    material_buckets make_offset_table(const material_buckets& materials);

    void build_draw_buckets(scene_data& data);

    result<meshes_data> load_meshes(const fs::path& path);

    result<texture_desc> load_texture(const fs::path& path);

    result<scene_data> load_scene(const fs::path& path, scene& scene);

    void encode_raw_mesh(scene_data& ctx, const mesh::raw_mesh& primitive, const prim_layout& layout);
}
