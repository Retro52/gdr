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
        tonemap_pipeline       = "tonemap_pipeline"_crc32,
        mv_from_depth_pipeline = "mv_from_depth_pipeline"_crc32,

        mesh_resolve_pipeline = "mesh_resolve_pipeline"_crc32,
        vert_resolve_pipeline = "vert_resolve_pipeline"_crc32,

        task_cull_pipeline           = "task_cull_pipeline"_crc32,
        task_occlusion_cull_pipeline = "task_occlusion_cull_pipeline"_crc32,

        task_count_patch_pipeline = "task_count_patch_pipeline"_crc32,

        depth_bin_pipeline            = "depth_bin_pipeline"_crc32,
        depth_bin_prefix_sum_pipeline = "depth_bin_prefix_sum_pipeline"_crc32,

        task_render_pipeline         = "task_render_pipeline"_crc32,
        task_render_late_pipeline    = "task_render_late_pipeline"_crc32,
        task_render_ds_pipeline      = "task_render_ds_pipeline"_crc32,
        task_render_ds_late_pipeline = "task_render_ds_late_pipeline"_crc32,

        mesh_render_pipeline    = "mesh_render_pipeline"_crc32,
        mesh_render_ds_pipeline = "mesh_render_ds_pipeline"_crc32,

        indexed_render_pipeline    = "indexed_render_pipeline"_crc32,
        indexed_render_ds_pipeline = "indexed_render_ds_pipeline"_crc32,

        indexed_task_emu_pipeline         = "indexed_task_emu_pipeline"_crc32,
        indexed_task_emu_late_pipeline    = "indexed_task_emu_late_pipeline"_crc32,
        indexed_task_emu_ds_pipeline      = "indexed_task_emu_ds_pipeline"_crc32,
        indexed_task_emu_ds_late_pipeline = "indexed_task_emu_ds_late_pipeline"_crc32,

        mesh_task_emu_pipeline         = "mesh_task_emu_pipeline"_crc32,
        mesh_task_emu_late_pipeline    = "mesh_task_emu_late_pipeline"_crc32,
        mesh_task_emu_ds_pipeline      = "mesh_task_emu_ds_pipeline"_crc32,
        mesh_task_emu_ds_late_pipeline = "mesh_task_emu_ds_late_pipeline"_crc32,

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
