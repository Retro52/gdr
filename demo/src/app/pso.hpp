#pragma once

#include <core/hash/crc_hash.hpp>
#include <pod_types.hpp>
#include <render/rhi.hpp>

#include <thread>
#include <unordered_map>

namespace app
{
    enum class pso_id : u32
    {
        frustum_debug      = "frustum_debug"_crc32,
        frustum_debug_face = "frustum_debug_face"_crc32,

        fxaa_pipeline          = "fxaa_pipeline"_crc32,
        mv_from_depth_pipeline = "mv_from_depth_pipeline"_crc32,

        tonemap_neutral_pipeline     = "tonemap_neutral_pipeline"_crc32,
        tonemap_passthrough_pipeline = "tonemap_passthrough_pipeline"_crc32,

        mesh_resolve_pipeline = "mesh_resolve_pipeline"_crc32,
        vert_resolve_pipeline = "vert_resolve_pipeline"_crc32,

        instance_cull_pipeline      = "instance_cull_pipeline"_crc32,
        instance_cull_late_pipeline = "instance_cull_late_pipeline"_crc32,

        dispatch_count_patch_pipeline = "dispatch_count_patch_pipeline"_crc32,

        mesh_render_pipeline    = "mesh_render_pipeline"_crc32,
        mesh_render_ds_pipeline = "mesh_render_ds_pipeline"_crc32,

        indexed_render_pipeline    = "indexed_render_pipeline"_crc32,
        indexed_render_ds_pipeline = "indexed_render_ds_pipeline"_crc32,

        meshlet_cull_indexed_pipeline         = "meshlet_cull_indexed_pipeline"_crc32,
        meshlet_cull_indexed_late_pipeline    = "meshlet_cull_indexed_late_pipeline"_crc32,
        meshlet_cull_indexed_ds_pipeline      = "meshlet_cull_indexed_ds_pipeline"_crc32,
        meshlet_cull_indexed_ds_late_pipeline = "meshlet_cull_indexed_ds_late_pipeline"_crc32,

        meshlet_cull_mesh_pipeline         = "meshlet_cull_mesh_pipeline"_crc32,
        meshlet_cull_mesh_late_pipeline    = "meshlet_cull_mesh_late_pipeline"_crc32,
        meshlet_cull_mesh_ds_pipeline      = "meshlet_cull_mesh_ds_pipeline"_crc32,
        meshlet_cull_mesh_ds_late_pipeline = "meshlet_cull_mesh_ds_late_pipeline"_crc32,

        build_hizb_pipeline        = "build_hizb_pipeline"_crc32,
        equirect_unpack_pipeline   = "equirect_unpack_pipeline"_crc32,
        make_brdf_lookup_pipeline  = "make_brdf_lookup_pipeline"_crc32,
        cubemap_convolute_pipeline = "cubemap_convolute_pipeline"_crc32,
        cubemap_prefilter_pipeline = "cubemap_prefilter_pipeline"_crc32,
    };

    struct pso_data
    {
    private:
        std::unordered_map<u32, rhi::pipeline> m_pipelines;

    public:
        rhi::pipeline& operator[](const pso_id id) const
        {
            return const_cast<pso_data*>(this)->m_pipelines[static_cast<u32>(id)];
        }

        void load(const rhi::impl& rhi, rhi::context context, rhi::bindless_set textures_set);

        void destroy(const rhi::impl& rhi, rhi::context context, pso_id id);

        void shutdown(const rhi::impl& rhi, rhi::context context);
    };

    struct pso_watcher
    {
    private:
        std::thread m_worker;
        std::atomic_bool m_reload;
        std::atomic_bool m_terminate;
        u64 m_last_write_time;

        pso_data& m_pdata;
        rhi::context m_context;
        rhi::bindless_set m_textures_set;

        const rhi::impl& m_rhi;

    public:
        pso_watcher(pso_data& pipelines, rhi::impl& rhi, rhi::context context, rhi::bindless_set textures_set);

        void poll();

        void shutdown();
    };
}
