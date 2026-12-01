#include <passes/pass_geometry.hpp>
#include <passes/scoped_label.hpp>
#include <tracy/Tracy.hpp>

#include <shaders/bindings/draw.hlsl>
#include <shaders/constants.hlsl.h>

namespace
{
    constexpr rhi::barrier_scope kComputeWrite {
        .stages = rhi::barrier_stage::compute_shader,
        .access = rhi::barrier_access::storage_write,
    };

    constexpr rhi::barrier_scope kComputeReadWrite {
        .stages = rhi::barrier_stage::compute_shader,
        .access = rhi::barrier_access::storage_read | rhi::barrier_access::storage_write,
    };

    void gpass_barrier(const rhi::impl& rhi, const rhi::command_buffer cmd, const rhi::barrier_scope& before,
                       const rhi::barrier_scope& after)
    {
        const rhi::global_barrier barrier {.before = before, .after = after};
        rhi.cmd_barriers(cmd,
                         {
                             .globals = {&barrier, 1}
        });
    }
}

static const rhi::pipeline& gpass_get_render_pipeline(const app::pso_data& pipelines, const u32 material_class,
                                                      const bool occlusion_cull, const bool enable_meshlets,
                                                      const bool manual_submit)
{
    ZoneScoped;
    app::pso_id id {};
    switch (material_class)
    {
    case shader_constants::kMatClassMasked :
    case shader_constants::kMatClassTranslucent :
    {
        if (enable_meshlets && manual_submit)
        {
            id = app::pso_id::mesh_render_ds_pipeline;
            break;
        }
        id = enable_meshlets
               ? (occlusion_cull ? app::pso_id::task_render_ds_late_pipeline : app::pso_id::task_render_ds_pipeline)
               : app::pso_id::indexed_render_ds_pipeline;
        break;
    }
    default :
    case shader_constants::kMatClassOpaque :
    {
        if (enable_meshlets && manual_submit)
        {
            id = app::pso_id::mesh_render_pipeline;
            break;
        }

        id = enable_meshlets
               ? (occlusion_cull ? app::pso_id::task_render_late_pipeline : app::pso_id::task_render_pipeline)
               : app::pso_id::indexed_render_pipeline;
        break;
    }
    }

    return pipelines[id];
}

static const rhi::pipeline& gpass_get_task_emu_pipeline(const app::pso_data& pipelines, const u32 material_class,
                                                        const bool occlusion_cull, const bool mesh_pipeline)
{
    ZoneScoped;
    app::pso_id id {};
    switch (material_class)
    {
    case shader_constants::kMatClassMasked :
    case shader_constants::kMatClassTranslucent :
    {
        if (mesh_pipeline)
        {
            id = occlusion_cull ? app::pso_id::mesh_task_emu_ds_late_pipeline : app::pso_id::mesh_task_emu_ds_pipeline;
            break;
        }

        id =
            occlusion_cull ? app::pso_id::indexed_task_emu_ds_late_pipeline : app::pso_id::indexed_task_emu_ds_pipeline;
        break;
    }
    default :
    case shader_constants::kMatClassOpaque :
    {
        if (mesh_pipeline)
        {
            id = occlusion_cull ? app::pso_id::mesh_task_emu_late_pipeline : app::pso_id::mesh_task_emu_pipeline;
            break;
        }

        id = occlusion_cull ? app::pso_id::indexed_task_emu_late_pipeline : app::pso_id::indexed_task_emu_pipeline;
        break;
    }
    }

    return pipelines[id];
}

app::pass_geometry::pass_geometry(const rhi::impl& impl, const app::pso_data& pipelines, const rhi::context context,
                                  const loader::scene_counters& counters, const uvec2 render_res)
    : m_ctx(context)
    , m_rhi(impl)
    , m_pipelines(pipelines)
{
    ZoneScoped;
    create_resources(render_res);

    task_count_buffer = *m_rhi.create_buffer(
        m_ctx,
        {
            .size        = sizeof(uvec4) * shader_constants::kMatClassCount,
            .usage_flags = rhi::buffer_usage::indirect | rhi::buffer_usage::copy_dst | rhi::buffer_usage::shader_rw,
            .dbg_name    = "task_count_buffer",
        });

    emu_count_buffer = *m_rhi.create_buffer(
        m_ctx,
        {
            .size        = sizeof(uvec4) * shader_constants::kMatClassCount,
            .usage_flags = rhi::buffer_usage::indirect | rhi::buffer_usage::copy_dst | rhi::buffer_usage::shader_rw,
            .dbg_name    = "emu_count_buffer",
        });

    m_spd_counter = *m_rhi.create_buffer(m_ctx,
                                         {
                                             .size        = sizeof(u32),
                                             .usage_flags = rhi::buffer_usage::copy_dst | rhi::buffer_usage::shader_rw,
                                             .dbg_name    = "spd_counter",
                                         });

    mesh_visibility = *m_rhi.create_buffer(
        m_ctx,
        {
            .size        = (counters.instances + 31) / 8,
            .usage_flags = rhi::buffer_usage::indirect | rhi::buffer_usage::copy_dst | rhi::buffer_usage::shader_rw,
            .dbg_name    = "mesh_visibility",
        });

    meshlets_visibility = *m_rhi.create_buffer(
        m_ctx,
        {
            .size        = (counters.max_onscreen_meshlets + 31) / 8,
            .usage_flags = rhi::buffer_usage::indirect | rhi::buffer_usage::copy_dst | rhi::buffer_usage::shader_rw,
            .dbg_name    = "meshlets_visibility",
        });

    const u64 max_task_commands = counters.buckets_offset.back() + counters.buckets.back();

    mesh_draw_commands = *m_rhi.create_buffer(
        m_ctx,
        {
            .size        = max_task_commands * sizeof(shader_types::DrawTaskCommandIndirect),
            .usage_flags = rhi::buffer_usage::copy_dst | rhi::buffer_usage::indirect | rhi::buffer_usage::shader_rw,
            .dbg_name    = "mesh_draw_commands",
        });

    emu_draw_commands = *m_rhi.create_buffer(
        m_ctx,
        {
            .size = max_task_commands * shader_constants::kTaskWorkGroups
                  * core::max(sizeof(shader_types::DrawMeshletCommand), sizeof(shader_types::DrawIndexedIndirect)),
            .usage_flags = rhi::buffer_usage::copy_dst | rhi::buffer_usage::indirect | rhi::buffer_usage::shader_rw,
            .dbg_name    = "emu_draw_commands",
        });

    depth_bin_sizes =
        *m_rhi.create_buffer(m_ctx,
                             {
                                 .size        = sizeof(u32[shader_constants::kMaxDepthBins]),
                                 .usage_flags = rhi::buffer_usage::copy_dst | rhi::buffer_usage::shader_rw,
                                 .dbg_name    = "depth_bin_sizes",
                             });

    depth_bin_offsets =
        *m_rhi.create_buffer(m_ctx,
                             {
                                 .size        = sizeof(u32[shader_constants::kMaxDepthBins]),
                                 .usage_flags = rhi::buffer_usage::copy_dst | rhi::buffer_usage::shader_rw,
                                 .dbg_name    = "depth_bin_offsets",
                             });

    // Same layout as mesh_draw_commands, only the masked bucket range is ever written
    sorted_draw_commands = *m_rhi.create_buffer(
        m_ctx,
        {
            .size        = max_task_commands * sizeof(shader_types::DrawTaskCommandIndirect),
            .usage_flags = rhi::buffer_usage::copy_dst | rhi::buffer_usage::indirect | rhi::buffer_usage::shader_rw,
            .dbg_name    = "sorted_draw_commands",
        });
}

void app::pass_geometry::shutdown()
{
    ZoneScoped;
    destroy_resources();

    m_rhi.destroy_buffer(m_ctx, m_spd_counter);

    m_rhi.destroy_buffer(m_ctx, mesh_visibility);
    m_rhi.destroy_buffer(m_ctx, task_count_buffer);
    m_rhi.destroy_buffer(m_ctx, mesh_draw_commands);
    m_rhi.destroy_buffer(m_ctx, meshlets_visibility);

    m_rhi.destroy_buffer(m_ctx, emu_count_buffer);
    m_rhi.destroy_buffer(m_ctx, emu_draw_commands);
    m_rhi.destroy_buffer(m_ctx, depth_bin_sizes);
    m_rhi.destroy_buffer(m_ctx, depth_bin_offsets);
    m_rhi.destroy_buffer(m_ctx, sorted_draw_commands);
}

void app::pass_geometry::draw(const rhi::command_buffer cmd, const common_resources& res,
                              const loader::scene_counters& counters, const draw_params& params) const
{
    ZoneScoped;
    SCOPED_GPU_PASS(m_rhi, cmd, m_ctx, "V-buffer");

    const bool occlusion_cull_pass = params.flags & app::gpass_flags::hizb_cull;
    const bool use_mesh_shaders    = params.flags & app::gpass_flags::use_mesh_shaders;

    const bool mesh_manual_submit = use_mesh_shaders && (params.flags & app::gpass_flags::mesh_manual_submit);
    const bool use_task_emu       = !use_mesh_shaders || mesh_manual_submit;

    const rhi::barrier_stage_bits geometry_stage = !use_mesh_shaders  ? rhi::barrier_stage::vertex_shader
                                                 : mesh_manual_submit ? rhi::barrier_stage::mesh_shader
                                                                      : rhi::barrier_stage::task_shader;

    // Depth bins are only gathered by the early cull pass (late variant binds the HiZB in their slot)
    const bool depth_sort = (params.flags & app::gpass_flags::depth_sort) && (params.flags & app::gpass_flags::cull)
                         && !occlusion_cull_pass;

    if (params.flags & app::gpass_flags::any_cull)
    {
        if (params.flags & app::gpass_flags::cull)
        {
            on_pre_draw(cmd);
        }

        const rhi::barrier_stage_bits consumer_stage =
            use_task_emu ? rhi::barrier_stage::compute_shader : rhi::barrier_stage::task_shader;

        cull_scene(cmd, res, counters, occlusion_cull_pass, consumer_stage, depth_sort);

        if (depth_sort)
        {
            sort_draw_commands(cmd, res, counters, consumer_stage);
        }
    }

    if (use_task_emu)
    {
        run_task_emu(cmd, res, counters, use_mesh_shaders, occlusion_cull_pass, depth_sort);
    }

    for (const u32 m_class : kDrawnMatClasses)
    {
        // Sorted commands keep the bucket layout (see sort_draw_commands), so offsets stay the same
        const rhi::buffer& task_commands =
            (depth_sort && m_class == shader_constants::kMatClassMasked) ? sorted_draw_commands : mesh_draw_commands;

        const auto& render_pipeline =
            gpass_get_render_pipeline(m_pipelines, m_class, occlusion_cull_pass, use_mesh_shaders, mesh_manual_submit);
        const auto push_constants = shader_types::DrawPushConstants {
            params.projection * params.view, counters.buckets_offset[m_class], m_class};

        m_rhi.cmd_bind_pso(cmd, render_pipeline);
        m_rhi.cmd_push_constants(cmd, render_pipeline, &push_constants, sizeof(push_constants), 0);
        m_rhi.cmd_set_cull_mode(
            cmd, m_class == shader_constants::kMatClassOpaque ? rhi::cull_mode::back : rhi::cull_mode::none);

        draw_scene(cmd, res, render_pipeline, task_commands, counters, m_class, use_mesh_shaders, mesh_manual_submit);
    }

    const rhi::barrier_stage_bits next_pass_stages =
        rhi::barrier_stage::copy
        | (use_task_emu ? rhi::barrier_stage::task_shader | rhi::barrier_stage::compute_shader
                        : rhi::barrier_stage::compute_shader);

    gpass_barrier(m_rhi,
                  cmd,
                  {.stages = rhi::barrier_stage::indirect | rhi::barrier_stage::compute_shader | geometry_stage,
                   .access = rhi::barrier_access::indirect_read | rhi::barrier_access::storage_read
                           | rhi::barrier_access::storage_write},
                  {.stages = next_pass_stages,
                   .access = rhi::barrier_access::copy_write | rhi::barrier_access::storage_read
                           | rhi::barrier_access::storage_write});

    if (params.flags & app::gpass_flags::build_hizb)
    {
        build_hzb(cmd);
    }
}

void app::pass_geometry::on_render_size_changed(const uvec2 new_render_size)
{
    ZoneScoped;
    if (m_render_res == new_render_size)
    {
        return;
    }

    destroy_resources();
    create_resources(new_render_size);
}

void app::pass_geometry::destroy_resources()
{
    ZoneScoped;
    m_rhi.destroy_image(m_ctx, this->depth);
    m_rhi.destroy_image(m_ctx, this->v_buffer);
    destroy_depth_pyramid(m_rhi, this->hizb, m_ctx);
}

void app::pass_geometry::create_resources(const uvec2 render_res)
{
    ZoneScoped;
    this->m_render_res = render_res;
    this->v_buffer     = create_vis_buffer_image(m_rhi, render_res, m_ctx);
    this->depth        = create_depth_image(m_rhi, render_res, rhi::image_format::d32sf, m_ctx);
    this->hizb         = create_depth_pyramid(m_rhi, render_res, rhi::image_format::r32sf, m_ctx);
}

void app::pass_geometry::on_pre_draw(const rhi::command_buffer cmd) const
{
    ZoneScoped;
    SCOPED_GPU_PASS(m_rhi, cmd, m_ctx, "Prepare V-buffer resources");

    constexpr rhi::ds_clear_value kDSClear    = {.depth = 0.0F, .stencil = 0};
    constexpr rhi::color_clear_value kVBClear = {.u4 = uvec4(~0U)};

    const rhi::image_barrier transition_barriers[] {
        app::make_image_barrier(this->v_buffer, rhi::image_layout::common, rhi::image_aspect::color),
        app::make_image_barrier(this->depth, rhi::image_layout::common, rhi::image_aspect::depth),
    };

    m_rhi.cmd_barriers(cmd, {.images = std::span {transition_barriers}});

    m_rhi.cmd_clear_depth_attachment(cmd, this->depth, kDSClear);
    m_rhi.cmd_clear_color_attachment(cmd, this->v_buffer, kVBClear);

    const rhi::image_barrier clear_barriers[] {
        app::make_image_barrier(this->depth,
                                rhi::image_layout::current,
                                rhi::image_layout::current,
                                rhi::barrier_stage::copy,
                                rhi::barrier_stage::early_depth_stencil,
                                rhi::barrier_access::copy_write,
                                rhi::barrier_access::depth_stencil_read | rhi::barrier_access::depth_stencil_write,
                                rhi::image_aspect::depth),
        app::make_image_barrier(this->v_buffer,
                                rhi::image_layout::current,
                                rhi::image_layout::current,
                                rhi::barrier_stage::copy,
                                rhi::barrier_stage::color_attachment,
                                rhi::barrier_access::copy_write,
                                rhi::barrier_access::color_attachment_read
                                    | rhi::barrier_access::color_attachment_write,
                                rhi::image_aspect::color),

    };

    m_rhi.cmd_barriers(cmd, {.images = std::span {clear_barriers}});
}

void app::pass_geometry::build_hzb(const rhi::command_buffer cmd) const
{
    ZoneScoped;
    SCOPED_GPU_PASS(m_rhi, cmd, m_ctx, "Build HiZB");

    app::zero_buffer(m_rhi, cmd, m_spd_counter);

    const rhi::image_barrier img_barrier {
        app::make_image_barrier(this->hizb.image, rhi::image_layout::common),
    };

    const rhi::barrier_batch barriers {
        .images = {&img_barrier, 1},
    };

    m_rhi.cmd_barriers(cmd, barriers);

    constexpr u32 kSpdMaxMips = 12;
    constexpr u32 kSpdTile    = 64;
    constexpr u32 kSpdThreads = 256;

    const u32 mips = core::min<u32>(this->hizb.pyramid_count, kSpdMaxMips);
    assert2(mips == this->hizb.pyramid_count);

    rhi::binding bindings[2 + kSpdMaxMips];
    bindings[0] = rhi::binding(rhi::attachment(this->depth), this->hizb.sampler);
    bindings[1] = rhi::binding(m_spd_counter);
    for (u32 i = 0; i < kSpdMaxMips; ++i)
    {
        bindings[2 + i] = rhi::binding(rhi::attachment(this->hizb.views[core::min(i, mips - 1)]));
    }

    const auto& spd_pipeline = m_pipelines[pso_id::build_hizb_pipeline];
    const uvec2 groups       = (uvec2(this->hizb.base_size) * 2U + (kSpdTile - 1U)) / kSpdTile;

    const struct
    {
        uvec2 src_size;
        uvec2 hiz_size;
        u32 mips;
        u32 workgroups;
    } pc {.src_size   = m_render_res,
          .hiz_size   = uvec2(this->hizb.base_size),
          .mips       = mips,
          .workgroups = groups.x * groups.y};

    m_rhi.cmd_bind_pso(cmd, spd_pipeline);
    m_rhi.cmd_push_bindings(cmd, spd_pipeline, std::span {bindings});
    m_rhi.cmd_push_constants(cmd, spd_pipeline, &pc, sizeof(pc), 0);
    m_rhi.cmd_dispatch(cmd, spd_pipeline, {groups.x * kSpdThreads, groups.y, 1});

    constexpr rhi::global_barrier done_barrier {
        .before = {.stages = rhi::barrier_stage::compute_shader, .access = rhi::barrier_access::storage_write},
        .after =
            {
                   .stages = rhi::barrier_stage::compute_shader | rhi::barrier_stage::all_graphics,
                   .access = rhi::barrier_access::sampled_read | rhi::barrier_access::storage_read,
                   },
    };

    const rhi::barrier_batch done_barriers {
        .globals = {&done_barrier, 1}
    };

    m_rhi.cmd_barriers(cmd, done_barriers);
}

void app::pass_geometry::patch_dispatch_count(const rhi::command_buffer cmd, const rhi::buffer count_buffer) const
{
    ZoneScoped;
    SCOPED_GPU_PASS(m_rhi, cmd, m_ctx, "Patch dispatch count");

    const rhi::pipeline& patch_pass = m_pipelines[pso_id::task_count_patch_pipeline];

    const rhi::binding bindings[] = {
        count_buffer,
    };

    m_rhi.cmd_bind_pso(cmd, patch_pass);
    m_rhi.cmd_push_bindings(cmd, patch_pass, bindings);
    m_rhi.cmd_dispatch(cmd, patch_pass, uvec3(1));
}

void app::pass_geometry::cull_scene(const rhi::command_buffer cmd, const common_resources& res,
                                    const loader::scene_counters& counters, const bool occlusion_cull,
                                    const rhi::barrier_stage_bits consumer_stage,
                                    const bool depth_sort) const
{
    ZoneScoped;
    SCOPED_GPU_PASS(m_rhi, cmd, m_ctx, "Cull scene");

    app::zero_buffer(m_rhi, cmd, task_count_buffer);

    if (depth_sort)
    {
        app::zero_buffer(m_rhi, cmd, depth_bin_sizes);
        app::zero_buffer(m_rhi, cmd, depth_bin_offsets);
    }

    descriptor_bindings bindings;
    bindings.bind_next(res.primitives);
    bindings.bind_next(res.instances);
    bindings.bind_next(res.materials);
    bindings.bind_next(task_count_buffer);
    bindings.bind_next(mesh_visibility);
    bindings.bind_next(res.frame_cull_data_buffer().buffer);
    bindings.bind_next(mesh_draw_commands);
    bindings.bind_next(rhi::binding(this->hizb.image, this->hizb.sampler), occlusion_cull);
    bindings.bind_next(depth_bin_sizes, !occlusion_cull);

    const rhi::pipeline& cull_pass =
        occlusion_cull ? m_pipelines[pso_id::task_occlusion_cull_pipeline] : m_pipelines[pso_id::task_cull_pipeline];

    // depth_bins_count == 0 disables bin gathering in the shader
    const struct
    {
        loader::material_buckets offset_table;
        u32 depth_bins_count;
    } pc {counters.buckets_offset, depth_sort ? shader_constants::kMaxDepthBins : 0U};

    m_rhi.cmd_bind_pso(cmd, cull_pass);
    m_rhi.cmd_push_bindings(cmd, cull_pass, bindings.get());
    m_rhi.cmd_push_constants(cmd, cull_pass, &pc, sizeof(pc), 0);

    m_rhi.cmd_dispatch(cmd, cull_pass, {static_cast<u32>(counters.instances), 1, 1});

    gpass_barrier(m_rhi, cmd, kComputeWrite, kComputeReadWrite);
    patch_dispatch_count(cmd, task_count_buffer);

    gpass_barrier(m_rhi,
                  cmd,
                  kComputeWrite,
                  {.stages = rhi::barrier_stage::indirect | consumer_stage,
                   .access = rhi::barrier_access::indirect_read | rhi::barrier_access::storage_read});
}

void app::pass_geometry::sort_draw_commands(const rhi::command_buffer cmd, const common_resources& res,
                                            const loader::scene_counters& counters,
                                            const rhi::barrier_stage_bits consumer_stage) const
{
    ZoneScoped;
    SCOPED_GPU_PASS(m_rhi, cmd, m_ctx, "Depth sort masked draws");

    constexpr u32 kMatClass = shader_constants::kMatClassMasked;
    constexpr u32 kBins     = shader_constants::kMaxDepthBins;

    // Per-bin command counts from the cull pass -> exclusive prefix sum (bin start offsets), in place
    gpass_barrier(m_rhi, cmd, kComputeWrite, kComputeReadWrite);
    {
        const rhi::pipeline& psum_pass = m_pipelines[pso_id::depth_bin_prefix_sum_pipeline];
        const rhi::binding bindings[]  = {depth_bin_sizes};
        constexpr u32 pc               = kBins;

        m_rhi.cmd_bind_pso(cmd, psum_pass);
        m_rhi.cmd_push_bindings(cmd, psum_pass, std::span {bindings});
        m_rhi.cmd_push_constants(cmd, psum_pass, &pc, sizeof(pc), 0);
        m_rhi.cmd_dispatch(cmd, psum_pass, {kBins, 1, 1});  // thread counts: one 256-thread group
    }
    gpass_barrier(m_rhi, cmd, kComputeWrite, kComputeReadWrite);

    // Scatter masked bucket commands into their bins
    {
        descriptor_bindings bindings;
        bindings.bind_next(res.frame_cull_data_buffer().buffer);
        bindings.bind_next(res.primitives);
        bindings.bind_next(res.instances);
        bindings.bind_next(task_count_buffer);
        bindings.bind_next(mesh_draw_commands);
        bindings.bind_next(depth_bin_sizes);
        bindings.bind_next(depth_bin_offsets);
        bindings.bind_next(sorted_draw_commands);

        const struct
        {
            u32 base_count;
            u32 base_command;
            u32 depth_bins_count;
        } pc {kMatClass, counters.buckets_offset[kMatClass], kBins};

        const rhi::pipeline& scatter_pass = m_pipelines[pso_id::depth_bin_pipeline];
        const u32 threads                 = counters.buckets[kMatClass];

        if (threads > 0)
        {
            m_rhi.cmd_bind_pso(cmd, scatter_pass);
            m_rhi.cmd_push_bindings(cmd, scatter_pass, bindings.get());
            m_rhi.cmd_push_constants(cmd, scatter_pass, &pc, sizeof(pc), 0);
            m_rhi.cmd_dispatch(cmd, scatter_pass, {threads, 1, 1});
        }
    }

    gpass_barrier(m_rhi,
                  cmd,
                  kComputeWrite,
                  {.stages = rhi::barrier_stage::indirect | consumer_stage,
                   .access = rhi::barrier_access::indirect_read | rhi::barrier_access::storage_read});
}

void app::pass_geometry::draw_scene(const rhi::command_buffer cmd, const common_resources& res,
                                    const rhi::pipeline& pipeline, const rhi::buffer& task_commands,
                                    const loader::scene_counters& counters, const u32 material_class,
                                    const bool mesh_pipeline, const bool mesh_manual_submit) const
{
    ZoneScoped;
    SCOPED_GPU_PASS(m_rhi, cmd, m_ctx, "Draw scene");

    constexpr rhi::barrier_stage_bits kAttachmentStages = rhi::barrier_stage::color_attachment
                                                        | rhi::barrier_stage::early_depth_stencil
                                                        | rhi::barrier_stage::late_depth_stencil;
    constexpr rhi::barrier_access_bits kAttachmentAccess =
        rhi::barrier_access::color_attachment_read | rhi::barrier_access::color_attachment_write
        | rhi::barrier_access::depth_stencil_read | rhi::barrier_access::depth_stencil_write;

    constexpr rhi::global_barrier barrier {
        .before = {.stages = kAttachmentStages, .access = kAttachmentAccess},
        .after  = {.stages = kAttachmentStages, .access = kAttachmentAccess},
    };

    const rhi::barrier_batch barriers {
        .globals = {&barrier, 1}
    };

    m_rhi.cmd_barriers(cmd, barriers);

    const rhi::attachment_state_info color_attachments[] = {
        {.attachment = this->v_buffer,
         .load_op    = rhi::resource_load_op::load,
         .store_op   = rhi::resource_store_op::store},
    };
    m_rhi.cmd_set_draw_state(
        cmd,
        std::span {color_attachments, COUNT_OF(color_attachments)},
        {.attachment = this->depth, .load_op = rhi::resource_load_op::load, .store_op = rhi::resource_store_op::store},
        {0, 0, m_render_res.x, m_render_res.y});

    if (material_class != shader_constants::kMatClassOpaque)
    {
        m_rhi.cmd_push_bindless_set(cmd, pipeline, res.bindless_textures, 1);
    }

    descriptor_bindings bindings;
    bindings.bind_at(res.vertex, shader_bindings::draw::kVertexBinding);
    bindings.bind_at(res.materials, shader_bindings::draw::kMaterialBinding);
    bindings.bind_at(res.meshlets, shader_bindings::draw::kMeshletBinding);
    bindings.bind_at(res.meshlets_payload, shader_bindings::draw::kMeshletDataBinding);
    bindings.bind_at(res.primitives, shader_bindings::draw::kPrimitiveBinding);
    bindings.bind_at(res.instances, shader_bindings::draw::kInstanceBinding);
    bindings.bind_at(rhi::binding(res.bindless_sampler), shader_bindings::draw::kTextureBinding);

    const bool task_pipeline = mesh_pipeline && !mesh_manual_submit;
    bindings.bind_at(task_commands, shader_bindings::draw::kDrawBinding, task_pipeline);
    bindings.bind_at(task_count_buffer, shader_bindings::draw::kCountBinding, task_pipeline);
    bindings.bind_at(res.frame_cull_data_buffer().buffer, shader_bindings::draw::kCullBinding, task_pipeline);
    bindings.bind_at(meshlets_visibility, shader_bindings::draw::kVisibilityBinding, task_pipeline);
    bindings.bind_at(rhi::binding(hizb.image, hizb.sampler), shader_bindings::draw::kHiZBinding, task_pipeline);
    bindings.bind_at(emu_draw_commands, shader_bindings::draw::kDrawBinding, !task_pipeline);
    bindings.bind_at(emu_count_buffer, shader_bindings::draw::kCountBinding, mesh_manual_submit);

    m_rhi.cmd_push_bindings(cmd, pipeline, bindings.get());
    if (!mesh_pipeline)
    {
        const u32 max_commands    = counters.buckets[material_class] * shader_constants::kTaskWorkGroups;
        const u64 commands_offset = static_cast<u64>(counters.buckets_offset[material_class])
                                  * shader_constants::kTaskWorkGroups * sizeof(shader_types::DrawIndexedIndirect);

        m_rhi.cmd_bind_index(cmd, res.index);
#if defined(__APPLE__)
        m_rhi.cmd_draw_indexed_indirect(
            cmd, emu_draw_commands, commands_offset, max_commands, sizeof(shader_types::DrawIndexedIndirect));
#else
        m_rhi.cmd_draw_indexed_indirect_count(cmd,
                                              emu_draw_commands,
                                              commands_offset,
                                              emu_count_buffer,
                                              material_class * sizeof(uvec4) + sizeof(uvec3),
                                              max_commands,
                                              sizeof(shader_types::DrawIndexedIndirect));
#endif
    }
    else
    {
        m_rhi.cmd_draw_mesh_indirect(
            cmd, task_pipeline ? task_count_buffer : emu_count_buffer, material_class * sizeof(uvec4), 1, 0);
    }

    m_rhi.cmd_clear_draw_state(cmd);
}

void app::pass_geometry::run_task_emu(const rhi::command_buffer cmd, const common_resources& res,
                                      const loader::scene_counters& counters, const bool mesh_pipeline,
                                      const bool enable_occlusion_cull, const bool depth_sort) const
{
    ZoneScoped;
    SCOPED_GPU_PASS(
        m_rhi, cmd, m_ctx, mesh_pipeline ? "Task shader emulation for mesh" : "Task shader emulation for indexed");

#if defined(__APPLE__)
    app::zero_buffer(m_rhi, cmd, emu_draw_commands);
#endif
    app::zero_buffer(m_rhi, cmd, emu_count_buffer);

    for (const u32 m_class : kDrawnMatClasses)
    {
        const rhi::buffer& task_commands =
            (depth_sort && m_class == shader_constants::kMatClassMasked) ? sorted_draw_commands : mesh_draw_commands;

        descriptor_bindings bindings;
        bindings.bind_next(res.meshlets);
        bindings.bind_next(res.instances);
        bindings.bind_next(task_commands);
        bindings.bind_next(task_count_buffer);
        bindings.bind_next(res.frame_cull_data_buffer().buffer);
        bindings.bind_next(emu_count_buffer);
        bindings.bind_next(emu_draw_commands);
        bindings.bind_next(meshlets_visibility);
        bindings.bind_next(rhi::binding(this->hizb.image, this->hizb.sampler), enable_occlusion_cull);

        const rhi::pipeline& emu_pass =
            gpass_get_task_emu_pipeline(m_pipelines, m_class, enable_occlusion_cull, mesh_pipeline);

        const struct push_constants
        {
            u32 cmd_offset;
            u32 count_offset;
        } pc {.cmd_offset = counters.buckets_offset[m_class], .count_offset = m_class};

        m_rhi.cmd_bind_pso(cmd, emu_pass);
        m_rhi.cmd_push_constants(cmd, emu_pass, &pc, sizeof(pc), 0);
        m_rhi.cmd_push_bindings(cmd, emu_pass, bindings.get());
        m_rhi.cmd_dispatch_indirect(cmd, task_count_buffer, m_class * sizeof(uvec4));
    }

    if (mesh_pipeline)
    {
        gpass_barrier(m_rhi, cmd, kComputeWrite, kComputeReadWrite);
        patch_dispatch_count(cmd, emu_count_buffer);
    }

    gpass_barrier(m_rhi,
                  cmd,
                  kComputeWrite,
                  {.stages = rhi::barrier_stage::indirect
                           | (mesh_pipeline ? rhi::barrier_stage::mesh_shader : rhi::barrier_stage::vertex_shader),
                   .access = rhi::barrier_access::indirect_read | rhi::barrier_access::storage_read});
}
