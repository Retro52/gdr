#include <render/platform/d3d12/d3d12_error.hpp>
#include <render/platform/d3d12/d3d12_query.hpp>

auto platform::d3d12_create_query(ID3D12Device* device, const D3D12_QUERY_HEAP_TYPE type, const u32 size)
    -> result<d3d12_query>
{
    const D3D12_QUERY_HEAP_DESC d3d12_query_desc = {
        .Type  = type,
        .Count = size,
    };

    platform::com_ptr<ID3D12QueryHeap> d3d12_heap;
    D3D12_RETURN_ON_FAIL(device->CreateQueryHeap(&d3d12_query_desc, IID_PPV_ARGS(&d3d12_heap)));

    auto query_type = static_cast<D3D12_QUERY_TYPE>(0);
    switch (type)
    {
    case D3D12_QUERY_HEAP_TYPE_OCCLUSION :
        query_type = D3D12_QUERY_TYPE_OCCLUSION;
        break;
    case D3D12_QUERY_HEAP_TYPE_TIMESTAMP :
        query_type = D3D12_QUERY_TYPE_TIMESTAMP;
        break;
    case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS :
        query_type = D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
        break;
    case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1 :
        query_type = D3D12_QUERY_TYPE_PIPELINE_STATISTICS1;
        break;
    case D3D12_QUERY_HEAP_TYPE_VIDEO_DECODE_STATISTICS :
        query_type = D3D12_QUERY_TYPE_VIDEO_DECODE_STATISTICS;
        break;
    default :
        break;
    }

    return d3d12_query {.query = d3d12_heap, .type = query_type};
}

void platform::d3d12_destroy_query(d3d12_query& query)
{
    query.query.Reset();
    query.type = static_cast<D3D12_QUERY_TYPE>(0);
}
