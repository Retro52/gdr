#pragma once

#include <pod_types.hpp>
#include <render/platform/d3d12/d3d12.hpp>
#include <result.hpp>

namespace platform
{
    struct d3d12_context;

    struct d3d12_query
    {
        com_ptr<ID3D12QueryHeap> query = nullptr;
        D3D12_QUERY_TYPE type          = D3D12_QUERY_TYPE_TIMESTAMP;
    };

    result<d3d12_query> d3d12_create_query(ID3D12Device* device, D3D12_QUERY_HEAP_TYPE type, u32 size);

    void d3d12_destroy_query(d3d12_query& query);
}
