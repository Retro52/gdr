#include <assert2.hpp>
#include <janitor.hpp>
#include <job/schedule_async.hpp>
#include <job/wait_group.hpp>
#include <log.hpp>
#include <reflection/enum.hpp>
#include <render/platform/vk/vk_utils.hpp>
#include <render/types.hpp>
#include <scene/components.hpp>
#include <scene/entity.hpp>
#include <scene/loader.hpp>
#include <scene/mesh_load.hpp>
#include <scene/scene.hpp>

#include <SDL3/SDL_surface.h>

#include <cgltf.h>
#include <ddspp.h>
#include <glm/gtc/type_ptr.inl>
#include <SDL3_image/SDL_image.h>
#include <tinyexr.h>
#include <type_traits>
#include <variant>

#define CHECK(EXPR)                                                                                             \
    if (const auto result = EXPR; result != cgltf_result_success)                                               \
    {                                                                                                           \
        LOG_WARNING(                                                                                            \
            "failed to read scene {} (ec: {}). failed expr: {}", path.c_str(), static_cast<u32>(result), #EXPR) \
        assert2m(false, #EXPR);                                                                                 \
        return {};                                                                                              \
    }

namespace
{
    struct dds_data
    {
        bytes data;
        ddspp::Descriptor dds_descriptor;
    };

    struct exr_data
    {
        uvec2 size;
        bytes pixels;
    };

    struct parsed_texture
    {
        loader::texture_usage usage {loader::texture_usage::unknown};
        std::variant<dds_data, exr_data, SDL_Surface*> desc;
        core::stack_string debug_name;
    };

    result<exr_data> read_exr_data(const bytes& data)
    {
        int width = 0, height = 0;
        float* pixels   = nullptr;
        const char* err = nullptr;

        if (LoadEXRFromMemory(&pixels, &width, &height, data.get<u8>(), data.size(), &err) != TINYEXR_SUCCESS)
        {
            assert2m(false, err);
            FreeEXRErrorMessage(err);
            return error("failed to load EXR image");
        }

        SUMMON_JANITOR(free(pixels));

        exr_data result {
            .size = {width, height},
        };

        result.pixels = bytes(width * height * 4 * sizeof(core::f16));
        auto* dst     = result.pixels.get<core::f16>();

        for (u32 i = 0; i < result.pixels.length<core::f16>(); i += 4)
        {
            dst[i + 0] = pixels[i + 0];
            dst[i + 1] = pixels[i + 1];
            dst[i + 2] = pixels[i + 2];
            dst[i + 3] = pixels[i + 3];
        }

        return result;
    }

    loader::texture_usage try_get_texture_usage(const cgltf_data* data, const cgltf_texture* texture)
    {
        if (!data || !data->materials || !data->textures)
        {
            return loader::texture_usage::unknown;
        }

        auto is_either = [texture](const cgltf_texture_view& a, const cgltf_texture_view& b)
        {
            return (a.texture && a.texture == texture) || (b.texture && b.texture == texture);
        };

        for (u32 i = 0; i < data->materials_count; ++i)
        {
            auto& material = data->materials[i];

            if (material.normal_texture.texture == texture)
            {
                return loader::texture_usage::normal;
            }

            if (is_either(material.pbr_metallic_roughness.base_color_texture,
                          material.pbr_specular_glossiness.diffuse_texture))
            {
                return loader::texture_usage::albedo;
            }

            if (material.pbr_metallic_roughness.metallic_roughness_texture.texture == texture)
            {
                return loader::texture_usage::omr;
            }

            if (material.pbr_metallic_roughness.metallic_roughness_texture.texture == texture)
            {
                return loader::texture_usage::gloss_spec;
            }
        }

        return loader::texture_usage::unknown;
    }

    template<typename Data>
    loader::texture_desc desc_from_parse_result(Data&& parsed_texture)
    {
        loader::texture_desc result {.debug_name = parsed_texture.debug_name};
        std::visit(
            [&]<typename T>(T&& data)
            {
                using desc_t = std::remove_cvref_t<T>;
                if constexpr (std::is_same_v<desc_t, dds_data>)
                {
                    result.dimensions =
                        uvec3(data.dds_descriptor.width, data.dds_descriptor.height, data.dds_descriptor.depth);
                    result.mips_count     = data.dds_descriptor.numMips;
                    result.arrays_count   = data.dds_descriptor.arraySize;
                    result.block_size     = data.dds_descriptor.blockHeight;
                    result.bits_per_block = data.dds_descriptor.bitsPerPixelOrBlock;
                    result.format =
                        static_cast<rhi::image_format>(platform::vk_format_from_dxgi(data.dds_descriptor.format));
                    result.pdata = bytes(data.data.template get<u8>() + data.dds_descriptor.headerSize,
                                         data.data.template length<u8>() - data.dds_descriptor.headerSize);
                }
                else if constexpr (std::is_same_v<desc_t, exr_data>)
                {
                    result.dimensions     = uvec3(data.size, 1);
                    result.mips_count     = 1;
                    result.arrays_count   = 1;
                    result.bits_per_block = 64;
                    result.format         = rhi::image_format::r16g16b16a16sf;
                    result.pdata          = std::move(data.pixels);
                }
                else if constexpr (std::is_same_v<desc_t, SDL_Surface*>)
                {
                    result.dimensions = uvec3(data->w, data->h, 1);

                    result.mips_count     = 1;
                    result.arrays_count   = 1;
                    result.bits_per_block = 32;
                    result.pdata          = bytes(data->pixels, data->pitch * data->h);
                    result.format         = rhi::image_format::r8g8b8a8un;
                }
                else
                {
                    static_assert(sizeof(T) == 0, "Unsupported data type");
                }
            },
            parsed_texture.desc);

        if (parsed_texture.usage != loader::texture_usage::unknown)
        {
            result.usage  = parsed_texture.usage;
            result.format = static_cast<rhi::image_format>(platform::vk_format_force_color_space(
                static_cast<VkFormat>(result.format),
                parsed_texture.usage == loader::texture_usage::albedo ? platform::color_space::srgb
                                                                      : platform::color_space::linear));
        }

        return result;
    }

    u16 pack_oct(const vec3& data)
    {
        const vec2 proj = vec2(data) * (1.0F / (abs(data.x) + abs(data.y) + abs(data.z)));
        const vec2 sign = vec2((data.x >= 0.0F) ? 1.0F : -1.0F, (data.y >= 0.0F) ? 1.0F : -1.0F);
        const vec2 r    = (data.z <= 0.0) ? ((1.0F - abs(vec2(proj.y, proj.x))) * sign) : proj;

        return (meshopt_quantizeSnorm(r.x, 8) + 127) | ((meshopt_quantizeSnorm(r.y, 8) + 127) << 8);
    }
}

static vec4 compute_bounding_sphere(const core::heap_array<mesh::raw_vertex>& mesh)
{
    ZoneScoped;
    vec3 center(0.0F);
    for (const auto& v : mesh)
    {
        center += v.position;
    }

    f32 radius = 0.0F;
    center /= mesh.size();

    for (const auto& v : mesh)
    {
        radius = glm::max(radius, glm::distance(center, v.position));
    }

    return {center, radius};
}

static loader::material build_material(const cgltf_data* data, const cgltf_material& material,
                                       const u32 base_texture = 1)
{
    loader::material mat {};

    auto tex_idx = [&](const cgltf_texture* texture) -> u32
    {
        if (!texture)
        {
            return 0;
        }

        return base_texture + static_cast<u32>(cgltf_texture_index(data, texture));
    };

    mat.normal_idx = tex_idx(material.normal_texture.texture);
    if (material.has_pbr_metallic_roughness)
    {
        mat.albedo_idx        = tex_idx(material.pbr_metallic_roughness.base_color_texture.texture);
        mat.met_roughness_idx = tex_idx(material.pbr_metallic_roughness.metallic_roughness_texture.texture);

        mat.diffuse_factor = vec4(material.pbr_metallic_roughness.base_color_factor[0],
                                  material.pbr_metallic_roughness.base_color_factor[1],
                                  material.pbr_metallic_roughness.base_color_factor[2],
                                  material.pbr_metallic_roughness.base_color_factor[3]);

        mat.met_roughness_factor = vec4(1.0F,
                                        material.pbr_metallic_roughness.roughness_factor,
                                        material.pbr_metallic_roughness.metallic_factor,
                                        1.0F);
    }
    else if (material.has_pbr_specular_glossiness)
    {
        mat.met_roughness_idx = tex_idx(material.pbr_specular_glossiness.specular_glossiness_texture.texture);
        mat.albedo_idx        = tex_idx(material.pbr_specular_glossiness.diffuse_texture.texture);
        mat.diffuse_factor    = vec4(material.pbr_specular_glossiness.diffuse_factor[0],
                                  material.pbr_specular_glossiness.diffuse_factor[1],
                                  material.pbr_specular_glossiness.diffuse_factor[2],
                                  material.pbr_specular_glossiness.diffuse_factor[3]);

        mat.material_bits        = 1 << shader_constants::kMatGlossBit;
        mat.met_roughness_factor = vec4(material.pbr_specular_glossiness.specular_factor[0],
                                        material.pbr_specular_glossiness.specular_factor[1],
                                        material.pbr_specular_glossiness.specular_factor[2],
                                        material.pbr_specular_glossiness.glossiness_factor);
    }

    if (material.has_transmission)
    {
        mat.material_bits |= 1 << shader_constants::kMatTransmitanceBit;
        mat.diffuse_factor.a = material.transmission.transmission_factor;
    }

    if (material.has_transmission || material.alpha_mode == cgltf_alpha_mode_blend)
    {
        mat.material_class = shader_constants::kMatClassTranslucent;
    }
    else if (material.double_sided || material.alpha_mode == cgltf_alpha_mode_mask)
    {
        mat.material_class = shader_constants::kMatClassMasked;
    }
    else
    {
        mat.material_class = shader_constants::kMatClassOpaque;
    }

    return mat;
}

static core::heap_array<loader::prim_info> collect_primitives(const cgltf_data* data,
                                                              core::heap_array<loader::mesh_info>& descriptors,
                                                              core::heap_array<core::stack_string>* debug_names)
{
    ZoneScoped;
    assert2(data);

    core::heap_array<loader::prim_info> result;
    result.reserve(data->meshes_count * 3);

    for (u32 i = 0; i < data->meshes_count; ++i)
    {
        const cgltf_mesh& mesh    = data->meshes[i];
        const u32 first_primitive = result.size();

        for (u64 prim = 0; prim < mesh.primitives_count; ++prim)
        {
            const auto& primitive = mesh.primitives[prim];
            if (primitive.type != cgltf_primitive_type_triangles || !primitive.indices || !primitive.attributes)
            {
                continue;
            }

            if (debug_names)
            {
                debug_names->emplace_back(core::stack_string::make_formatted(
                    "build_mesh %s#%d", mesh.name ? mesh.name : "[nameless]", static_cast<int>(prim)));
            }

            result.emplace_back(first_primitive + prim, &primitive);
        }
        descriptors[i] = {.offset = first_primitive, .prim_count = static_cast<u32>(result.size() - first_primitive)};
    }

    std::sort(result.begin(),
              result.end(),
              [](const loader::prim_info& lhs, const loader::prim_info& rhs)
              {
                  const auto* left  = lhs.ptr;
                  const auto* right = rhs.ptr;

                  return left && right && left->indices && right->indices
                      && left->indices->count > right->indices->count;
              });

    return result;
}

static result<parsed_texture> read_texture(const fs::path& uri, loader::texture_usage usage)
{
    ZoneScoped;

    const auto base      = uri.parent() / uri.stem();
    const auto full_path = (fs::exists(base.append(".dds")) ? base.append(".dds") : uri);

    const auto r_data = fs::read_file(full_path);
    if (!r_data)
    {
        LOG_WARNING("failed to load texture at {}: read file failed with '{}'", full_path.c_str(), r_data.message);
        return error("failed to open file");
    }

    parsed_texture result;
    result.usage      = usage;
    result.debug_name = uri.filename().c_str();

    if (std::memcmp(r_data->data(), "DDS ", 4) == 0)
    {
        ddspp::Descriptor desc {};
        ddspp::Result decode_r = ddspp::decode_header(r_data->get<u8>(), desc);
        if (decode_r != ddspp::Result::Success)
        {
            LOG_WARNING("failed to read texture {} (usage: {}). as DDS",
                        uri.filename().c_str(),
                        reflection::string_from_enum(usage));
            return error("failed to read texture as DDS");
        }

        result.desc = dds_data {.data = *r_data, .dds_descriptor = desc};
        return result;
    }

    constexpr u8 kEXRMagic[] = {0x76, 0x2f, 0x31, 0x01};
    if (std::memcmp(r_data->data(), kEXRMagic, 4) == 0)
    {
        const auto exr_data = read_exr_data(*r_data);
        RESULT_FORWARD_IF_FAILED(exr_data);

        result.desc = *exr_data;
        return result;
    }

    if (const auto io = SDL_IOFromConstMem(r_data->data(), r_data->size()))
    {
        SUMMON_JANITOR(SDL_CloseIO(io));
        if (const auto sfc = IMG_Load_IO(io, false))
        {
            SUMMON_JANITOR(SDL_DestroySurface(sfc));
            result.desc = SDL_ConvertSurface(sfc, SDL_PIXELFORMAT_RGBA32);
            return result;
        }

        LOG_WARNING(
            "failed to load texture {} (usage: {})", uri.filename().c_str(), reflection::string_from_enum(usage));
        return error("failed to load texture from memory");
    }

    LOG_WARNING("failed to load texture {} (usage: {}). unsupported format?",
                uri.filename().c_str(),
                reflection::string_from_enum(usage));
    return error("failed to load texture -- unsupported format?");
}

u32 loader::get_max_lod_tris(const mesh::raw_mesh& mesh)
{
    u32 res = 0;
    for (u32 i = 0; i < mesh.lod_count; ++i)
    {
        res = core::max(static_cast<u32>(mesh.lod_array[i].raw_indices.size() / 3), res);
    }

    return res;
}

u32 loader::get_max_lod_meshlets(const loader::primitive& prim)
{
    u32 res = 0;
    for (u32 i = 0; i < prim.lod_count; ++i)
    {
        res = core::max(prim.lod_array[i].meshlets_count, res);
    }

    return res;
}

auto loader::make_offset_table(const material_buckets& materials) -> material_buckets
{
    material_buckets result {};

    u32 sum = 0;
    for (u32 i = 0; i < shader_constants::kMatClassCount; ++i)
    {
        result[i] = sum;
        sum += materials[i];
    }

    return result;
}

void loader::build_draw_buckets(scene_data& data)
{
    constexpr u32 kTaskSize = shader_constants::kTaskWorkGroups;
    static_assert(kTaskSize % 2 == 0, "indexed draw bound assumes runs never straddle an odd-sized task");

    scene_counters& counters = data.counters;
    for (const auto& instance : data.instances)
    {
        const u32 m_class  = data.materials[instance.material_index].material_class;
        const u32 meshlets = get_max_lod_meshlets(data.primitives[instance.mesh_data_index]);

        counters.tasks.counts[m_class] += (meshlets + kTaskSize - 1) / kTaskSize;
        counters.meshlet_draws.counts[m_class] += meshlets;
        // adjacent visible meshlets merge into one draw, so the worst case is every other meshlet culled
        counters.indexed_draws.counts[m_class] += (meshlets + 1) / 2;
    }

    for (draw_buckets* buckets : {&counters.tasks, &counters.meshlet_draws, &counters.indexed_draws})
    {
        buckets->offsets = make_offset_table(buckets->counts);
    }
}

auto loader::load_texture(const fs::path& path) -> result<texture_desc>
{
    auto texture = read_texture(path, texture_usage::unknown);
    RESULT_FORWARD_IF_FAILED(texture);

    return desc_from_parse_result(std::move(*texture));
}

auto loader::load_scene(const fs::path& path, scene& scene) -> result<scene_data>
{
    ZoneScoped;
    LOG_INFO("loading GLTF scene {}", path.c_str());

    if (path.extension() != ".gltf" && path.extension() != ".glb")
    {
        LOG_WARNING(
            "loading non-gltf scenes not supported. supported file extensions: '.gltf', '.glb'. file extension: '{}'",
            path.extension().c_str())
        return error("failed to load scene");
    }

    cgltf_options options = {};
    cgltf_data* data      = nullptr;

    CHECK(cgltf_parse_file(&options, path.c_str(), &data));
    SUMMON_JANITOR(cgltf_free(data));

    CHECK(cgltf_load_buffers(&options, data, path.c_str()));
    CHECK(cgltf_validate(data));

    for (u32 i = 0; i < data->extensions_used_count; ++i)
    {
        LOG_WARNING("scene uses an extension: {}", data->extensions_used[i])
    }

    for (u32 i = 0; i < data->extensions_required_count; ++i)
    {
        LOG_WARNING("scene requires an extension: {}", data->extensions_required[i])
    }

    LOG_INFO("parsed GLTF scene {}; meshes={}; materials={}; textures={}; nodes={}",
             path.c_str(),
             data->meshes_count,
             data->materials_count,
             data->textures_count,
             data->nodes_count);

    scene_data scene_data;

#if TRACY_ENABLE
    core::heap_array<core::stack_string> debug_names;
#endif

    core::heap_array<mesh_info> meshes(data->meshes_count);

    const auto to_load = collect_primitives(data,
                                            meshes,
#if TRACY_ENABLE
                                            &debug_names
#else
                                            nullptr
#endif
    );

    const u64 prim_count = to_load.size();
    core::heap_array<mesh::raw_mesh> raw_meshes(prim_count);

    job::wait_group primitives_wg(prim_count);
    job::wait_group textures_wg(0);

    LOG_INFO("loading {} primitives", prim_count);

    {
        ZoneScopedN("loader::load_scene::schedule_load_meshes");
        for (u32 i = 0; i < prim_count; ++i)
        {
            job::schedule_async(
                [&, i]
                {
#if TRACY_ENABLE
                    TracyMessage(debug_names[i].c_str(), debug_names[i].length());
#endif
                    raw_meshes[to_load[i].id] = mesh::build_mesh(*to_load[i].ptr);
                },
                primitives_wg);
        }
    }

    scene_data.textures.resize(data->textures_count);

    {
        ZoneScopedN("loader::load_scene::schedule_load_textures");

        for (u64 i = 0; i < data->textures_count; ++i)
        {
            const auto& texture = data->textures[i];
            if (!texture.image->uri)
            {
                continue;
            }

            textures_wg.add(1);
            job::schedule_async(
                [&path, &scene_data, i, data]()
                {
                    const auto* tex = &data->textures[i];
                    const auto uri  = path.parent() / fs::path(tex->image->uri);
#if TRACY_ENABLE
                    const auto debug_name =
                        core::big_stack_string::make_formatted("read texture: %s", uri.filename().c_str());
                    TracyMessage(debug_name.c_str(), debug_name.length());
#endif

                    if (auto res = read_texture(uri, try_get_texture_usage(data, tex)))
                    {
                        scene_data.textures[i] = desc_from_parse_result(std::move(*res));
                    }
                },
                textures_wg);
        }
    }

    scene_data.materials.resize(data->materials_count + 1);
    scene_data.materials[0].diffuse_factor = vec4(1.0F, 0.0F, 0.71F, 1.0F);  // -> pinkish <-

    for (u32 i = 0; i < data->materials_count; ++i)
    {
        scene_data.materials[i + 1] = build_material(data, data->materials[i]);
    }

    primitives_wg.wait_till_done();
    core::heap_array<prim_layout> layouts(prim_count);

    u64 total_vertices = 0;
    u64 total_indices  = 0;
    u64 total_meshlets = 0;
    u64 total_payload  = 0;
    for (u32 p = 0; p < prim_count; ++p)
    {
        auto& layout         = layouts[p];
        layout.prim_index    = p;
        layout.vertex_offset = total_vertices;

        total_vertices += raw_meshes[p].raw_vertices.size();

        for (u32 i = 0; i < raw_meshes[p].lod_count; ++i)
        {
            const auto& lod     = raw_meshes[p].lod_array[i];
            layout.lod_array[i] = {
                .meshlet_offset      = total_meshlets,
                .meshlet_data_offset = total_payload,
            };

            total_indices += lod.raw_indices.size();
            total_meshlets += lod.raw_meshlets.size();
            total_payload += lod.raw_meshlets_payload.size();
        }
    }

    LOG_INFO("scene geometry size: vertices={}; indices={}; meshlets={}; meshlet_data_size={}",
             total_vertices,
             total_indices,
             total_meshlets,
             total_payload);

    scene_data.primitives.resize(prim_count);
    scene_data.vertices.resize(total_vertices);
    scene_data.meshlets.resize(total_meshlets);
    scene_data.meshlets_data.resize(total_payload);

    {
        job::wait_group wg1(prim_count);
        for (u32 i = 0; i < prim_count; ++i)
        {
            job::schedule_async(
                [&, i]
                {
                    encode_raw_mesh(scene_data, raw_meshes[i], layouts[i]);
                },
                wg1);
        }
        wg1.wait_till_done();
    }

#if !defined(NDEBUG)
    auto& hierarchy = scene.hierarchy;
    hierarchy.nodes.resize(data->nodes_count);
#endif

    scene_data.counters.meshlets   = scene_data.meshlets.size();
    scene_data.counters.vertices   = scene_data.vertices.size();
    scene_data.counters.primitives = scene_data.primitives.size();
    scene_data.counters.materials  = scene_data.materials.size();

    for (size_t i = 0; i < data->nodes_count; ++i)
    {
        const cgltf_node* node = &data->nodes[i];
        auto entity            = scene.create_entity();
        entity.add_component<id_component>(DEBUG_ONLY(node->name ? node->name : "[undefined]"));

        glm::mat4 transform;
        cgltf_node_transform_world(node, glm::value_ptr(transform));

        auto& transform_comp = entity.emplace_component<transform_component>(transform);

        if (node->mesh)
        {
            auto& desc = meshes[cgltf_mesh_index(data, node->mesh)];

            for (u32 j = 0; j < desc.prim_count; ++j)
            {
                auto& instance             = scene_data.instances.emplace_back();
                instance.pos_and_scale     = {transform_comp.position, transform_comp.uniform_scale};
                instance.rotation_quat     = transform_comp.rotation;
                instance.visibility_offset = scene_data.counters.max_onscreen_meshlets;
                instance.mesh_data_index   = desc.offset + j;
                instance.base_vertex       = scene_data.primitives[desc.offset + j].base_vertex;
                instance.material_index    = node->mesh->primitives[j].material
                                               ? (cgltf_material_index(data, node->mesh->primitives[j].material) + 1)
                                               : 0;

                ++scene_data.counters.instances;
                scene_data.counters.max_onscreen_triangles += get_max_lod_tris(raw_meshes[desc.offset + j]);
                scene_data.counters.max_onscreen_meshlets +=
                    get_max_lod_meshlets(scene_data.primitives[desc.offset + j]);
            }
        }

        if (node->camera)
        {
            auto& component = entity.emplace_component<camera_component>();

            component.horizontal_fov = node->camera->data.perspective.yfov;
            component.near_plane     = node->camera->data.perspective.znear;
            component.aspect_ratio   = node->camera->data.perspective.aspect_ratio;
        }

        if (node->light && node->light->type == cgltf_light_type_directional)
        {
            auto& component = entity.emplace_component<directional_light_component>();

            component.intensity = node->light->intensity;
            component.rgb_color = {node->light->color[0], node->light->color[1], node->light->color[2]};
        }

#if !defined(NDEBUG)
        auto& scene_node = hierarchy.nodes[cgltf_node_index(data, node)];
        scene_node.e     = entity.get_native();
        scene_node.children.reserve(node->children_count);
        for (size_t c = 0; c < node->children_count; ++c)
        {
            scene_node.children.push_back(static_cast<u32>(cgltf_node_index(data, node->children[c])));
        }

        if (node->parent)
        {
            scene_node.parent = cgltf_node_index(data, node->parent);
        }
        else
        {
            hierarchy.roots.emplace_back(cgltf_node_index(data, node));
        }
#endif
    }

    build_draw_buckets(scene_data);
    textures_wg.wait_till_done();
    return scene_data;
}

auto loader::load_meshes(const fs::path& path) -> result<meshes_data>
{
    ZoneScoped;
    if (path.extension() != ".gltf" && path.extension() != ".glb")
    {
        return error("extension is not gltf/glb, terminating early");
    }

    cgltf_options options = {};
    cgltf_data* data      = nullptr;

    CHECK(cgltf_parse_file(&options, path.c_str(), &data));
    SUMMON_JANITOR(cgltf_free(data));

    CHECK(cgltf_load_buffers(&options, data, path.c_str()));
    CHECK(cgltf_validate(data));

    loader::meshes_data ctx;
    ctx.meshes.resize(data->meshes_count);

#if TRACY_ENABLE
    core::heap_array<core::stack_string> debug_names;
#endif

    const auto prims_to_load = collect_primitives(data,
                                                  ctx.meshes,
#if TRACY_ENABLE
                                                  &debug_names
#else
                                                  nullptr
#endif

    );

    ctx.primitives.resize(prims_to_load.size());

    constexpr u32 kMinForAsync = 16;  // * magic number how cool *
    if (prims_to_load.size() > kMinForAsync)
    {
        const job::wait_group wg(prims_to_load.size());

        {
            ZoneScopedN("loader::load_scene::schedule_load_meshes");
            for (u32 i = 0; i < prims_to_load.size(); ++i)
            {
                job::schedule_async(
                    [&, i]
                    {
#if TRACY_ENABLE
                        TracyMessage(debug_names[i].c_str(), debug_names[i].length());
#endif
                        ctx.primitives[prims_to_load[i].id] = mesh::build_mesh(*prims_to_load[i].ptr);
                    },
                    wg);
            }
        }

        wg.wait_till_done();
    }
    else
    {
        for (u32 i = 0; i < prims_to_load.size(); ++i)
        {
            TracyMessage(debug_names[i].c_str(), debug_names[i].length());
            ctx.primitives[prims_to_load[i].id] = mesh::build_mesh(*prims_to_load[i].ptr);
        }
    }

    return ctx;
}

void loader::encode_raw_mesh(scene_data& data, const mesh::raw_mesh& primitive, const prim_layout& layout)
{
    ZoneScoped;

    // Create new primitive descriptor
    auto& prim_desc            = data.primitives[layout.prim_index];
    const vec4 bounding_sphere = compute_bounding_sphere(primitive.raw_vertices);

    prim_desc.base_vertex = layout.vertex_offset;
    prim_desc.lod_count   = primitive.lod_count;
    prim_desc.center[0]   = bounding_sphere.x;
    prim_desc.center[1]   = bounding_sphere.y;
    prim_desc.center[2]   = bounding_sphere.z;
    prim_desc.radius      = bounding_sphere.w;

    // Encode vertices
    for (u32 i = 0; i < primitive.raw_vertices.size(); ++i)
    {
        const auto& vertex = primitive.raw_vertices[i];
        auto& encoded_vtx  = data.vertices[layout.vertex_offset + i];

        encoded_vtx.px = vertex.position.x;
        encoded_vtx.py = vertex.position.y;
        encoded_vtx.pz = vertex.position.z;

        encoded_vtx.packed_normal |= (meshopt_quantizeSnorm(vertex.normal.x, 10) + 511) << 0;
        encoded_vtx.packed_normal |= (meshopt_quantizeSnorm(vertex.normal.y, 10) + 511) << 10;
        encoded_vtx.packed_normal |= (meshopt_quantizeSnorm(vertex.normal.z, 10) + 511) << 20;
        encoded_vtx.packed_normal |= (vertex.tangent.w < 0 ? 1 : 0) << 30;

        encoded_vtx.packed_tangent = pack_oct(vec3(vertex.tangent));

        encoded_vtx.ux = vertex.uv.x;
        encoded_vtx.uy = vertex.uv.y;
    }

    // Copy LOD array
    for (u32 i = 0; i < primitive.lod_count; ++i)
    {
        const auto& lod_level   = primitive.lod_array[i];
        const auto& lod_layout  = layout.lod_array[i];
        auto& encoded_lod_level = prim_desc.lod_array[i];

        encoded_lod_level.base_meshlet   = lod_layout.meshlet_offset;
        encoded_lod_level.meshlets_count = lod_level.raw_meshlets.size();

        encoded_lod_level.error = lod_level.error;

        const u64 meshlet_base_offset = lod_layout.meshlet_data_offset;

        // simple copy
        std::memcpy(data.meshlets_data.data() + lod_layout.meshlet_data_offset,
                    lod_level.raw_meshlets_payload.data(),
                    lod_level.raw_meshlets_payload.size());

        // encode meshlets
        for (u32 j = 0; j < lod_level.raw_meshlets.size(); ++j)
        {
            const auto& meshlet = lod_level.raw_meshlets[j];
            auto& encoded_mst   = data.meshlets[lod_layout.meshlet_offset + j];

            encoded_mst.cone_axis[0] = meshlet.cone_axis.x;
            encoded_mst.cone_axis[1] = meshlet.cone_axis.y;
            encoded_mst.cone_axis[2] = meshlet.cone_axis.z;

            encoded_mst.sphere_center[0] = meshlet.sphere_center.x;
            encoded_mst.sphere_center[1] = meshlet.sphere_center.y;
            encoded_mst.sphere_center[2] = meshlet.sphere_center.z;

            encoded_mst.cone_cutoff      = meshlet.cone_cutoff;
            encoded_mst.sphere_radius    = meshlet.sphere_radius;
            encoded_mst.index_size_bytes = primitive.index_size_bytes;
            encoded_mst.data_offset      = meshlet_base_offset + meshlet.data_prefix_sum;

            encoded_mst.set_vertices_count(meshlet.vertices_count);
            encoded_mst.set_triangles_count(meshlet.triangles_count);
        }
    }
}
