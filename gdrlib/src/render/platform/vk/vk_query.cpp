#include <render/platform/vk/vk_error.hpp>
#include <render/platform/vk/vk_query.hpp>
#include <tracy/Tracy.hpp>

result<platform::vk_query> platform::vk_create_query_pool(VkDevice device, const u32 queries, const VkQueryType type)
{
    ZoneScoped;
    assert2(type != VK_QUERY_TYPE_PIPELINE_STATISTICS);

    VkQueryPoolCreateInfo create_info = {
        .sType      = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType  = type,
        .queryCount = queries,
    };

    VkQueryPool pool;
    VK_RETURN_ON_FAIL(vkCreateQueryPool(device, &create_info, nullptr, &pool));
    vkResetQueryPool(device, pool, 0, queries);

    return vk_query {.handle = pool, .stride = sizeof(u64)};
}

result<platform::vk_query> platform::vk_create_pipeline_stat_query_pool(VkDevice device, const u32 queries,
                                                                        const VkQueryPipelineStatisticFlags flags)
{
    ZoneScoped;
    const VkQueryPoolCreateInfo create_info = {
        .sType              = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType          = VK_QUERY_TYPE_PIPELINE_STATISTICS,
        .queryCount         = queries,
        .pipelineStatistics = flags,
    };

    VkQueryPool pool;
    VK_RETURN_ON_FAIL(vkCreateQueryPool(device, &create_info, nullptr, &pool));
    vkResetQueryPool(device, pool, 0, queries);

    VkDeviceSize stride = 0;
    for (u32 i = 0; i <= VK_QUERY_PIPELINE_STATISTIC_FLAG_BITS_MAX_ENUM; i <<= 1)
    {
        if (flags & i)
        {
            stride += sizeof(u64);
        }
    }

    return vk_query {.handle = pool, .stride = stride};
}

void platform::vk_destroy_query_pool(VkDevice device, vk_query& query)
{
    ZoneScoped;
    VK_DESTROY(query.handle, vkDestroyQueryPool, device);
    query.handle = VK_NULL_HANDLE;
}
