#pragma once

#include <app/pso.hpp>
#include <app/render.hpp>
#include <passes/common_resources.hpp>
#include <render/rhi.hpp>
#include <scene/loader.hpp>

namespace app
{
    // clang-format off
    REGISTER_FLAGS(gpass_flags,
        none               = 0,
        cull               = 1 << 0,
        hizb_cull          = 1 << 1,
        build_hizb         = 1 << 2,
        use_mesh_shaders   = 1 << 3,
        mesh_manual_submit = 1 << 4,
        depth_sort         = 1 << 5,  // Bin masked draws front-to-back; only honored by the early (cull) pass

        any_cull = hizb_cull | cull,

        post_hizb_indexed = hizb_cull,
        pre_hizb_indexed  = build_hizb | cull,

        post_hizb_mesh = use_mesh_shaders | hizb_cull,
        pre_hizb_mesh  = use_mesh_shaders | build_hizb | cull
    );
    // clang-format on

    struct pass_geometry
    {
        struct draw_params
        {
            glm::mat4 view;
            glm::mat4 projection;

            gpass_flags_bits flags = gpass_flags::none;
        };

        constexpr static u32 kDrawnMatClasses[] = {shader_constants::kMatClassOpaque,
                                                   shader_constants::kMatClassMasked};

        rhi::image depth    = rhi::null_image;
        rhi::image v_buffer = rhi::null_image;
        depth_pyramid_data hizb;

        rhi::buffer task_count_buffer = rhi::null_buffer;  // Task commands left after instance culling
        rhi::buffer emu_count_buffer  = rhi::null_buffer;  // Commands left after meshlet culling in task emulation

        rhi::buffer mesh_visibility     = rhi::null_buffer;
        rhi::buffer meshlets_visibility = rhi::null_buffer;

        rhi::buffer mesh_draw_commands = rhi::null_buffer;  // DrawTaskCommandIndirect, one per task
        rhi::buffer emu_draw_commands  = rhi::null_buffer;  // DrawIndexedIndirect or DrawMeshletCommand

        rhi::buffer depth_bin_sizes      = rhi::null_buffer;  // Per-bin masked command count, prefix-summed in place
        rhi::buffer depth_bin_offsets    = rhi::null_buffer;  // Per-bin write cursor for the scatter pass
        rhi::buffer sorted_draw_commands = rhi::null_buffer;  // Masked bucket commands, front-to-back, packed from 0

        constexpr static u32 kMaxMeshlets  = ~static_cast<u32>(0) >> 10;
        constexpr static u32 kMaxInstances = kMaxMeshlets >> 2;

        pass_geometry(const rhi::impl& impl, const app::pso_data& pipelines, rhi::context context,
                      const loader::scene_counters& counters, uvec2 render_res);

        void shutdown();

        void draw(rhi::command_buffer cmd, const common_resources& res, const loader::scene_counters& counters,
                  const draw_params& params) const;

        void on_render_size_changed(uvec2 new_render_size);

    private:
        void destroy_resources();

        void create_resources(uvec2 render_res);

        void on_pre_draw(rhi::command_buffer cmd) const;

        void build_hzb(rhi::command_buffer cmd) const;

        void patch_dispatch_count(rhi::command_buffer cmd, rhi::buffer count_buffer) const;

        void cull_scene(rhi::command_buffer cmd, const common_resources& res, const loader::scene_counters& counters,
                        bool occlusion_cull, rhi::barrier_stage_bits consumer_stage, bool depth_sort) const;

        void sort_draw_commands(rhi::command_buffer cmd, const common_resources& res,
                                const loader::scene_counters& counters, rhi::barrier_stage_bits consumer_stage) const;

        void draw_scene(rhi::command_buffer cmd, const common_resources& res, const rhi::pipeline& pipeline,
                        const rhi::buffer& task_commands, const loader::scene_counters& counters, u32 material_class, bool mesh_pipeline,
                        bool mesh_manual_submit) const;

        void run_task_emu(rhi::command_buffer cmd, const common_resources& res, const loader::scene_counters& counters,
                          bool mesh_pipeline, bool enable_occlusion_cull, bool depth_sort) const;

    private:
        uvec2 m_render_res        = uvec2(0);
        rhi::context m_ctx        = rhi::null_context;
        rhi::buffer m_spd_counter = rhi::null_buffer;

        const rhi::impl& m_rhi;
        const app::pso_data& m_pipelines;
    };
}
