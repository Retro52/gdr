#include "include/shaders/types.hlsl.h"
#include "include/shaders/constants.hlsl.h"

RWStructuredBuffer<uint>  depth_bin_sizes : register(u0);

struct PushConstants
{
    uint depth_bins_count;
};

[[vk::push_constant]] ConstantBuffer<PushConstants> pc: register(b0);

groupshared uint g_total_waves[kMaxDepthBins / 4];

[shader("compute")]
[numthreads(kMaxDepthBins, 1, 1)]
void main(uint group_id : SV_GroupIndex)
{
    uint v = (group_id < pc.depth_bins_count) ? depth_bin_sizes[group_id] : 0;

    uint lanes   = WaveGetLaneCount();
    uint wave_id = group_id / lanes;
    uint prefix  = WavePrefixSum(v);

    if (WaveGetLaneIndex() == lanes - 1)
        g_total_waves[wave_id] = prefix + v;
    GroupMemoryBarrierWithGroupSync();

    for (uint w = 0; w < wave_id; ++w)
        prefix += g_total_waves[w];

    if (group_id < pc.depth_bins_count)
        depth_bin_sizes[group_id] = prefix;
}
