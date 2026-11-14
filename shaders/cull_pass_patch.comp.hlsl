#include "include/shaders/types.hlsl.h"

RWStructuredBuffer<uint4> draw_counts: register(u0);

[shader("compute")]
[numthreads(32, 1, 1)]
void main(uint3 global_id: SV_DispatchThreadID)
{
    uint idx = global_id.x;
    if (idx >= kMatClassCount)
    {
        return;
    }

    uint count = draw_counts[idx].w;
    draw_counts[idx].xyz = uint3(min(count, kMaxTaskDispatchDimension), (count + kMaxTaskDispatchDimension - 1) / kMaxTaskDispatchDimension, 1);
}
