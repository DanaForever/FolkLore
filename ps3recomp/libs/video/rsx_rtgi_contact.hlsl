/* Contact-hardening for the game's stencil shadows: how far away what casts
 * them is. A part of the shadow quad's passes in rsx_live_draw.c
 * (ld_contact_draw), which blur the game's hard shadow by what this finds.
 *
 * The game's shadows of people are volumes in the stencil, and one quad darkens
 * where they are. Their edges are as sharp at the feet as at the head's shadow
 * far away. A light that is a disc, as the traced sun (sunLost,
 * rsx_rtgi_light.hlsl), makes an edge that is wider the further away what casts
 * it is. So from every block of 4 x 4 pixels one ray goes toward the game's
 * shadow light, from the shadowed pixel nearest the middle; it meets nothing but
 * people (RSX_RTGI_PEOPLE), and the nearest one it meets says how wide the edge
 * is there: a Gaussian with the disc's second moment, sigma = radius / 2 x the
 * distance, in the scene's texels across and down by what one texel covers of
 * the surface there. 0 when nobody was met: the low shapes of the volumes do not
 * match the people's own everywhere. */
#include "rsx_rtgi_rays.hlsli"

cbuffer Contact : register(b1)
{
    float4 lights[4];               /* xyz - place * w points to a light, in the rays' world */
    uint lightCount;
    float reach;                    /* nothing further away casts a shadow */
    float discRadius;               /* the light's disc, one unit away */
    float rayStart;                 /* the rays' TMin */
    uint instances;                 /* the masks of the instances to go through */
};
Texture2D<float> sceneDepth : register(t16);
Texture2D<float> marks : register(t17);             /* 1: the game's shadow falls there */
Texture2D<float4> response : register(t18);         /* a: what kind of thing a pixel is (rsx_rtgi.h) */
RWTexture2D<float4> blockers : register(u1);        /* sigma across and down (0: nobody met), the shadow's share, 0 */

bool someone(uint2 pixel)
{
    return round(response[pixel].a * 3.0) == 2.0;
}

/* How far away the nearest of the people is along the way; -1: nobody there. */
float personAt(float3 from, float3 direction, float most)
{
    RayDesc ray;
    ray.Origin = from;
    ray.Direction = direction;
    ray.TMin = rayStart;
    ray.TMax = most;
    RayQuery<RAY_FLAG_FORCE_NON_OPAQUE> query;
    query.TraceRayInline(structure, RAY_FLAG_NONE, instances, ray);
    while (query.Proceed())
    {
        const uint4 piece = pieces[query.CandidateInstanceID() * MAX_PIECES + query.CandidateGeometryIndex()];
        /* Hair and cloth with holes count where they are mostly there. */
        if ((piece.y & PEOPLE) != 0u &&
            ((piece.y & (HOLES | BLENDED)) == 0u ||
             density(piece.y, piece.x + query.CandidatePrimitiveIndex(), query.CandidateTriangleBarycentrics()) > 0.5))
        {
            query.CommitNonOpaqueTriangleHit();     /* TMax becomes this: the nearest is kept */
        }
    }
    return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? query.CommittedRayT() : -1.0;
}

/* What one texel covers of the surface along `axis`, in units of the world: to
 * the neighbour nearer in depth, as flatOf does (rsx_rtgi_light.hlsl). */
float stepAlong(uint2 pixel, int2 axis, float depth, float3 place)
{
    const int2 last = (int2)size - 1;
    const int2 before = (int2)pixel - axis;
    const int2 after = (int2)pixel + axis;
    /* Never a person's own pixel: beside a foot that would be the foot, and the step
     * across the ground would come out as nothing (a width without end). */
    const float depthBefore = all(before >= 0) && !someone((uint2)before) ? sceneDepth[(uint2)before] : 1.0e6;
    const float depthAfter = all(after <= last) && !someone((uint2)after) ? sceneDepth[(uint2)after] : 1.0e6;
    if (depthBefore >= 1.0 && depthAfter >= 1.0)
    {
        return 1.0e6;                               /* no ground beside it: the narrowest edge */
    }
    const bool takeBefore = abs(depthBefore - depth) < abs(depthAfter - depth);
    const int2 other = takeBefore ? before : after;
    const float otherDepth = takeBefore ? depthBefore : depthAfter;
    return length(placeOf((uint2)other, otherDepth < 1.0 ? otherDepth : depth) - place);
}

/* Where the ray met nobody, the low shape of the volume was wider than the person
 * (it is, around the feet): the shadow there is at the person's own foot. So the
 * nearest of the people's own pixels around, within `near` units of the world,
 * says how far away what casts it is; -1: nobody that close. */
float nearPerson(uint2 pixel, float depth, float3 place, float near)
{
    const float texel = max(stepAlong(pixel, int2(1, 0), depth, place), 1.0e-4);
    const float radius = clamp(near / texel, 2.0, 96.0);
    const int2 last = (int2)size - 1;
    float best = 1.0e9;
    [loop] for (uint ring = 1u; ring <= 4u; ring++)
    {
        [loop] for (uint step = 0u; step < 12u; step++)
        {
            const float angle = (step + 0.5 * (ring & 1u)) * 0.5235988;
            const int2 at = clamp((int2)pixel + (int2)round(radius * 0.25 * ring * float2(cos(angle), sin(angle))), int2(0, 0), last);
            if (someone((uint2)at))
            {
                const float atDepth = sceneDepth[(uint2)at];
                if (atDepth < 1.0)
                {
                    best = min(best, length(placeOf((uint2)at, atDepth) - place));
                }
            }
        }
    }
    return best < near ? best : -1.0;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const uint2 block = id.xy;
    if (any(block >= ((uint2)size + 3u) / 4u))
    {
        return;
    }
    /* The block's shadowed pixels, but people's own: their shadow stays the game's. */
    uint shadowed = 0;
    uint2 chosen = 0;
    float best = 1.0e9;
    [unroll] for (uint index = 0; index < 16u; index++)
    {
        const uint2 pixel = block * 4u + uint2(index & 3u, index >> 2u);
        if (all(pixel < (uint2)size) && marks[pixel] > 0.75 && !someone(pixel))
        {
            shadowed++;
            const float2 off = float2(index & 3u, index >> 2u) - 1.5;
            if (dot(off, off) < best)
            {
                best = dot(off, off);
                chosen = pixel;
            }
        }
    }
    float4 result = float4(0.0, 0.0, (float)shadowed / 16.0, 0.0);
    const float depth = shadowed > 0u ? sceneDepth[chosen] : 1.0;
    if (depth < 1.0)
    {
        const float3 place = placeOf(chosen, depth);
        float found = -1.0;
        for (uint light = 0; light < min(lightCount, 4u); light++)
        {
            const float3 toward = lights[light].xyz - place * lights[light].w;
            const float far2 = dot(toward, toward);
            if (far2 > 1.0e-8)
            {
                const float most = lights[light].w > 0.0 ? min(reach, sqrt(far2)) : reach;
                const float at = personAt(place, toward * rsqrt(far2), most);
                found = at >= 0.0 && (found < 0.0 || at < found) ? at : found;
            }
        }
        if (found < 0.0)
        {
            found = nearPerson(chosen, depth, place, 3.0);     /* 3 units: 30 cm */
        }
        if (found >= 0.0)
        {
            const float sigma = 0.5 * discRadius * found;     /* a disc's edge as a Gaussian: sigma = radius / 2 */
            result.xy = max(sigma / max(float2(stepAlong(chosen, int2(1, 0), depth, place),
                                               stepAlong(chosen, int2(0, 1), depth, place)), 1.0e-6), 1.0e-3);
        }
    }
    blockers[block] = result;
}
