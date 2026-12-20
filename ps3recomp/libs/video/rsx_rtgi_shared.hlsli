/* What the shaders of the traced light have in common (rsx_rtgi_cells.hlsl,
 * rsx_rtgi_trace.hlsl, rsx_rtgi_light.hlsl): the probes, and what leaves a place
 * a ray has found. */
#include "ddgi/Irradiance.hlsl"     /* NVIDIA RTXGI-DDGI 1.3.7 */
#include "rsx_rtgi_rays.hlsli"

StructuredBuffer<DDGIVolumeDescGPUPacked> volumes : register(t1);
ByteAddressBuffer corners : register(t3);
Texture2DArray<float4> irradiance0 : register(t7);
Texture2DArray<float4> distance0 : register(t8);
Texture2DArray<float4> data0 : register(t9);
Texture2DArray<float4> irradiance1 : register(t10);
Texture2DArray<float4> distance1 : register(t11);
Texture2DArray<float4> data1 : register(t12);
Texture2DArray<float4> irradiance2 : register(t13);
Texture2DArray<float4> distance2 : register(t14);
Texture2DArray<float4> data2 : register(t15);
/* Half of the probes' light on each triangle, in the game's numbers; its ambient
 * colour where they know nothing. */
Texture2D<float3> cellAround : register(t21);
#define VOLUMES 3

/* The probes around a place: the mean light that falls on it from the side
 * `normal` points to, as light adds up (toGame makes the game's numbers of it)
 * and times how much they know; and how much they know. */
float4 lightAt(float3 place, float3 normal, float3 direction)
{
    float3 light = 0.0;
    float known = 0.0;
    [unroll] for (uint index = 0; index < VOLUMES; index++)
    {
        const DDGIVolumeDescGPU volume = UnpackDDGIVolumeDescGPU(volumes[index]);
        /* 0 at the outermost probes: those have only just come in. From there
         * it comes slowly, so that no edge shows. */
        const float3 centre = volume.origin + volume.probeScrollOffsets * volume.probeSpacing;
        const float3 inside = 0.5 * volume.probeSpacing * (volume.probeCounts - 1) - abs(place - centre);
        const float3 edge = smoothstep(0.5, 3.0, inside / volume.probeSpacing);
        const float share = min(edge.x, min(edge.y, edge.z)) * (1.0 - known);
        if (share > 0.0)
        {
            DDGIVolumeResources resources;
            if (index == 0)
            {
                resources.probeIrradiance = irradiance0;
                resources.probeDistance = distance0;
                resources.probeData = data0;
            }
            else if (index == 1)
            {
                resources.probeIrradiance = irradiance1;
                resources.probeDistance = distance1;
                resources.probeData = data1;
            }
            else
            {
                resources.probeIrradiance = irradiance2;
                resources.probeDistance = distance2;
                resources.probeData = data2;
            }
            resources.bilinearSampler = linearClamp;
            const float3 found = DDGIGetVolumeIrradiance(place, DDGIGetSurfaceBias(normal, direction, volume), normal,
                                                         volume, resources) / RTXGI_PI;
            if (any(found > 0.0))       /* nothing at all: every probe around is out of use, inside a hill */
            {
                light += share * found;
                known += share;
            }
        }
    }
    return float4(light, known);
}

/* Where the light on a place of a triangle is in cellAround: the cell's texels on
 * the triangle for the side its normal points to, and the six past its long side,
 * which have no use in the other pictures, for the back (`behind`). */
uint2 aroundTexel(uint cell, float2 corner, bool behind)
{
    const uint edge = behind ? CELL - 1u : CELL;
    uint2 place = min((uint2)(corner * (float)edge), edge - 1u);
    place.x = min(place.x, edge - 1u - place.y);
    return uint2(cell % CELLS_ACROSS, cell / CELLS_ACROSS) * CELL + (behind ? CELL - 1u - place : place);
}

struct Hit
{
    float distance;
    uint cell;
    float2 corner;                  /* how much of the second and the third corner there is */
    uint flags;
    bool front;
};

/* The same for a ray that has to stop somewhere or not at all: so many of them do. */
bool stops(uint flags, uint cell, float2 corner)
{
    static const uint order[16] = {0u, 8u, 2u, 10u, 12u, 4u, 14u, 6u, 3u, 11u, 1u, 9u, 15u, 7u, 13u, 5u};
    const uint2 place = min((uint2)(corner * 4.0 * (float)CELL), 4u * CELL - 1u) & 3u;
    return density(flags, cell, corner) > (order[place.y * 4u + place.x] + 0.5) / 16.0;
}

bool castRay(float3 from, float3 direction, float reach, out Hit hit)
{
    RayDesc ray;
    ray.Origin = from;
    ray.Direction = direction;
    ray.TMin = 0.0;
    ray.TMax = reach;
    RayQuery<RAY_FLAG_NONE> query;
    query.TraceRayInline(structure, RAY_FLAG_NONE, 0xFF, ray);
    while (query.Proceed())
    {
        if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            const uint4 piece = pieces[query.CandidateInstanceID() * MAX_PIECES + query.CandidateGeometryIndex()];
            if (stops(piece.y, piece.x + query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics()))
            {
                query.CommitNonOpaqueTriangleHit();
            }
        }
    }
    hit = (Hit)0;
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
    {
        return false;
    }
    const uint4 piece = pieces[query.CommittedInstanceID() * MAX_PIECES + query.CommittedGeometryIndex()];
    hit.distance = query.CommittedRayT();
    hit.cell = piece.x + query.CommittedPrimitiveIndex();
    hit.corner = query.CommittedTriangleBarycentrics();
    hit.flags = piece.y;
    hit.front = query.CommittedTriangleFrontFace() != ((piece.y & REVERSED) != 0u) || (piece.y & TWO_SIDED) != 0u;
    return true;
}

/* The light that leaves a place a ray found: what the game's own shader made
 * of it, with the traced light in place of its ambient colour, and without the
 * sun where the sun does not get to. */
float3 leaving(Hit hit, float3 from, float3 direction)
{
    const uint2 texel = cellTexel(hit.cell, hit.corner);
    const float4 seen = cellLight[texel];
    const float4 response = cellResponse[texel];
    const uint at = hit.cell * 48u;
    const float3 first = asfloat(corners.Load3(at));
    float3 normal = cross(asfloat(corners.Load3(at + 16u)) - first, asfloat(corners.Load3(at + 32u)) - first);
    const bool behind = dot(normal, direction) > 0.0;
    normal = normalize(behind ? -normal : normal);
    const float kind = round(response.a * 3.0);
    float3 game = seen.rgb;
    if (sunReach > 0.0 && kind != 3.0)
    {
        const float3 sunlight = cellSunlight[texel];
        if (any(sunlight > 0.004))
        {
            game -= sunlight * shaded(from + direction * hit.distance + normal * 0.05, sun, kind == 2.0 ? ITSELF : 0.0);
        }
    }
    if (kind == 1.0)
    {
        /* Never all of it: light that comes back again and again must get less. */
        game += 2.0 * min(response.rgb, 0.225) * (2.0 * cellAround[aroundTexel(hit.cell, hit.corner, behind)] - ambient);
    }
    const float3 light = toLight(min(2.0 * game, brightest));
    return any(isnan(light)) || any(isinf(light)) ? 0.0 : light;
}
