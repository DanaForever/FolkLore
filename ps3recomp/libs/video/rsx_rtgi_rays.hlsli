/* What every ray needs that rsx_rtgi.cpp's own shaders send: the scene it goes
 * through, how dense what it meets is, and where a pixel lies. Nothing of RTXGI. */
#define CELL 4u
#define CELLS_ACROSS 512u
#define CELLS_SIZE float2(2048.0, 3072.0)
#define MAX_PIECES 2048u
#define TWO_SIDED 1u
#define HOLES 2u
#define BLENDED 4u
#define REVERSED 8u
#define LEAVES 16u
#define PEOPLE 32u
/* People have a light of their own that comes from somewhere else than the
 * sun: their own body does not stand in its way, only what is this far from it. */
#define ITSELF 12.0

cbuffer RtgiFrame : register(b0)
{
    row_major float3x4 clipToWorld;
    float3 eye;
    float farthest;                 /* what lies beyond is sky */
    float3 ambient;                 /* the game's, in its own numbers */
    float brightest;                /* ... no surface counts for more than this */
    float2 size;
    float2 pixelSize;
    float2 clipScale;               /* the viewport transform, with the jitter */
    float2 clipOffset;
    float2 depthToDistance;
    uint view;
    uint turn;
    float3 sun;                     /* towards it */
    float sunReach;                 /* 0: there is none */
    float3 plantSun;                /* of a plant whose light is all in one colour: the sun's part ... */
    float sunWidth;
    float3 plantAnswer;             /* ... and how it answers to light */
    uint sunRays;
    uint noisy;                     /* 1: see rsx_rtgi_frame.noisy */
    uint number;                    /* of the frame */
};
RaytracingAccelerationStructure structure : register(t0);
StructuredBuffer<uint4> pieces : register(t2);      /* the first cell, flags; MAX_PIECES for each instance */
Texture2D<float4> cellLight : register(t4);
Texture2D<float4> cellResponse : register(t5);      /* a: what kind it is */
Texture2D<float3> cellSunlight : register(t6);
SamplerState linearClamp : register(s0);

/* How much of the light the place a ray meets keeps: all of it, or less where
 * there are holes finer than the cells. Leaves let some through themselves. */
float density(uint flags, uint cell, float2 corner)
{
    const float2 texel = (float2)(uint2(cell % CELLS_ACROSS, cell / CELLS_ACROSS) * CELL) + clamp(corner * CELL, 0.5, CELL - 0.5);
    return saturate(cellLight.SampleLevel(linearClamp, texel / CELLS_SIZE, 0.0).a) * ((flags & LEAVES) ? 0.75 : 1.0);
}

/* The game adds light up as a display shows it, not as light adds up. */
float3 toLight(float3 game) { return pow(max(game, 0.0), 2.2); }
float3 toGame(float3 light) { return pow(max(light, 0.0), 1.0 / 2.2); }

uint2 cellTexel(uint cell, float2 corner)
{
    return uint2(cell % CELLS_ACROSS, cell / CELLS_ACROSS) * CELL + min((uint2)(corner * (float)CELL), CELL - 1u);
}

float3 placeOf(uint2 pixel, float depth)
{
    const float away = depthToDistance.y / (depth - depthToDistance.x);
    const float2 ndc = ((float2)pixel + 0.5) * pixelSize * float2(2.0, -2.0) + float2(-1.0, 1.0);
    return mul(clipToWorld, float4((ndc - clipOffset) / clipScale * away, away, 1.0));
}

/* A pattern that differs from pixel to pixel as evenly as it can (Jimenez,
 * "Next Generation Post Processing in Call of Duty: Advanced Warfare"), and
 * from frame to frame where something gathers the frames. */
float pattern(uint2 pixel, float shift)
{
    const float2 at = (float2)pixel + 5.588238 * (float)(turn & 63u) + shift;
    return frac(52.9829189 * frac(dot(at, float2(0.06711056, 0.00583715))));
}

/* Things far away keep less and less of the sun from a place: the game's places
 * are lit as if the hills around them were not there, and painted to match. */
float keeps(float distance)
{
    return 1.0 - smoothstep(0.4 * sunReach, sunReach, distance);
}

/* How much of the sun what is further away than `least` keeps from a place. */
float shaded(float3 from, float3 direction, float least)
{
    float through = 1.0;
    RayDesc ray;
    ray.Origin = from;
    ray.Direction = direction;
    ray.TMin = least;
    ray.TMax = sunReach;
    RayQuery<RAY_FLAG_NONE> query;
    query.TraceRayInline(structure, RAY_FLAG_NONE, 0xFF, ray);
    while (query.Proceed())
    {
        if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            const uint4 piece = pieces[query.CandidateInstanceID() * MAX_PIECES + query.CandidateGeometryIndex()];
            const float dense = density(piece.y, piece.x + query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics());
            if (dense > 0.95)
            {
                query.CommitNonOpaqueTriangleHit();
            }
            else
            {
                through *= 1.0 - dense * keeps(query.CandidateTriangleRayT());
            }
        }
    }
    if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
    {
        /* Not times it: leaves behind it may have been met before it, or not. */
        through = min(through, 1.0 - keeps(query.CommittedRayT()));
    }
    return 1.0 - through;
}

/* Three numbers from 0 to 1 that have nothing to do with those of another
 * pixel, another frame or another `which`: a pattern would stay in what Ray
 * Reconstruction makes. (PCG in three dimensions: Jarzynski and Olano, "Hash
 * Functions for GPU Rendering".) */
float3 chance(uint2 pixel, uint which)
{
    uint3 v = uint3(pixel.x | pixel.y << 16, number, which) * 1664525u + 1013904223u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    v ^= v >> 16u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    return (float3)(v >> 8u) / 16777216.0;
}
