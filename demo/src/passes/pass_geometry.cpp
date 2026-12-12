#include <passes/pass_geometry.hpp>
#include <passes/scoped_label.hpp>
#include <tracy/Tracy.hpp>
#include <utils.hpp>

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

    void global_barrier(const rhi::impl& rhi, const rhi::command_buffer cmd, const rhi::barrier_scope& before,
                        const rhi::barrier_scope& after)
    {
        const rhi::global_barrier barrier {.before = before, .after = after};
        rhi.cmd_barriers(cmd,
                         {
                             .globals = {&barrier, 1}
        });
    }

    rhi::pipeline& get_render_pipeline(const app::pso_data& pipelines, const u32 material_class,
                                       const bool mesh_pipeline)
    {
        ZoneScoped;
        app::pso_id id {};
        switch (material_class)
        {
        case shader_constants::kMatClassMasked :
        case shader_constants::kMatClassTranslucent :
            id = mesh_pipeline ? app::pso_id::mesh_render_ds_pipeline : app::pso_id::indexed_render_ds_pipeline;
            break;
        default :
        case shader_constants::kMatClassOpaque :
            id = mesh_pipeline ? app::pso_id::mesh_render_pipeline : app::pso_id::indexed_render_pipeline;
            break;
        }

        return pipelines[id];
    }

    rhi::pipeline& get_meshlet_cull_pipeline(const app::pso_data& pipelines, const u32 material_class,
                                             const bool occlusion_cull, const bool mesh_pipeline)
    {
        ZoneScoped;
        app::pso_id id {};
        switch (material_class)
        {
        case shader_constants::kMatClassMasked :
        case shader_constants::kMatClassTranslucent :
            if (mesh_pipeline)
            {
                id = occlusion_cull ? app::pso_id::meshlet_cull_mesh_ds_late_pipeline
                                    : app::pso_id::meshlet_cull_mesh_ds_pipeline;
                break;
            }

            id = occlusion_cull ? app::pso_id::meshlet_cull_indexed_ds_late_pipeline
                                : app::pso_id::meshlet_cull_indexed_ds_pipeline;
            break;
        default :
        case shader_constants::kMatClassOpaque :
            if (mesh_pipeline)
            {
                id = occlusion_cull ? app::pso_id::meshlet_cull_mesh_late_pipeline
                                    : app::pso_id::meshlet_cull_mesh_pipeline;
                break;
            }

            id = occlusion_cull ? app::pso_id::meshlet_cull_indexed_late_pipeline
                                : app::pso_id::meshlet_cull_indexed_pipeline;
            break;
        }

        return pipelines[id];
    }

    u64 bitfield_size(const u64 bits)
    {
        return core::max<u64>((bits + 31) / 32, 1) * sizeof(u32);
    }

    const loader::draw_buckets& get_draw_buckets(const loader::scene_counters& counters, const bool mesh_pipeline)
    {
        return mesh_pipeline ? counters.meshlet_draws : counters.indexed_draws;
    }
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

    draw_count_buffer = *m_rhi.create_buffer(
        m_ctx,
        {
            .size        = sizeof(uvec4) * shader_constants::kMatClassCount,
            .usage_flags = rhi::buffer_usage::indirect | rhi::buffer_usage::copy_dst | rhi::buffer_usage::shader_rw,
            .dbg_name    = "draw_count_buffer",
        });

    m_spd_counter = m_rhi
                        .create_buffer(m_ctx,
                                       {
                                           .size        = sizeof(u32),
                                           .usage_flags = rhi::buffer_usage::copy_dst | rhi::buffer_usage::shader_rw,
                                           .dbg_name    = "spd_counter",
                                       })
                        .value.id;

    instance_visibility = *m_rhi.create_buffer(
        m_ctx,
        {
            .size        = bitfield_size(counters.instances),
            .usage_flags = rhi::buffer_usage::indirect | rhi::buffer_usage::copy_dst | rhi::buffer_usage::shader_rw,
            .dbg_name    = "instance_visibility",
        });

    meshlets_visibility = *m_rhi.create_buffer(
        m_ctx,
        {
            .size        = bitfield_size(counters.max_onscreen_meshlets),
            .usage_flags = rhi::buffer_usage::indirect | rhi::buffer_usage::copy_dst | rhi::buffer_usage::shader_rw,
            .dbg_name    = "meshlets_visibility",
        });

    task_commands = *m_rhi.create_buffer(
        m_ctx,
        {
            .size        = core::max<u64>(counters.tasks.total(), 1) * sizeof(shader_types::DrawTaskCommandIndirect),
            .usage_flags = rhi::buffer_usage::copy_dst | rhi::buffer_usage::indirect | rhi::buffer_usage::shader_rw,
            .dbg_name    = "task_commands",
        });

    u64 draw_commands_size = sizeof(shader_types::DrawIndexedIndirect);
    for (const u32 m_class : kDrawnMatClasses)
    {
        draw_commands_size = core::max<u64>(
            draw_commands_size, counters.meshlet_draws.end(m_class) * sizeof(shader_types::DrawMeshletCommand));
        draw_commands_size = core::max<u64>(
            draw_commands_size, counters.indexed_draws.end(m_class) * sizeof(shader_types::DrawIndexedIndirect));
    }

    draw_commands = *m_rhi.create_buffer(
        m_ctx,
        {
            .size        = draw_commands_size,
            .usage_flags = rhi::buffer_usage::copy_dst | rhi::buffer_usage::indirect | rhi::buffer_usage::shader_rw,
            .dbg_name    = "draw_commands",
        });
}

void app::pass_geometry::shutdown()
{
    ZoneScoped;
    destroy_resources();

    auto spd_ref = rhi::buffer {.id = m_spd_counter.value()};
    m_rhi.destroy_buffer(m_ctx, spd_ref);

    m_rhi.destroy_buffer(m_ctx, task_count_buffer);
    m_rhi.destroy_buffer(m_ctx, draw_count_buffer);
    m_rhi.destroy_buffer(m_ctx, instance_visibility);
    m_rhi.destroy_buffer(m_ctx, meshlets_visibility);
    m_rhi.destroy_buffer(m_ctx, task_commands);
    m_rhi.destroy_buffer(m_ctx, draw_commands);
}

void app::pass_geometry::draw(const rhi::command_buffer cmd, const common_resources& res,
                              const loader::scene_counters& counters, const draw_params& params)
{
    ZoneScoped;
    SCOPED_GPU_PASS(m_rhi, cmd, m_ctx, "V-buffer");

    const bool occlusion_cull_pass = params.flags & app::gpass_flags::hizb_cull;
    const bool use_mesh_shaders    = params.flags & app::gpass_flags::use_mesh_shaders;

    const rhi::barrier_stage_bits geometry_stage =
        use_mesh_shaders ? rhi::barrier_stage::mesh_shader : rhi::barrier_stage::vertex_shader;

    if (params.flags & app::gpass_flags::any_cull)
    {
        if (params.flags & app::gpass_flags::cull)
        {
            on_pre_draw(cmd);
        }

        cull_instances(cmd, res, counters, occlusion_cull_pass);
    }

    cull_meshlets(cmd, res, counters, use_mesh_shaders, occlusion_cull_pass);

    const loader::draw_buckets& draws = get_draw_buckets(counters, use_mesh_shaders);
    for (const u32 m_class : kDrawnMatClasses)
    {
        if (counters.tasks.counts[m_class] == 0)
        {
            continue;
        }

        const auto& render_pipeline = get_render_pipeline(m_pipelines, m_class, use_mesh_shaders);
        const auto push_constants =
            shader_types::DrawPushConstants {params.projection * params.view, draws.offsets[m_class], m_class};

        m_rhi.cmd_bind_pso(cmd, render_pipeline);
        m_rhi.cmd_push_constants(cmd, render_pipeline, &push_constants, sizeof(push_constants), 0);
        m_rhi.cmd_set_cull_mode(
            cmd, m_class == shader_constants::kMatClassOpaque ? rhi::cull_mode::back : rhi::cull_mode::none);

        draw_scene(cmd, res, render_pipeline, counters, m_class, use_mesh_shaders);
    }

    global_barrier(m_rhi,
                   cmd,
                   {.stages = rhi::barrier_stage::indirect | rhi::barrier_stage::compute_shader | geometry_stage,
                    .access = rhi::barrier_access::indirect_read | rhi::barrier_access::storage_read
                            | rhi::barrier_access::storage_write},
                   {.stages = rhi::barrier_stage::copy | rhi::barrier_stage::compute_shader,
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

void app::pass_geometry::build_hzb(const rhi::command_buffer cmd)
{
    ZoneScoped;
    SCOPED_GPU_PASS(m_rhi, cmd, m_ctx, "Build HiZB");

    if (!m_spd_counter.get_flag())
    {
        m_spd_counter.set_flag(true);
        app::zero_buffer(m_rhi, cmd, rhi::buffer {.id = m_spd_counter.value()});
    }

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
    bindings[1] = rhi::binding(rhi::buffer {.id = m_spd_counter.value()});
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

    const rhi::pipeline& patch_pass = m_pipelines[pso_id::dispatch_count_patch_pipeline];

    const rhi::binding bindings[] = {
        count_buffer,
    };

    m_rhi.cmd_bind_pso(cmd, patch_pass);
    m_rhi.cmd_push_bindings(cmd, patch_pass, std::span {bindings});
    m_rhi.cmd_dispatch(cmd, patch_pass, uvec3(1));
}

void app::pass_geometry::cull_instances(const rhi::command_buffer cmd, const common_resources& res,
                                        const loader::scene_counters& counters, const bool occlusion_cull) const
{
    ZoneScoped;
    SCOPED_GPU_PASS(m_rhi, cmd, m_ctx, "Cull instances");

    app::zero_buffer(m_rhi, cmd, task_count_buffer);

    descriptor_bindings bindings;
    bindings.bind_next(res.primitives);
    bindings.bind_next(res.instances);
    bindings.bind_next(res.materials);
    bindings.bind_next(task_count_buffer);
    bindings.bind_next(instance_visibility);
    bindings.bind_next(res.frame_cull_data_buffer().buffer);
    bindings.bind_next(task_commands);
    bindings.bind_next(rhi::binding(this->hizb.image, this->hizb.sampler), occlusion_cull);

    const rhi::pipeline& cull_pass =
        occlusion_cull ? m_pipelines[pso_id::instance_cull_late_pipeline] : m_pipelines[pso_id::instance_cull_pipeline];

    m_rhi.cmd_bind_pso(cmd, cull_pass);
    m_rhi.cmd_push_bindings(cmd, cull_pass, bindings.get());
    m_rhi.cmd_push_constants(cmd, cull_pass, &counters.tasks.offsets, sizeof(counters.tasks.offsets), 0);

    m_rhi.cmd_dispatch(cmd, cull_pass, {static_cast<u32>(counters.instances), 1, 1});

    global_barrier(m_rhi, cmd, kComputeWrite, kComputeReadWrite);
    patch_dispatch_count(cmd, task_count_buffer);

    global_barrier(m_rhi,
                   cmd,
                   kComputeWrite,
                   {.stages = rhi::barrier_stage::indirect | rhi::barrier_stage::compute_shader,
                    .access = rhi::barrier_access::indirect_read | rhi::barrier_access::storage_read});
}

void app::pass_geometry::cull_meshlets(const rhi::command_buffer cmd, const common_resources& res,
                                       const loader::scene_counters& counters, const bool mesh_pipeline,
                                       const bool occlusion_cull) const
{
    ZoneScoped;
    SCOPED_GPU_PASS(m_rhi, cmd, m_ctx, mesh_pipeline ? "Cull meshlets (mesh)" : "Cull meshlets (indexed)");

#if defined(__APPLE__)
    app::zero_buffer(m_rhi, cmd, draw_commands);
#endif
    app::zero_buffer(m_rhi, cmd, draw_count_buffer);

    descriptor_bindings bindings;
    bindings.bind_next(res.meshlets);
    bindings.bind_next(res.instances);
    bindings.bind_next(task_commands);
    bindings.bind_next(task_count_buffer);
    bindings.bind_next(res.frame_cull_data_buffer().buffer);
    bindings.bind_next(draw_count_buffer);
    bindings.bind_next(draw_commands);
    bindings.bind_next(meshlets_visibility);
    bindings.bind_next(rhi::binding(this->hizb.image, this->hizb.sampler), occlusion_cull);

    const loader::draw_buckets& draws = get_draw_buckets(counters, mesh_pipeline);
    for (const u32 m_class : kDrawnMatClasses)
    {
        if (counters.tasks.counts[m_class] == 0)
        {
            continue;
        }

        const rhi::pipeline& cull_pass = get_meshlet_cull_pipeline(m_pipelines, m_class, occlusion_cull, mesh_pipeline);

        const struct
        {
            u32 task_offset;
            u32 count_offset;
            u32 draw_offset;
        } pc {
            .task_offset  = counters.tasks.offsets[m_class],
            .count_offset = m_class,
            .draw_offset  = draws.offsets[m_class],
        };

        m_rhi.cmd_bind_pso(cmd, cull_pass);
        m_rhi.cmd_push_constants(cmd, cull_pass, &pc, sizeof(pc), 0);
        m_rhi.cmd_push_bindings(cmd, cull_pass, bindings.get());
        m_rhi.cmd_dispatch_indirect(cmd, task_count_buffer, m_class * sizeof(uvec4));
    }

    if (mesh_pipeline)
    {
        global_barrier(m_rhi, cmd, kComputeWrite, kComputeReadWrite);
        patch_dispatch_count(cmd, draw_count_buffer);
    }

    global_barrier(m_rhi,
                   cmd,
                   kComputeWrite,
                   {.stages = rhi::barrier_stage::indirect
                            | (mesh_pipeline ? rhi::barrier_stage::mesh_shader : rhi::barrier_stage::vertex_shader),
                    .access = rhi::barrier_access::indirect_read | rhi::barrier_access::storage_read});
}

void app::pass_geometry::draw_scene(const rhi::command_buffer cmd, const common_resources& res,
                                    const rhi::pipeline& pipeline, const loader::scene_counters& counters,
                                    const u32 material_class, const bool mesh_pipeline) const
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
    bindings.bind_at(draw_commands, shader_bindings::draw::kDrawBinding);
    bindings.bind_at(draw_count_buffer, shader_bindings::draw::kCountBinding, mesh_pipeline);

    m_rhi.cmd_push_bindings(cmd, pipeline, bindings.get());

    if (mesh_pipeline)
    {
        m_rhi.cmd_draw_mesh_indirect(cmd, draw_count_buffer, material_class * sizeof(uvec4), 1, 0);
    }
    else
    {
        const u32 max_commands    = counters.indexed_draws.counts[material_class];
        const u64 commands_offset = static_cast<u64>(counters.indexed_draws.offsets[material_class])
                                  * sizeof(shader_types::DrawIndexedIndirect);

        m_rhi.cmd_bind_index(cmd, res.index);
#if defined(__APPLE__)
        m_rhi.cmd_draw_indexed_indirect(
            cmd, draw_commands, commands_offset, max_commands, sizeof(shader_types::DrawIndexedIndirect));
#else
        m_rhi.cmd_draw_indexed_indirect_count(cmd,
                                              draw_commands,
                                              commands_offset,
                                              draw_count_buffer,
                                              material_class * sizeof(uvec4) + sizeof(uvec3),
                                              max_commands,
                                              sizeof(shader_types::DrawIndexedIndirect));
#endif
    }

    m_rhi.cmd_clear_draw_state(cmd);
}
