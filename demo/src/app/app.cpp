#include <app/app.hpp>
#include <app/envmap.hpp>
#include <app/gpu_upload_mgr.hpp>
#include <app/pso.hpp>
#include <app/render.hpp>
#include <camera_controller.hpp>
#include <core/containers/local_array.hpp>
#include <debug.hpp>
#include <events.hpp>
#include <glm/common.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <imgui/imwidgets.hpp>
#include <log.hpp>
#include <passes/pass_aa.hpp>
#include <passes/pass_dbg_frustum.hpp>
#include <passes/pass_geometry.hpp>
#include <passes/pass_light_resolve.hpp>
#include <passes/pass_post_process.hpp>
#include <passes/pass_present.hpp>
#include <render_settings.hpp>
#include <scene/components.hpp>
#include <scene/entity.hpp>
#include <scene/loader.hpp>
#include <scene/mesh_load.hpp>
#include <scene/scene.hpp>
#include <tracy/Tracy.hpp>
#include <types.hpp>
#include <utils.hpp>
#include <window.hpp>

#include <imgui.h>
#include <implot.h>

#define EDITOR 1

#define RESULT_EXIT_IF_FAILED(result)                                       \
    if (!result) [[unlikely]]                                               \
    {                                                                       \
        LOG_CRITICAL("exiting due to a critical error: {}", result.message) \
        return 1;                                                           \
    }

namespace
{
    REGISTER_ENUM(debug_mode, shaded, lit, lit_diffuse, lit_ambient, lit_specular, uv, normal, tangent, depth, velocity,
                  world_pos, color, metallic, roughness, albedo_texture, normal_texture, orm_texture, triangle_id,
                  meshlet_id, instance_id, triangle_face, index_size_bytes);

    struct dt_history
    {
        f64 cpu;
        f64 gpu;
    };

    struct frames_tracker
    {
        struct frame_data
        {
            u64 fence_wait                     = 0;
            rhi::fence fence                   = rhi::null_fence;
            rhi::command_buffer command_buffer = rhi::null_command_buffer;
        };

        u32 frame_index = 0;
        u32 frame_count = 0;
        core::heap_array<frame_data> frame_data;

        void next_frame()
        {
            frame_index = (frame_index + 1) % frame_data.size();
            ++frame_count;
        }

        [[nodiscard]] rhi::fence_submit_info get_frame_signal_info() const noexcept
        {
            return rhi::fence_submit_info {
                .fence = get_frame_fence(),
                .value = get_next_frame_fence_value(),
            };
        }

        [[nodiscard]] rhi::fence get_frame_fence() const noexcept { return frame_data[frame_index].fence; }

        [[nodiscard]] u64 get_frame_fence_value() const noexcept { return frame_data[frame_index].fence_wait; }

        [[nodiscard]] auto& get_frame_data() noexcept { return frame_data[frame_index]; }

        [[nodiscard]] u64 get_next_frame_fence_value() const noexcept { return frame_data[frame_index].fence_wait + 1; }

        [[nodiscard]] rhi::command_buffer get_frame_command_buffer() const noexcept
        {
            return frame_data[frame_index].command_buffer;
        }

        template<typename Func>
        void submit(Func&& func)
        {
            std::invoke(func, get_frame_command_buffer());
        }

        void shutdown(const rhi::impl& rhi, const rhi::context ctx)
        {
            for (auto& frame : frame_data)
            {
                rhi.destroy_fence(ctx, frame.fence);
                rhi.destroy_command_buffer(ctx, frame.command_buffer);
            }
        }

        void init(const rhi::impl& rhi, const rhi::context ctx, const u32 frames_in_flight)
        {
            frame_data.resize(frames_in_flight);
            for (auto& frame : frame_data)
            {
                frame.fence          = *rhi.create_fence(ctx, 0);
                frame.command_buffer = *rhi.create_command_buffer(ctx, rhi::queue_kind::gfx);
            }
        }
    };

    void build_frustum(shader_types::FrameCullData& data, const glm::mat4& iproj, const glm::mat4& iview)
    {
        ZoneScoped;

        data.view          = iview;
        data.p00           = iproj[0][0];
        data.p11           = iproj[1][1];
        data.lod_threshold = 2.0F / (data.viewport_size.y * glm::abs(data.p11));

        auto t_pv = glm::transpose(iproj);

        auto plane = [&](const vec4 eq)
        {
            return eq / glm::length(vec3(eq));
        };

        const vec4 hor_plane = plane(t_pv[3] + t_pv[0]);
        const vec4 ver_plane = plane(t_pv[3] + t_pv[1]);

        data.frustum[0] = hor_plane.x;
        data.frustum[1] = hor_plane.z;

        data.frustum[2] = glm::abs(ver_plane.y);
        data.frustum[3] = ver_plane.z;

        const auto w = t_pv[2].w;
        const auto z = glm::max(t_pv[2].z, 1e-9F);

        data.frustum[4] = w - z;
        data.frustum[5] = w / z;
    }

    template<typename T>
    T get_random(const T min, const T max)
    {
        ZoneScoped;
        return min + static_cast<T>(static_cast<f64>(rand() * (max - min)) / static_cast<f64>(RAND_MAX));
    }

    core::heap_array<u32> resolve_meshlet_indices(loader::scene_data& scene)
    {
        ZoneScoped;

        u32 base_index = 0;
        core::heap_array<u32> result;

        auto load = [](const u32* data, const u32 byte_offset) -> u32
        {
            return data[byte_offset / 4];
        };

        auto load_u8 = [](const u32* data, const u32 byte_offset) -> u32
        {
            return (data[(byte_offset & ~3u) / 4] >> ((byte_offset & 3u) * 8u)) & 0xFFu;
        };

        auto meshlet_read_vertex = [&](const u32* meshlet_data, const u32 addr, const u32 idx_size_bytes)
        {
            const u32 word = load(meshlet_data, addr & ~3u);
            const u32 mask = static_cast<u32>((1ull << (idx_size_bytes * 8)) - 1);
            return (word >> ((addr & 3u) * 8)) & mask;
        };

        const u32* data = reinterpret_cast<const u32*>(scene.meshlets_data.data());

        for (auto& meshlet : scene.meshlets)
        {
            meshlet.index_offset = base_index;
            base_index += meshlet.triangles_count() * 3;

            const u32 index_size_bytes = meshlet.index_size_bytes;
            const u32 m_base_index     = meshlet.data_offset + meshlet.vertices_count() * index_size_bytes;

            for (u32 i = 0; i < meshlet.triangles_count(); ++i)
            {
                const u32 iid = m_base_index + i * 3;

                result.emplace_back() = meshlet_read_vertex(
                    data, meshlet.data_offset + load_u8(data, iid + 0) * index_size_bytes, index_size_bytes);
                result.emplace_back() = meshlet_read_vertex(
                    data, meshlet.data_offset + load_u8(data, iid + 1) * index_size_bytes, index_size_bytes);
                result.emplace_back() = meshlet_read_vertex(
                    data, meshlet.data_offset + load_u8(data, iid + 2) * index_size_bytes, index_size_bytes);
            }
        }

        return result;
    }

    loader::scene_data populate_scene(const u32 draw_count, const core::heap_array<mesh::raw_mesh>& primitives,
                                      scene& scene)
    {
        ZoneScoped;

        const u32 kVolumeItemsPerSide = std::lroundl(std::cbrt(draw_count));

        loader::scene_data data;
        core::heap_array<loader::prim_layout> layouts(primitives.size());

        u64 total_vertices = 0;
        u64 total_meshlets = 0;
        u64 total_payload  = 0;
        for (u32 p = 0; p < primitives.size(); ++p)
        {
            auto& layout         = layouts[p];
            layout.prim_index    = p;
            layout.vertex_offset = total_vertices;

            total_vertices += primitives[p].raw_vertices.size();

            for (u32 i = 0; i < primitives[p].lod_count; ++i)
            {
                const auto& lod     = primitives[p].lod_array[i];
                layout.lod_array[i] = {
                    .meshlet_offset      = total_meshlets,
                    .meshlet_data_offset = total_payload,
                };

                total_meshlets += lod.raw_meshlets.size();
                total_payload += lod.raw_meshlets_payload.size();
            }
        }

        data.instances.resize(draw_count);
        data.materials.resize(draw_count);
        data.vertices.resize(total_vertices);
        data.meshlets.resize(total_meshlets);
        data.meshlets_data.resize(total_payload);
        data.primitives.resize(primitives.size());

        for (u32 i = 0; i < primitives.size(); ++i)
        {
            loader::encode_raw_mesh(data, primitives[i], layouts[i]);
        }

        data.counters.instances  = draw_count;
        data.counters.meshlets   = data.meshlets.size();
        data.counters.vertices   = data.vertices.size();
        data.counters.primitives = data.primitives.size();
        data.counters.materials  = data.materials.size();

        for (u32 i = 0; i < draw_count; ++i)
        {
            ZoneScopedN("create models within the scene");

            const u32 id_random = get_random<i32>(0, primitives.size() - 1);

            auto entity = scene.create_entity();
            entity.add_component<id_component>();

            auto& instance = data.instances[i];
            vec3 position  = {
                i % kVolumeItemsPerSide,
                (i / kVolumeItemsPerSide) % kVolumeItemsPerSide,
                i / (kVolumeItemsPerSide * kVolumeItemsPerSide),
            };

            position *= vec3(1.5F);

#if 0
            constexpr f32 kDensityInverse = 7.5F;
            position *= vec3(get_random<f32>(-kDensityInverse, kDensityInverse),
                             get_random<f32>(-kDensityInverse, kDensityInverse),
                             get_random<f32>(-kDensityInverse, kDensityInverse));

            instance.pos_and_scale = {position, get_random<f32>(0.75F, 10.0F)};
            instance.rotation_quat =
                glm::quat(vec3(get_random<f32>(-180, 180), get_random<f32>(-180, 180), get_random<f32>(-180, 180)));
#else
            instance.pos_and_scale = {position, 1.0};
            instance.rotation_quat = glm::quat(vec3());
#endif

            instance.material_index    = i;
            instance.visibility_offset = data.counters.max_onscreen_meshlets;
            instance.mesh_data_index   = layouts[id_random].prim_index;
            instance.base_vertex       = data.primitives[id_random].base_vertex;

            auto& material          = data.materials[i];
            material.material_class = shader_constants::kMatClassOpaque;
            material.diffuse_factor = vec4(1.0F, 0.0F, 0.0F, 1.0);

            const f32 kMixMax = static_cast<f32>(kVolumeItemsPerSide) - 1;
            material.met_roughness_factor.g =
                glm::mix(0.0F, 1.0F, static_cast<f32>((i / kVolumeItemsPerSide) % kVolumeItemsPerSide) / kMixMax);
            material.met_roughness_factor.b = glm::mix(0.0F, 1.0F, static_cast<f32>(i % kVolumeItemsPerSide) / kMixMax);

            data.counters.max_onscreen_triangles += loader::get_max_lod_tris(primitives[id_random]);
            data.counters.max_onscreen_meshlets += loader::get_max_lod_meshlets(data.primitives[id_random]);
        }

        loader::build_draw_buckets(data);
        return data;
    }

    void draw_frame_times(const dt_history* data, const u32 count, const u32 offset)
    {
        f64 cpu_avg = 0.0, gpu_avg = 0.0;
        f64vec2 y_axis_range = vec2(kF32Max, 0.0F);

        for (int i = 0; i < count; ++i)
        {
            cpu_avg += data[i].cpu;
            gpu_avg += data[i].gpu;

            y_axis_range.x = std::min({y_axis_range.x, data[i].cpu, data[i].gpu});
            y_axis_range.y = std::max({y_axis_range.y, data[i].cpu, data[i].gpu});
        }
        if (count > 0)
        {
            cpu_avg /= count;
            gpu_avg /= count;
        }

        if (ImPlot::BeginPlot("Frame times", ImVec2(-1, 200)))
        {
            ImPlot::SetupAxes("frame", "ms", ImPlotAxisFlags_NoTickLabels, ImPlotAxisFlags_None);
            ImPlot::SetupAxisLimits(ImAxis_X1, 0, count - 1, ImPlotCond_Always);
            ImPlot::SetupAxisLimits(ImAxis_Y1, y_axis_range.x - 1.0F, y_axis_range.y + 1.0F, ImPlotCond_Always);
            ImPlot::SetupLegend(ImPlotLocation_NorthWest);

            ImPlotSpec spec;
            spec.Offset = offset;
            spec.Stride = sizeof(data[0]);

            ImPlot::PlotLine(core::stack_string::make_formatted("CPU (avg %.2f ms)###cpu", cpu_avg).c_str(),
                             &data[0].cpu,
                             count,
                             1.0,
                             0.0,
                             spec);

            ImPlot::PlotLine(core::stack_string::make_formatted("GPU (avg %.2f ms)###gpu", gpu_avg).c_str(),
                             &data[0].gpu,
                             count,
                             1.0,
                             0.0,
                             spec);

            ImPlot::EndPlot();
        }
    }
}

// dumb order of initialization issue here, but what can u do
// this function was only supposed to actually create the renderer, but now it will also apply some CLI args
static rhi::impl load_rhi(const app::argv_handler& args)
{
    ZoneScoped;

    if (const auto ll = args.read_numeric("--log_level", -1); ll != -1)
    {
        logging::s_instance->set_log_level(static_cast<quill::LogLevel>(ll));
    }

    const bool use_dx12 = args.has_option("--use_dx12");

#if GDR_ENABLE_DX12_BACKEND
    return use_dx12 ? rhi::create_for_d3d12() : rhi::create_for_vk();
#else
    return rhi::create_for_vk();
#endif
}

static rhi::instance_desc get_instance_desc(const app::argv_handler& args)
{
    auto features_table = rhi::rendering_features_table()
#if !defined(__APPLE__)
                              .require(rhi::feature_flag::sampler_min_max)
#endif
                              .request(rhi::feature_flag::mesh_shading);

#if defined(NDEBUG)
    if (args.has_option("--validation", false))
#else
    if (args.has_option("--validation", true))
#endif
    {
        features_table.request(rhi::feature_flag::validation);
    }

    if (args.has_option("--labels", true))
    {
        features_table.request(rhi::feature_flag::debug_labels);
    }

    return rhi::instance_desc {
        .app_name        = "GDR",
        .device_name     = args.read_string("--device"),
        .device_features = features_table,
    };
}

static window create_app_window()
{
    return window {
        "GDR", {.position = {50, 50}, .fullscreen = false}
    };
}

app::instance::instance(const int argc, char* argv[])
    : m_window(create_app_window())
    , m_args(argc, argv)
    , m_rhi(load_rhi(m_args))
    , m_events_queue(m_window)
{
}

int app::instance::run()
{
    if (m_args.argc() < 2)
    {
        LOG_ERROR("No arguments specified, forgot to pass gltf scene?");
        return -1;
    }

    const bool wait_for_debugger = m_args.has_option("--wait_for_debugger");
    while (wait_for_debugger && !debug::is_debugger_present())
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        LOG_INFO("Blocked waiting for the debugger");
    }

    auto context = m_rhi.create_context(m_window, get_instance_desc(m_args));
    RESULT_EXIT_IF_FAILED(context);

    constexpr auto kFramesInFlight     = 2;
    constexpr auto kRequestImagesCount = 4;
    constexpr auto kSwapchainVsync     = false;
    constexpr auto kSwapchainFormat    = rhi::image_format::r8g8b8a8un;

    rhi::create_swapchain_info create_swapchain_info {
        .size                 = m_window.get_size_in_px(),
        .request_images_count = kRequestImagesCount,
        .format               = kSwapchainFormat,
        .vsync                = kSwapchainVsync,
    };

    auto swapchain = m_rhi.create_swapchain(*context, create_swapchain_info);
    RESULT_EXIT_IF_FAILED(swapchain);

#if EDITOR
    auto imgui_context = m_rhi.imgui_create_context(
        *context, m_window, app::pass_post_process::kOutputFormat, *m_rhi.query_swapchain_images_count(*swapchain));
    RESULT_EXIT_IF_FAILED(imgui_context);
#endif

    const auto str = core::stack_string::make_formatted("GDR [%s]", m_rhi.name);
    SDL_SetWindowTitle(m_window.get_native_handle().window, str.c_str());

    // test scene stuff
    loader::scene_data scene_data;

    const int instance_count = m_args.read_numeric("--instances");
    const int first_instance = m_args.get_positional_args_start();
    auto env_map             = m_args.read_string<fs::path_string>("--skymap");

    assert2(instance_count == 0 || first_instance > 0);

    scene client_scene;
    if (instance_count > 0 && first_instance > 0)
    {
        core::heap_array<mesh::raw_mesh> meshes;
        for (int i = first_instance; i < m_args.argc(); ++i)
        {
            auto ctx = loader::load_meshes(m_args.argv()[i]);
            if (!ctx)
            {
                continue;
            }

            meshes.append(ctx->primitives);
        }

        scene_data = populate_scene(instance_count, meshes, client_scene);
    }
    else
    {
        ZoneScopedN("loader::load_scene");
        scene_data = *loader::load_scene(m_args.argv()[first_instance], client_scene);
    }
    core::local_array<rhi::image> textures;
    core::local_array<rhi::bindless_set_write_info> updates;

    gpu_upload_mgr upload_mgr(m_rhi, *context, 128_MB);

    for (u32 i = 0; i < scene_data.textures.size(); ++i)
    {
        const auto handle = upload_mgr.create_texture(scene_data.textures[i]);
        textures.emplace_back(handle);
        updates.push_back(rhi::bindless_set_write_info {.dst = handle, .index = i + 1});
    }

    const auto meshlets_indices_lookup = resolve_meshlet_indices(scene_data);
    common_resources resources(m_rhi,
                               *context,
                               scene_data.counters,
                               meshlets_indices_lookup.size(),
                               scene_data.meshlets_data.size(),
                               kFramesInFlight);

    pso_data pipelines;
    pipelines.load(m_rhi, *context, resources.bindless_textures);

    pso_watcher watcher(pipelines, m_rhi, *context, resources.bindless_textures);

    app::pass_present present_pass(m_rhi, *context);
    app::pass_light_resolve lpass(m_rhi, *context, m_window.get_size_in_px());
    app::pass_geometry gpass(m_rhi, pipelines, *context, scene_data.counters, m_window.get_size_in_px());

    app::pass_aa aa_pass(m_rhi, pipelines, *context, m_window.get_size_in_px(), m_window.get_size_in_px());
    app::pass_post_process pp_pass(m_rhi, *context, m_window.get_size_in_px());

    app::pass_dbg_frustum dbg_frustum_pass(m_rhi, pipelines, *context);

    m_rhi.update_bindless_set(*context, resources.bindless_textures, std::span {updates});
    upload_mgr.submit(resources.vertex, scene_data.vertices.data(), scene_data.vertices.size());
    upload_mgr.submit(resources.index, meshlets_indices_lookup.data(), meshlets_indices_lookup.size());
    upload_mgr.submit(resources.meshlets, scene_data.meshlets.data(), scene_data.meshlets.size());
    upload_mgr.submit(resources.instances, scene_data.instances.data(), scene_data.instances.size());
    upload_mgr.submit(resources.materials, scene_data.materials.data(), scene_data.materials.size());
    upload_mgr.submit(resources.primitives, scene_data.primitives.data(), scene_data.primitives.size());
    upload_mgr.submit(resources.meshlets_payload, scene_data.meshlets_data.data(), scene_data.meshlets_data.size());

    app::envmap envmap {
        m_rhi,
        *context,
        rhi::image_format::r16g16b16a16sf,
        {.env_resolution = 1024, .brdf_lut_resolution = 512, .prefilter_resolution = 128, .irradiance_resolution = 32}
    };

    bool exit                   = false;
    bool mesh_shading_supported = *m_rhi.query_feature_support(*context, rhi::feature_flag::mesh_shading);

    m_events_queue.add_watcher(
        event_type::request_close,
        [](auto&, void* user_data)
        {
            *static_cast<bool*>(user_data) = true;
        },
        &exit);

    m_events_queue.add_watcher(
        event_type::key_pressed,
        [](const event_payload& payload, void* user_data)
        {
            if (payload.keyboard.key == keycode::sc_escape)
            {
                *static_cast<bool*>(user_data) = true;
            }
        },
        &exit);

    struct resize_context
    {
        rhi::impl& rhi;
        rhi::context& context;
        rhi::swapchain& swapchain;

        app::pass_aa& aa_pass;
        app::pass_geometry& gpass;
        app::pass_light_resolve& lpass;
        app::pass_post_process& pp_pass;
    } resize_ctx(m_rhi,
                 *context,
                 *swapchain,

                 aa_pass,
                 gpass,
                 lpass,
                 pp_pass);

    m_events_queue.add_watcher(
        event_type::window_size_changed,
        +[](const event_payload& payload, void* user_data)
        {
            auto& ctx = *static_cast<resize_context*>(user_data);

            ctx.rhi.device_wait_idle(ctx.context);

            const rhi::create_swapchain_info update_swapchain_info {
                .size                 = payload.window.size_px,
                .request_images_count = kRequestImagesCount,
                .format               = kSwapchainFormat,
                .vsync                = kSwapchainVsync,
            };

            ctx.swapchain = *ctx.rhi.resize_swapchain(ctx.context, ctx.swapchain, update_swapchain_info);

            ctx.lpass.on_render_size_changed(payload.window.size_px);
            ctx.gpass.on_render_size_changed(payload.window.size_px);
            ctx.pp_pass.on_display_size_changed(payload.window.size_px);
            ctx.aa_pass.on_render_display_size_changed(payload.window.size_px, payload.window.size_px);
        },
        &resize_ctx);

    entity camera = client_scene.empty();
    if (const auto loaded_camera = client_scene.get_view<entt::entity, camera_component>().front();
        loaded_camera != entt::null)
    {
        camera = client_scene.create_ref(loaded_camera);
    }

    entity editor_camera = client_scene.create_entity();
    editor_camera.add_component<id_component>(DEBUG_ONLY(id_component("editor camera")));
    editor_camera.add_component<transform_component>(transform_component {vec3(0, 1, 5), 1.0F, glm::quat()});
    editor_camera.add_component<camera_component>(camera_component {
        .near_plane     = 0.01F,
        .aspect_ratio   = 16.0F / 9.0F,
        .horizontal_fov = glm::radians(60.0F),
    });

    if (!camera)
    {
        camera = editor_camera;
    }

    entity sun = client_scene.empty();
    if (const auto loaded_sun = client_scene.get_view<entt::entity, directional_light_component>().front();
        loaded_sun != entt::null)
    {
        sun = client_scene.create_ref(loaded_sun);
    }
    else
    {
        sun = client_scene.create_entity();
        sun.add_component<id_component>(DEBUG_ONLY(id_component("sun")));
        sun.add_component<directional_light_component>(vec3(1), 5500.0F);

        auto& t    = sun.emplace_component<transform_component>();
        t.rotation = glm::quat(vec3(0, 1, 0));
    }

    sun.get_component<transform_component>().rotation = glm::quat(glm::radians(m_args.read_vec3(
        "--sun_direction", glm::degrees(glm::eulerAngles(sun.get_component<transform_component>().rotation)))));

    camera.get_component<transform_component>().rotation = glm::quat(glm::radians(m_args.read_vec3(
        "--camera_direction", glm::degrees(glm::eulerAngles(camera.get_component<transform_component>().rotation)))));

    camera.get_component<transform_component>().position =
        m_args.read_vec3("--camera_position", camera.get_component<transform_component>().position);

    render_settings client_render_settings;

    glm::mat4 camera_proj;
    glm::mat4 camera_proj_jittered;

    glm::mat4 camera_view;
    glm::mat4 debug_camera_view;
    glm::mat4 mv_pref_frame_view_proj;

    auto draw_debug_mode = debug_mode::shaded;

    u32 imguizmo_op                              = 0;
    constexpr ImGuizmo::OPERATION imguizmo_ops[] = {
        ImGuizmo::OPERATION::TRANSLATE, ImGuizmo::OPERATION::ROTATE, ImGuizmo::OPERATION::SCALE};

    f32 camera_exposure        = 10.0F;
    f32 envmap_compensation_ev = 0.0f;
    f32 envmap_intensity       = 1250.0f;

    bool async_present            = true;
    bool fsr_aa_reset             = false;
    bool freeze_cull_data         = false;
    bool enable_meshlets_pipeline = mesh_shading_supported;

    u32 tracy_meshlets_current_section    = 0;
    auto tracy_meshlets_on_section_change = [&]
    {
        if (tracy_meshlets_current_section)
        {
            TracySectionLeave(tracy_meshlets_current_section);
        }

        tracy_meshlets_current_section = TracySectionEnter(enable_meshlets_pipeline ? "MS PIPELINE" : "VS PIPELINE");
    };
    tracy_meshlets_on_section_change();

    aa_backend aa_mode = aa_pass.get_current_backend();

    struct keyboard_controls_context
    {
        bool& fsr_aa_reset;
        bool& freeze_cull_data;
        bool& enable_meshlets_pipeline;

        u32& imguizmo_op;
        debug_mode& draw_debug_mode;
    } keyboard_controls_ctx(fsr_aa_reset, freeze_cull_data, enable_meshlets_pipeline, imguizmo_op, draw_debug_mode);

    m_events_queue.add_watcher(
        event_type::key_pressed,
        [](const event_payload& payload, void* user_data)
        {
            if (payload.keyboard.key == keycode::m)
            {
                bool& var = static_cast<keyboard_controls_context*>(user_data)->enable_meshlets_pipeline;
                var       = !var;

                LOG_INFO("Mesh shading is now: {}", var ? "enabled" : "disabled");
            }

            if (payload.keyboard.key == keycode::r)
            {
                bool& var = static_cast<keyboard_controls_context*>(user_data)->fsr_aa_reset;
                var       = true;
                LOG_INFO("FSR reset");
            }

            if (payload.keyboard.key == keycode::f)
            {
                bool& var = static_cast<keyboard_controls_context*>(user_data)->freeze_cull_data;
                var       = !var;

                LOG_INFO("Freeze cull data is now: {}", var ? "enabled" : "disabled");
            }
            if (payload.keyboard.key == keycode::sc_up)
            {
                debug_mode& var = static_cast<keyboard_controls_context*>(user_data)->draw_debug_mode;
                var             = static_cast<debug_mode>(core::min(
                    static_cast<u32>(var) + 1, static_cast<u32>(reflection::get_enum_values_count<debug_mode>() - 1)));

                LOG_INFO("New debug view mode: {}", reflection::get_enum_name_at<debug_mode>(static_cast<u32>(var)));
            }
            if (payload.keyboard.key == keycode::sc_down)
            {
                debug_mode& var = static_cast<keyboard_controls_context*>(user_data)->draw_debug_mode;
                var             = static_cast<debug_mode>(core::max(static_cast<u32>(var), 1U) - 1);

                LOG_INFO("New debug view mode: {}", reflection::get_enum_name_at<debug_mode>(static_cast<u32>(var)));
            }
            if (payload.keyboard.key == keycode::sc_space
                && static_cast<keyboard_controls_context*>(user_data)->freeze_cull_data)
            {
                auto& var = static_cast<keyboard_controls_context*>(user_data)->imguizmo_op;
                ++var;
            }
        },
        &keyboard_controls_ctx);

    auto get_time = []<typename T = f64>()
    {
        return static_cast<T>(SDL_GetPerformanceCounter()) / static_cast<T>(SDL_GetPerformanceFrequency());
    };

    camera_controller controller(m_events_queue, camera);

    frames_tracker tracker;
    tracker.init(m_rhi, *context, kFramesInFlight);

    {
        ZoneScopedN("app.instance.run.preload");
        auto fence = *m_rhi.create_fence(*context, 0);
        auto cmd   = *m_rhi.create_command_buffer(*context, rhi::queue_kind::gfx);

        m_rhi.cmd_begin_recording(cmd);
        m_rhi.cmd_debug_label_begin(cmd, *context, {.label = "Preload"});
        envmap.init(cmd, pipelines);
        if (!env_map.empty())
        {
            envmap.load(cmd, pipelines, upload_mgr, env_map);
        }
        m_rhi.cmd_debug_label_end(cmd, *context);
        m_rhi.cmd_end_recording(cmd);

        const rhi::fence_submit_info signals[] = {
            {.fence = fence, .value = 1}
        };

        const rhi::submit_info submit_info {
            .signals         = signals,
            .command_buffers = {&cmd, 1},
        };
        m_rhi.submit(*context, *m_rhi.query_queue(*context, rhi::queue_kind::gfx), submit_info);
        m_rhi.fence_wait_for_value(*context, fence, 1);
        m_rhi.destroy_fence(*context, fence);
        m_rhi.destroy_command_buffer(*context, cmd);
    }

    struct per_frame_query_data
    {
        rhi::query frame_time_query;
        mapped_buffer readback;
    };

    per_frame_query_data per_frame_queries[kFramesInFlight];
    f64 time_freq = *m_rhi.query_timestamp_period(*context);

    for (auto& query : per_frame_queries)
    {
        query.frame_time_query = *m_rhi.create_query(*context, {.kind = rhi::query_kind::timestamp, .size = 256});
        query.readback         = mapped_buffer::create(m_rhi, *context, 16_KB, rhi::buffer_usage::copy_dst);
    }

    constexpr u32 kDtHistoryFrames = 256;
    std::array<dt_history, kDtHistoryFrames> dt_history;

    f64 last_frame_time = get_time();
    auto render_loop    = [&]()
    {
        ZoneScopedN("app.instance.run.render_loop");
        const f64 current_time = get_time();
        const f64 cpu_dt       = current_time - last_frame_time;

        last_frame_time = current_time;

        auto& camera_transform = camera.get_component<transform_component>();
        auto& camera_data      = camera.get_component<camera_component>();
        controller.update(static_cast<f32>(cpu_dt));

        watcher.poll();

        if (aa_mode != aa_pass.get_current_backend())
        {
            m_rhi.device_wait_idle(*context);
            aa_mode = aa_pass.change_backend(aa_mode);
            return;
        }

        tracker.next_frame();
        resources.next_frame();

        m_rhi.fence_wait_for_value(*context, tracker.get_frame_fence(), tracker.get_frame_fence_value());

        const auto frame_image = m_rhi.acquire_next_swapchain_image(*context, *swapchain);
        if (!frame_image)
        {
            return;
        }

        f64 gpu_dt        = 0.0;
        auto& frame_query = per_frame_queries[tracker.frame_index];

        if (tracker.frame_count > kFramesInFlight)
        {
            const auto* prev_frame_timing = static_cast<const rhi::query_info_timestamp*>(frame_query.readback.mapped);
            gpu_dt = time_freq * static_cast<f64>(prev_frame_timing[1].time - prev_frame_timing[0].time) / 1e6;
        }
        dt_history[(tracker.frame_count - 1) % kDtHistoryFrames] = {.cpu = cpu_dt * 1000.0F, .gpu = gpu_dt};

        tracker.submit(
            [&](const rhi::command_buffer buffer)
            {
                ZoneScopedN("main.m_renderer.submit");

                m_rhi.cmd_begin_recording(buffer);
                m_rhi.cmd_debug_label_begin(buffer, *context, {.label = "Frame"});
                m_rhi.cmd_query_write_time(buffer, frame_query.frame_time_query, 0);

                auto& frame_cull_data_buffer = resources.frame_cull_data_buffer();
                if (!freeze_cull_data)
                {
                    auto projection = client_render_settings.render_distance > 0
                                        ? camera_data.get_projection_matrix(client_render_settings.render_distance)
                                        : camera_data.get_projection_matrix();

                    auto view = camera_component::get_view_matrix(camera_transform.position, camera_transform.rotation);
                    debug_camera_view = view;

                    shader_types::FrameCullData fcd {.pyramid_size  = gpass.hizb.base_size,
                                                     .viewport_size = m_window.get_size_in_px(),
                                                     .draw_count    = static_cast<u32>(scene_data.counters.instances),
                                                     .flags         = client_render_settings.flags};
                    build_frustum(fcd, projection, view);
                    (*static_cast<shader_types::FrameCullData*>(frame_cull_data_buffer.mapped)) = fcd;
                }
                else
                {
                    static_cast<shader_types::FrameCullData*>(frame_cull_data_buffer.mapped)->view = debug_camera_view;
                    static_cast<shader_types::FrameCullData*>(frame_cull_data_buffer.mapped)->flags =
                        client_render_settings.flags;
                }

                camera_proj = camera_data.get_projection_matrix();
                camera_view = camera_component::get_view_matrix(camera_transform.position, camera_transform.rotation);

                auto& sun_transform = sun.get_component<transform_component>();
                auto& sun_data      = sun.get_component<directional_light_component>();

                auto sun_direction = glm::normalize(glm::mat3_cast(sun_transform.rotation) * vec3(0, 0, 1));

                auto& world_data_buffer                                                 = resources.world_data_buffer();
                (*static_cast<shader_types::FrameWorldData*>(world_data_buffer.mapped)) = shader_types::FrameWorldData {
                    .sun_color         = {sun_data.rgb_color, sun_data.intensity},
                    .camera_pos        = camera_transform.position,
                    .debug_mode        = static_cast<u32>(draw_debug_mode),
                    .sun_direction     = sun_direction,
                    .camera_exposure   = camera_exposure,
                    .envmap_scale      = envmap_intensity * glm::exp2(envmap_compensation_ev),
                    .render_resolution = m_window.get_size_in_px(),
                };

                aa_pass.next_jitter();
                camera_proj_jittered = aa_pass.get_jittered_matrix(camera_proj);

                auto& motion_vectors_buffer = resources.motion_vector_data_buffer();
                (*static_cast<shader_types::MotionVectorsData*>(motion_vectors_buffer.mapped)) =
                    shader_types::MotionVectorsData {
                        .inv_frame_vp  = glm::inverse(camera_proj_jittered * camera_view),
                        .this_frame_vp = camera_proj * camera_view,
                        .prev_frame_vp = mv_pref_frame_view_proj,
                    };
                mv_pref_frame_view_proj = camera_proj * camera_view;

                gpass.draw(
                    buffer,
                    resources,
                    scene_data.counters,
                    pass_geometry::draw_params {
                        .view       = freeze_cull_data ? debug_camera_view : camera_view,
                        .projection = camera_proj_jittered,
                        .flags = enable_meshlets_pipeline ? gpass_flags::pre_hizb_mesh : gpass_flags::pre_hizb_indexed,
                    });

                if (freeze_cull_data)
                {
                    gpass.draw(buffer,
                               resources,
                               scene_data.counters,
                               pass_geometry::draw_params {
                                   .view       = camera_view,
                                   .projection = camera_proj_jittered,
                                   .flags      = (enable_meshlets_pipeline ? gpass_flags::pre_hizb_mesh
                                                                           : gpass_flags::pre_hizb_indexed)
                                          & ~gpass_flags::build_hizb,
                               });
                }

                gpass.draw(buffer,
                           resources,
                           scene_data.counters,
                           pass_geometry::draw_params {
                               .view       = camera_view,
                               .projection = camera_proj_jittered,
                               .flags      = enable_meshlets_pipeline ? gpass_flags::post_hizb_mesh
                                                                      : gpass_flags::post_hizb_indexed,
                           });

                pass_light_resolve::draw_params light_params {
                    .color         = gpass.v_buffer,
                    .depth         = gpass.depth,
                    .indices       = resources.index,
                    .pipeline      = enable_meshlets_pipeline ? pipelines[pso_id::mesh_resolve_pipeline]
                                                              : pipelines[pso_id::vert_resolve_pipeline],
                    .brdf_lookup   = envmap.get_lut_descriptor_info(),
                    .env_cube      = envmap.get_cube_descriptor_info(),
                    .env_conv      = envmap.get_conv_descriptor_info(),
                    .env_prefilter = envmap.get_pref_descriptor_info(),
                    .view          = camera_view,
                    .projection    = camera_proj_jittered,
                };
                lpass.draw(buffer, resources, light_params);

                const pass_aa::fsr_params fsr_params {
                    .mv_matrices = resources.motion_vector_data_buffer().buffer,
                    .ffx_upscale =
                        {
                                      .reset            = fsr_aa_reset,
                                      .reverse_z        = true,
                                      .enable_sharpness = true,
                                      .sharpness        = 1.0F,

                                      .dt_ms              = static_cast<f32>(cpu_dt * 1000.0F),
                                      .camera_far_plane   = kF32Max,
                                      .camera_near_plane  = camera_data.near_plane,
                                      .camera_fov_radians = camera_data.horizontal_fov,
                                      },
                };

                pass_aa::draw_params params {
                    .color = lpass.output,
                    .depth = gpass.depth,
                };

                switch (aa_pass.get_current_backend())
                {
                case aa_backend::fsr :
                    params.params.ffx = fsr_params;
                    break;
                case aa_backend::fxaa :
                    params.params.fxaa = {.camera_near = camera_data.near_plane};
                    break;
                default :
                    break;
                }

                fsr_aa_reset = false;
                aa_pass.draw(buffer, params);

                bool respect_tonemap_choice =
                    draw_debug_mode == debug_mode::shaded || draw_debug_mode == debug_mode::lit
                    || draw_debug_mode == debug_mode::lit_ambient || draw_debug_mode == debug_mode::lit_diffuse
                    || draw_debug_mode == debug_mode::lit_specular;

                pass_post_process::draw_params post_params {
                    .color    = aa_pass.output,
                    .pipeline = respect_tonemap_choice ? pipelines[pso_id::tonemap_neutral_pipeline]
                                                       : pipelines[pso_id::tonemap_passthrough_pipeline],
                };

                pp_pass.draw(buffer, post_params);

                if (freeze_cull_data)
                {
                    dbg_frustum_pass.draw(buffer,
                                          app::pass_dbg_frustum::draw_params {
                                              .cull_data = frame_cull_data_buffer.buffer,
                                              .depth     = gpass.depth,
                                              .output    = pp_pass.output,
                                              .viewport  = m_window.get_size_in_px(),
                                              .camera_vp = camera_proj * camera_view,
                                          });
                }

#if EDITOR
                m_rhi.imgui_begin_frame(*imgui_context);
                ImGui::NewFrame();
                ImGuizmo::BeginFrame();

                static f64 smoothed_dt = 0.0;
                smoothed_dt            = smoothed_dt * 0.95 + cpu_dt * 0.05;

                ImGuiWidgets::TopBar(
                    [&]
                    {
                        ImGui::Text("CPU: %.2f ms (%.2f FPS)", smoothed_dt * 1000.0, ImGui::GetIO().Framerate);
                    },
                    [&]
                    {
                        ImGui::Text("GPU: %.2f ms", gpu_dt);
                    },
                    [&]
                    {
                        ImGui::Text("Camera speed: %.1f", controller.base_move_speed);
                    },
                    [&]
                    {
                        ImGui::SetNextItemWidth(120.0f);
                        ImGuiWidgets::Enum("##AA mode", aa_mode);
                    },
                    [&]
                    {
                        ImGui::SetNextItemWidth(120.0f);
                        ImGuiWidgets::Enum("##Overlay", draw_debug_mode);
                    });

                ImGui::Text("Max onscreen triangles: %s",
                            utils::format_counter_number(scene_data.counters.max_onscreen_triangles).c_str());
                ImGui::Text("Max onscreen meshlets: %s",
                            utils::format_counter_number(scene_data.counters.max_onscreen_meshlets).c_str());

                ImGui::BeginDisabled(!mesh_shading_supported);
                if (ImGui::Checkbox("Enable mesh pipeline", &enable_meshlets_pipeline))
                {
                    tracy_meshlets_on_section_change();
                }
                ImGui::EndDisabled();

                ImGuiWidgets::EnumDrag("AA mode", aa_mode);
                ImGuiWidgets::EnumDrag("Debug view", draw_debug_mode);

                const char* names[] = {
                    "LODs",
                    "Instance frustum cull",
                    "Instance occlusion cull",
                    "Meshlets cone cull",
                    "Meshlets frustum cull",
                    "Meshlets occlusion cull",
                    "Small meshlets cull",
                };
                ImGuiWidgets::Bits(client_render_settings.flags, names, COUNT_OF(names));

                ImGui::InputFloat3("Camera pos", &camera_transform.position.x);
                ImGui::BeginDisabled(true);
                ImGui::InputFloat4("Camera rotation", &camera_transform.rotation.x);
                ImGui::EndDisabled();
                if (ImGui::Button("Copy as CLI params"))
                {
                    core::big_stack_string cli = "--camera_position ";
                    cli += core::big_stack_string::make_formatted("%f;%f;%f",
                                                                  camera_transform.position.x,
                                                                  camera_transform.position.y,
                                                                  camera_transform.position.z);

                    const auto dir =
                        glm::degrees(glm::eulerAngles(camera.get_component<transform_component>().rotation));
                    cli += core::big_stack_string::make_formatted(" --camera_direction %f;%f;%f", dir.x, dir.y, dir.z);

                    SDL_SetClipboardText(cli.c_str());
                }

                ImGui::Checkbox("Compute queue present", &async_present);
                draw_frame_times(dt_history.data(),
                                 core::min(tracker.frame_count - 1, kDtHistoryFrames),
                                 tracker.frame_count % kDtHistoryFrames);

                auto inv_debug_camera_view = glm::inverse(debug_camera_view);
                if (freeze_cull_data
                    && ImGuiWidgets::Gizmo(camera_view,
                                           camera_proj,
                                           inv_debug_camera_view,
                                           imguizmo_ops[imguizmo_op % COUNT_OF(imguizmo_ops)]))
                {
                    debug_camera_view = glm::inverse(inv_debug_camera_view);
                }

                m_rhi.cmd_debug_label_begin(
                    buffer, *context, rhi::debug_label {.label = "ImGui", .color = vec4(0.26F, 0.59F, 0.98F, 1.00F)});
                m_rhi.imgui_render_frame(
                    *imgui_context, buffer, pp_pass.output, uvec4(0, 0, m_window.get_size_in_px()));
                m_rhi.cmd_debug_label_end(buffer, *context);
#endif

                present_pass.present(buffer,
                                     *swapchain,
                                     {
                                         .color       = pp_pass.output,
                                         .output      = *frame_image,
                                         .color_res   = m_window.get_size_in_px(),
                                         .display_res = m_window.get_size_in_px(),
                                     });

                m_rhi.cmd_debug_label_end(buffer, *context);
                m_rhi.cmd_query_write_time(buffer, frame_query.frame_time_query, 1);
                m_rhi.cmd_query_resolve(
                    buffer, frame_query.frame_time_query, frame_query.readback.buffer, uvec2(0, 2), 0);
                m_rhi.cmd_end_recording(buffer);

                const auto signal                   = tracker.get_frame_signal_info();
                tracker.get_frame_data().fence_wait = signal.value;

                m_rhi.submit(*context,
                             *m_rhi.query_queue(*context, rhi::queue_kind::gfx),
                             {
                                 .signals         = std::span {&signal, 1},
                                 .command_buffers = std::span {&buffer, 1},
                                 .sc_to_sync      = *swapchain,
                });

                m_rhi.present(
                    *swapchain,
                    *m_rhi.query_queue(*context, async_present ? rhi::queue_kind::compute : rhi::queue_kind::gfx));

                FrameMark;
            });
    };

    std::function wrapper(render_loop);
    m_events_queue.add_watcher(
        event_type::request_draw,
        [](auto&, void* user_data)
        {
            std::invoke(*static_cast<std::function<void()>*>(user_data));
        },
        &wrapper);

    const auto max_frames = m_args.read_numeric("--max_frames", -1);

    // frame count is of-by-one since it starts at 0
    while (!exit && (max_frames < 0 || max_frames + 1 >= tracker.frame_count))
    {
        m_events_queue.poll();
    }

    m_rhi.device_wait_idle(*context);

    lpass.shutdown();
    gpass.shutdown();
    aa_pass.shutdown();
    pp_pass.shutdown();

    envmap.shutdown();
    watcher.shutdown();
    upload_mgr.shutdown();

    tracker.shutdown(m_rhi, *context);
    pipelines.shutdown(m_rhi, *context);

    m_rhi.destroy_buffer(*context, resources.index);
    m_rhi.destroy_buffer(*context, resources.vertex);
    m_rhi.destroy_buffer(*context, resources.meshlets);
    m_rhi.destroy_buffer(*context, resources.primitives);
    m_rhi.destroy_buffer(*context, resources.instances);
    m_rhi.destroy_buffer(*context, resources.materials);
    m_rhi.destroy_buffer(*context, resources.meshlets_payload);

    m_rhi.destroy_sampler(*context, resources.bindless_sampler);
    m_rhi.destroy_bindless_set(*context, resources.bindless_textures);

    for (auto& query : per_frame_queries)
    {
        m_rhi.destroy_buffer(*context, query.readback.buffer);
        m_rhi.destroy_query(*context, query.frame_time_query);
    }
    for (auto& buffer : resources.world_data_buffers)
    {
        m_rhi.destroy_buffer(*context, buffer.buffer);
    }
    for (auto& buffer : resources.frame_cull_data_buffers)
    {
        m_rhi.destroy_buffer(*context, buffer.buffer);
    }
    for (auto& buffer : resources.motion_vector_data_buffers)
    {
        m_rhi.destroy_buffer(*context, buffer.buffer);
    }

    for (auto& texture : textures)
    {
        m_rhi.destroy_image(*context, texture);
    }

#if EDITOR
    m_rhi.imgui_destroy_context(*context, *imgui_context);
#endif

    m_rhi.destroy_swapchain(*context, *swapchain);
    m_rhi.destroy_context(*context);
    return 0;
}
