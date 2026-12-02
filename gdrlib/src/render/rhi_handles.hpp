#pragma once

#include <pod_types.hpp>

#define RHI_REGISTER_HANDLE(NAME)                                     \
    using NAME                 = handle<struct _hidden_##NAME##_tag>; \
    constexpr auto null_##NAME = null<struct _hidden_##NAME##_tag>;

namespace rhi
{
    template<typename>
    struct handle
    {
        u64 id;
        bool operator==(const handle& handle) const = default;
    };

    template<typename T>
    constexpr handle<T> null = handle<T> {.id = 0};

    template<typename T>
    constexpr bool is_valid(handle<T> handle)
    {
        return handle.id != 0;
    }

    RHI_REGISTER_HANDLE(device);
    RHI_REGISTER_HANDLE(context);
    RHI_REGISTER_HANDLE(physical_device);

    RHI_REGISTER_HANDLE(query);
    RHI_REGISTER_HANDLE(queue);
    RHI_REGISTER_HANDLE(fence);
    RHI_REGISTER_HANDLE(image);
    RHI_REGISTER_HANDLE(buffer);
    RHI_REGISTER_HANDLE(shader);
    RHI_REGISTER_HANDLE(sampler);
    RHI_REGISTER_HANDLE(pipeline);
    RHI_REGISTER_HANDLE(image_view);
    RHI_REGISTER_HANDLE(swapchain);
    RHI_REGISTER_HANDLE(bindless_set);
    RHI_REGISTER_HANDLE(command_buffer);

    RHI_REGISTER_HANDLE(ffx_context);
    RHI_REGISTER_HANDLE(imgui_context);
}

#undef RHI_REGISTER_HANDLE
