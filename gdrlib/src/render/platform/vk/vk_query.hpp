#pragma once

#include <pod_types.hpp>
#include <result.hpp>

#include <volk.h>

namespace platform
{
    struct vk_query
    {
        VkQueryPool handle  = VK_NULL_HANDLE;
        VkDeviceSize stride = 0;
    };

    result<vk_query> vk_create_query_pool(VkDevice device, u32 queries, VkQueryType type);
    result<vk_query> vk_create_pipeline_stat_query_pool(VkDevice device, u32 queries,
                                                        VkQueryPipelineStatisticFlags flags);

    void vk_destroy_query_pool(VkDevice device, vk_query& query);
}
