/* The probes' light on every triangle, once in a frame: what a ray meets is lit
 * by it (leaving in rsx_rtgi_shared.hlsli), and there are many more rays than
 * triangles. */
#include "rsx_rtgi_shared.hlsli"

cbuffer RtgiCells : register(b1)
{
    uint firstRow;                  /* of cells */
    uint cellsEnd;                  /* the first cell behind them */
};
RWTexture2D<float4> light : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const uint2 texel = uint2(id.x, id.y + firstRow * CELL);
    const uint cell = texel.y / CELL * CELLS_ACROSS + texel.x / CELL;
    if (cell >= cellsEnd)
    {
        return;
    }
    uint2 place = texel % CELL;
    const bool behind = place.x + place.y >= CELL;      /* see aroundTexel */
    const uint edge = behind ? CELL - 1u : CELL;
    place = behind ? CELL - 1u - place : place;
    /* Of a texel at the long side only one half lies on the triangle. */
    const float2 corner = ((float2)place + (place.x + place.y + 1u == edge ? 1.0 / 3.0 : 0.5)) / (float)edge;
    const float3 first = asfloat(corners.Load3(cell * 48u));
    const float3 across = asfloat(corners.Load3(cell * 48u + 16u)) - first;
    const float3 down = asfloat(corners.Load3(cell * 48u + 32u)) - first;
    float3 normal = cross(across, down);
    if (!(dot(normal, normal) > 1.0e-12))
    {
        return;                     /* nothing that a ray could meet */
    }
    normal = behind ? -normalize(normal) : normalize(normal);
    const float4 around = lightAt(first + corner.x * across + corner.y * down, normal, -normal);
    light[texel] = float4(0.5 * lerp(ambient, toGame(around.rgb / max(around.a, 1.0e-3)), around.a), 1.0);
}
