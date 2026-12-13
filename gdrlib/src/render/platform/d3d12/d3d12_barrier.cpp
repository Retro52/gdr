#include <render/platform/d3d12/d3d12_barrier.hpp>
#include <render/platform/d3d12/d3d12_utils.hpp>

static void d3d12_restrict_to_copy_queue(D3D12_BARRIER_SYNC& sync, D3D12_BARRIER_ACCESS& access)
{
    sync = sync == D3D12_BARRIER_SYNC_NONE ? D3D12_BARRIER_SYNC_NONE : D3D12_BARRIER_SYNC_COPY;
    access &= D3D12_BARRIER_ACCESS_COPY_SOURCE | D3D12_BARRIER_ACCESS_COPY_DEST;
    if (access == D3D12_BARRIER_ACCESS_COMMON)
    {
        access = D3D12_BARRIER_ACCESS_NO_ACCESS;
    }
}

static void d3d12_legalize_global_scope(D3D12_BARRIER_SYNC& sync, D3D12_BARRIER_ACCESS& access)
{
    constexpr auto kAttachmentSync   = D3D12_BARRIER_SYNC_RENDER_TARGET | D3D12_BARRIER_SYNC_DEPTH_STENCIL;
    constexpr auto kAttachmentAccess = D3D12_BARRIER_ACCESS_RENDER_TARGET | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ
                                     | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE;

    sync &= ~kAttachmentSync;
    if (access != D3D12_BARRIER_ACCESS_NO_ACCESS)
    {
        access &= ~kAttachmentAccess;
    }

    if (sync == D3D12_BARRIER_SYNC_NONE || access == D3D12_BARRIER_ACCESS_COMMON)
    {
        access = D3D12_BARRIER_ACCESS_NO_ACCESS;
    }

    if (sync & D3D12_BARRIER_SYNC_ALL)
    {
        sync = D3D12_BARRIER_SYNC_ALL;
        return;
    }

    if (access == D3D12_BARRIER_ACCESS_NO_ACCESS)
    {
        return;
    }

    struct sync_access
    {
        D3D12_BARRIER_SYNC sync;
        D3D12_BARRIER_ACCESS compatible;
        D3D12_BARRIER_ACCESS fallback;
    };

    constexpr auto kShaderAccess = D3D12_BARRIER_ACCESS_CONSTANT_BUFFER | D3D12_BARRIER_ACCESS_SHADER_RESOURCE
                                 | D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;

    constexpr sync_access kTable[] = {
        {.sync       = D3D12_BARRIER_SYNC_EXECUTE_INDIRECT,
         .compatible = D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT,
         .fallback   = D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT},
        {.sync       = D3D12_BARRIER_SYNC_INDEX_INPUT,
         .compatible = D3D12_BARRIER_ACCESS_INDEX_BUFFER,
         .fallback   = D3D12_BARRIER_ACCESS_INDEX_BUFFER     },
        {.sync       = D3D12_BARRIER_SYNC_VERTEX_SHADING,
         .compatible = kShaderAccess | D3D12_BARRIER_ACCESS_VERTEX_BUFFER,
         .fallback   = D3D12_BARRIER_ACCESS_SHADER_RESOURCE  },
        {.sync       = D3D12_BARRIER_SYNC_PIXEL_SHADING,
         .compatible = kShaderAccess,
         .fallback   = D3D12_BARRIER_ACCESS_SHADER_RESOURCE  },
        {.sync       = D3D12_BARRIER_SYNC_COMPUTE_SHADING,
         .compatible = kShaderAccess,
         .fallback   = D3D12_BARRIER_ACCESS_SHADER_RESOURCE  },
        {.sync       = D3D12_BARRIER_SYNC_DRAW,
         .compatible = kShaderAccess | D3D12_BARRIER_ACCESS_VERTEX_BUFFER | D3D12_BARRIER_ACCESS_INDEX_BUFFER,
         .fallback   = D3D12_BARRIER_ACCESS_SHADER_RESOURCE  },
        {.sync       = D3D12_BARRIER_SYNC_COPY,
         .compatible = D3D12_BARRIER_ACCESS_COPY_SOURCE | D3D12_BARRIER_ACCESS_COPY_DEST,
         .fallback   = D3D12_BARRIER_ACCESS_COPY_SOURCE      },
        {.sync       = D3D12_BARRIER_SYNC_CLEAR_UNORDERED_ACCESS_VIEW,
         .compatible = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS,
         .fallback   = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS },
    };

    const D3D12_BARRIER_ACCESS requested = access;
    for (const auto& entry : kTable)
    {
        if ((sync & entry.sync) && !(requested & entry.compatible))
        {
            access |= entry.fallback;
        }
    }
}

D3D12_GLOBAL_BARRIER platform::d3d12_full_barrier()
{
    return {
        .SyncBefore   = D3D12_BARRIER_SYNC_ALL,
        .SyncAfter    = D3D12_BARRIER_SYNC_ALL,
        .AccessBefore = D3D12_BARRIER_ACCESS_COMMON,
        .AccessAfter  = D3D12_BARRIER_ACCESS_COMMON,
    };
}

D3D12_GLOBAL_BARRIER platform::d3d12_rhi_parse_global_barrier(const rhi::barrier_scope& before,
                                                              const rhi::barrier_scope& after,
                                                              const D3D12_COMMAND_LIST_TYPE list_type)
{
    D3D12_GLOBAL_BARRIER barrier {
        .SyncBefore   = d3d12_rhi_parse_stage_flags(before.stages),
        .SyncAfter    = d3d12_rhi_parse_stage_flags(after.stages),
        .AccessBefore = d3d12_rhi_parse_access_flags(before.access),
        .AccessAfter  = d3d12_rhi_parse_access_flags(after.access),
    };

    d3d12_legalize_global_scope(barrier.SyncBefore, barrier.AccessBefore);
    d3d12_legalize_global_scope(barrier.SyncAfter, barrier.AccessAfter);

    if (list_type == D3D12_COMMAND_LIST_TYPE_COPY)
    {
        d3d12_restrict_to_copy_queue(barrier.SyncBefore, barrier.AccessBefore);
        d3d12_restrict_to_copy_queue(barrier.SyncAfter, barrier.AccessAfter);
    }

    return barrier;
}

D3D12_TEXTURE_BARRIER platform::d3d12_initialize_texture_barrier(ID3D12Resource* resource)
{
    return {
        .SyncBefore   = D3D12_BARRIER_SYNC_NONE,
        .SyncAfter    = D3D12_BARRIER_SYNC_NONE,
        .AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS,
        .AccessAfter  = D3D12_BARRIER_ACCESS_NO_ACCESS,
        .LayoutBefore = D3D12_BARRIER_LAYOUT_UNDEFINED,
        .LayoutAfter  = D3D12_BARRIER_LAYOUT_COMMON,
        .pResource    = resource,
        .Subresources = {.IndexOrFirstMipLevel = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES},
        .Flags        = D3D12_TEXTURE_BARRIER_FLAG_DISCARD,
    };
}

D3D12_TEXTURE_BARRIER platform::d3d12_restore_texture_barrier(D3D12_TEXTURE_BARRIER barrier)
{
    barrier.SyncBefore   = D3D12_BARRIER_SYNC_ALL;
    barrier.SyncAfter    = D3D12_BARRIER_SYNC_ALL;
    barrier.AccessBefore = barrier.AccessAfter;
    barrier.AccessAfter  = D3D12_BARRIER_ACCESS_COMMON;
    barrier.LayoutBefore = barrier.LayoutAfter;
    barrier.LayoutAfter  = D3D12_BARRIER_LAYOUT_COMMON;
    return barrier;
}

void platform::d3d12_append_texture_barriers(core::heap_array<D3D12_TEXTURE_BARRIER>& barriers,
                                             ID3D12Resource* resource, const D3D12_RESOURCE_DESC& desc,
                                             const D3D12_BARRIER_SUBRESOURCE_RANGE& range,
                                             const D3D12_BARRIER_LAYOUT layout, const D3D12_BARRIER_ACCESS access)
{
    const u32 layers = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize;
    const bool valid = resource && range.NumMipLevels && range.NumArraySlices && range.NumPlanes
                    && range.IndexOrFirstMipLevel < desc.MipLevels
                    && range.NumMipLevels <= desc.MipLevels - range.IndexOrFirstMipLevel
                    && range.FirstArraySlice < layers && range.NumArraySlices <= layers - range.FirstArraySlice;

    assert2m(valid, "invalid texture access range");
    if (!valid)
    {
        return;
    }

    for (u32 plane = range.FirstPlane; plane < range.FirstPlane + range.NumPlanes; ++plane)
    {
        for (u32 layer = range.FirstArraySlice; layer < range.FirstArraySlice + range.NumArraySlices; ++layer)
        {
            for (u32 mip = range.IndexOrFirstMipLevel; mip < range.IndexOrFirstMipLevel + range.NumMipLevels; ++mip)
            {
                const u32 subresource = mip + layer * desc.MipLevels + plane * desc.MipLevels * layers;
                barriers.push_back(D3D12_TEXTURE_BARRIER {
                    .SyncBefore   = D3D12_BARRIER_SYNC_ALL,
                    .SyncAfter    = D3D12_BARRIER_SYNC_ALL,
                    .AccessBefore = D3D12_BARRIER_ACCESS_COMMON,
                    .AccessAfter  = access,
                    .LayoutBefore = D3D12_BARRIER_LAYOUT_COMMON,
                    .LayoutAfter  = layout,
                    .pResource    = resource,
                    .Subresources = {.IndexOrFirstMipLevel = subresource, .NumMipLevels = 0},
                });
            }
        }
    }
}

void platform::d3d12_append_texture_copy_barriers(core::heap_array<D3D12_TEXTURE_BARRIER>& barriers,
                                                  ID3D12Resource* resource, const D3D12_RESOURCE_DESC& desc,
                                                  const D3D12_BARRIER_SUBRESOURCE_RANGE& range)
{
    return d3d12_append_texture_barriers(
        barriers, resource, desc, range, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_ACCESS_COMMON);
}
