/* Ambient occlusion by rays: what is close around a place keeps some of the
 * light off it that comes from everywhere, and sends some of its own. A part of
 * rsx_live_draw_ao.h: it takes the place of XeGTAO's main pass, and the same blur
 * comes after it.
 *
 * XeGTAO knows what the picture shows. Rays also meet what is outside it, behind
 * something in front or seen from behind, and grass and leaves by their shape:
 * those are cards with holes, which a depth buffer takes for boards (so XeGTAO
 * works without them). And they know what they meet: the light that leaves a
 * surface is in its cell, so a white wall takes less from a corner than a black
 * one, and one the sun shines on may even add to it. Without that the dark is in
 * the wrong places: against 1024 full rays from every pixel, in seven places,
 * plain occlusion (by rays or by XeGTAO) is hardly nearer to the truth than none
 * at all, and this is by a quarter, in corners by a third.
 *
 * What a ray meets counts less the farther away it is, and not at all from
 * `reach` on: from there the traced light has it right already.
 *
 * Ray traced ambient occlusion beside RTXGI's light is what NVIDIA's own sample
 * shows; this is written for this renderer and shares no code with it. */
#include "rsx_rtgi_rays.hlsli"

cbuffer Occlusion : register(b1)
{
    float reach;
    float full;                     /* up to here something counts fully */
    uint rays;                      /* from each pixel */
    uint squeeze;                   /* the scene's texels across for each pixel here */
    float beyond;                   /* from here on the haze hides it */
};
Texture2D<float4> sceneDepth : register(t16);       /* everything */
Texture2D<float4> solidDepth : register(t17);       /* without grass and leaves */
Texture2D<float4> normals : register(t18);
Texture2D<float2> own : register(t19);              /* how bright the light is already (rsx_rtgi_frame.own) */
RWTexture2D<uint> term : register(u1);

/* Nothing in the way. A number that Intel's last blur, which makes it half as
 * much again, leaves a whole one. */
static const float OPEN = 84.0;
/* What a surface sends back of the light that falls on it, where nobody knows;
 * and people, whose own lights shine on nothing but them. */
static const float SENDS_BACK = 0.35;
static const float PEOPLE_SEND_BACK = 0.2;

float counts(float distance)
{
    return saturate((reach - distance) / (reach - full));
}

/* What a place that a ray meets sends, for 1 that comes from everywhere: x as it
 * is drawn, y without the sun. `light`: how bright what comes from everywhere is,
 * as light adds up, 0 for not known. */
float2 sent(uint cell, float2 corner, float light)
{
    if (light <= 0.0)
    {
        return SENDS_BACK;
    }
    const uint2 texel = cellTexel(cell, corner);
    const float4 answer = cellResponse[texel];
    const float kind = round(answer.a * 3.0);
    if (kind == 2.0)
    {
        return PEOPLE_SEND_BACK;
    }
    float3 drawn = cellLight[texel].rgb;
    if (kind == 1.0)
    {
        /* It was drawn in the game's one ambient colour. It lies close by, so it
         * has about as much light as the place the ray comes from. */
        drawn += 2.0 * min(answer.rgb, 0.225) * (toGame(light.xxx) - ambient);
    }
    const float3 shine = kind == 3.0 ? 0.0 : cellSunlight[texel];     /* painted on: it stays */
    const float3 counts = float3(0.2126, 0.7152, 0.0722);
    return min(float2(dot(toLight(min(2.0 * drawn, brightest)), counts),
                      dot(toLight(min(2.0 * (drawn - shine), brightest)), counts)) / light, 3.0);
}

/* What comes to `from` out of `direction`, for 1 that comes from everywhere: with
 * the sun on what is met, and without. `met`: the place so far that it makes the
 * greatest difference to, and w how great. */
float2 found(float3 from, float3 direction, float light, inout float4 met)
{
    float through = 1.0;
    float3 sum = 0.0;               /* what is met, times how much it counts; and that */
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
            const uint cell = piece.x + query.CandidatePrimitiveIndex();
            const float dense = density(piece.y, cell, query.CandidateTriangleBarycentrics());
            if (dense > 0.95)
            {
                query.CommitNonOpaqueTriangleHit();
            }
            else
            {
                const float at = query.CandidateTriangleRayT();
                const float much = dense * counts(at);
                const float2 light2 = sent(cell, query.CandidateTriangleBarycentrics(), light);
                through *= 1.0 - much;
                sum += much * float3(light2, 1.0);
                const float sunny = much * (light2.x - light2.y);
                met = sunny > met.w ? float4(from + direction * max(at - 0.1, 0.0), sunny) : met;
            }
        }
    }
    if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
    {
        const uint4 piece = pieces[query.CommittedInstanceID() * MAX_PIECES + query.CommittedGeometryIndex()];
        const bool front = query.CommittedTriangleFrontFace() != ((piece.y & REVERSED) != 0u) || (piece.y & TWO_SIDED) != 0u;
        const float at = query.CommittedRayT();
        const float much = counts(at);
        const float2 light2 = front ? sent(piece.x + query.CommittedPrimitiveIndex(), query.CommittedTriangleBarycentrics(),
                                           light) : 0.0;
        through = min(through, 1.0 - much);
        sum += much * float3(light2, 1.0);
        const float sunny = much * (light2.x - light2.y);
        met = sunny > met.w ? float4(from + direction * max(at - 0.1, 0.0), sunny) : met;
    }
    return through + (1.0 - through) * (sum.z > 0.0 ? sum.xy / sum.z : 0.0);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const uint2 pixel = id.xy;
    const uint2 last = uint2((uint)size.x / squeeze, (uint)size.y) - 1u;
    if (any(pixel > last))
    {
        return;
    }
    const float depth = solidDepth[pixel].x;
    const float away = depthToDistance.y / (depth - depthToDistance.x);
    if (depth >= 1.0 || away > min(farthest, beyond))
    {
        term[pixel] = (uint)OPEN;
        return;
    }
    const uint2 texel = uint2(pixel.x * squeeze, pixel.y);
    const float3 place = placeOf(texel, depth);
    const float3 direction = normalize(place - eye);

    /* The surface itself, from the two nearest neighbours in depth. */
    const float left = pixel.x ? solidDepth[pixel - uint2(1, 0)].x : 1.0e6;
    const float right = pixel.x < last.x ? solidDepth[pixel + uint2(1, 0)].x : 1.0e6;
    const float above = pixel.y ? solidDepth[pixel - uint2(0, 1)].x : 1.0e6;
    const float below = pixel.y < last.y ? solidDepth[pixel + uint2(0, 1)].x : 1.0e6;
    const float3 across = abs(left - depth) < abs(right - depth) ? place - placeOf(texel - uint2(squeeze, 0), left)
                                                                 : placeOf(texel + uint2(squeeze, 0), right) - place;
    const float3 down = abs(above - depth) < abs(below - depth) ? place - placeOf(texel - uint2(0, 1), above)
                                                                : placeOf(texel + uint2(0, 1), below) - place;
    float3 flat = cross(across, down);
    flat = dot(flat, flat) > 1.0e-12 ? normalize(flat) : -direction;
    flat = dot(flat, direction) > 0.0 ? -flat : flat;

    /* ... and as it is meant to look, where that is known and no blade of grass is in front. */
    const float4 known = normals[texel];
    float3 normal = known.xyz * 2.0 - 1.0;
    normal = dot(normal, normal) > 1.0e-6 ? normalize(normal) : flat;
    if (known.a < 0.9 || sceneDepth[texel].x < depth || dot(normal, flat) < 0.3)
    {
        normal = flat;
    }

    /* Evenly over the half sphere, more of them the steeper they stand: as light
     * from everywhere counts on a surface. */
    const float3 side = normalize(cross(normal, abs(normal.y) < 0.9 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0)));
    const float3 over = cross(normal, side);
    const float outward = pattern(pixel, 0.0);
    const float turned = pattern(pixel.yx, 47.0);
    const float least = max(0.1, 0.001 * away);
    const float3 from = place + flat * least;
    const float light = own[texel].x;
    float2 sum = 0.0;
    float4 met = 0.0;
    for (uint index = 0; index < rays; index++)
    {
        const float part = ((float)index + outward) / (float)rays;
        const float angle = 6.2831853 * frac(turned + (float)index * 0.61803399);
        float3 to = normal * sqrt(1.0 - part) + sqrt(part) * (cos(angle) * side + sin(angle) * over);
        /* A shape of few triangles is shaded rounder than it is: not into it. */
        const float above2 = dot(to, flat);
        to = above2 < 0.02 ? normalize(to + (0.02 - 2.0 * min(above2, 0.0)) * flat) : to;
        sum += found(from, to, light, met);
    }
    /* Whether the sun gets there: one place stands for all of them. */
    const float lost = met.w > 0.02 && sunReach > 0.0 ? shaded(met.xyz, sun, 0.0) : 0.0;
    term[pixel] = (uint)(min(lerp(sum.x, sum.y, lost) / (float)rays * OPEN, 255.0) + 0.5);
}
