/* What a mirrored ray finds, in place of the cube map the game's shader took its
 * reflection from. The scene's colour goes up with the cube's in a straight line,
 * so it changes by share * found - taken. A ray that finds nothing changes
 * nothing: there the game's own reflection stays. So it does where it is the
 * brighter one, but for people: the glow in the painted panorama has no place
 * in the world a ray could find it at, and rock in its place made water dull. */
#include "rsx_rtgi_shared.hlsli"

cbuffer Reflection : register(b1)
{
    float reach;                    /* nothing further away counts, */
    float full;                     /* ... up to here it does fully */
    uint cellsLit;                  /* the probes' light on the cells is of this run */
    uint show;                      /* 1 found, 2 taken, 3 share, 4 direction, 5 distance, 6 kind, 7 out of the picture, 8 found = the cube's, 9 found = 0 */
};
Texture2D<float> sceneDepth : register(t16);
Texture2D<float4> scene : register(t17);
Texture2D<float4> shares : register(t18);       /* what the scene gains for each 1 of the cube's colour */
Texture2D<float4> records : register(t19);      /* folded direction, distance, 1 + packed normal; w 0: none */
Texture2D<float4> taken : register(t20);        /* share * the cube's colour: what of it is in the scene */
RWTexture2D<float4> output : register(u1);

float3 unfold(float2 e)
{
    float3 v = float3(e, 1.0 - abs(e.x) - abs(e.y));
    const float t = saturate(-v.z);
    v.xy += float2(v.x >= 0.0 ? -t : t, v.y >= 0.0 ? -t : t);
    return normalize(v);
}

/* placeOf, from the distance itself. */
float3 placeAt(uint2 pixel, float away)
{
    const float2 ndc = ((float2)pixel + 0.5) * pixelSize * float2(2.0, -2.0) + float2(-1.0, 1.0);
    return mul(clipToWorld, float4((ndc - clipOffset) / clipScale * away, away, 1.0));
}

/* A place in the world as the picture shows it; a: how sure it is that it does. */
float4 inPicture(float3 place)
{
    const float3 across = float3(clipToWorld._m00, clipToWorld._m10, clipToWorld._m20);
    const float3 up = float3(clipToWorld._m01, clipToWorld._m11, clipToWorld._m21);
    const float3 ahead = float3(clipToWorld._m02, clipToWorld._m12, clipToWorld._m22);
    const float3 from = place - eye;
    const float whole = dot(across, cross(up, ahead));
    const float away = dot(from, cross(across, up)) / whole;
    if (!(away > 0.5))
    {
        return 0.0;
    }
    const float2 ndc = float2(dot(from, cross(up, ahead)), dot(from, cross(ahead, across))) / whole / away * clipScale + clipOffset;
    const float2 uv = ndc * float2(0.5, -0.5) + 0.5;
    const float2 inside = smoothstep(0.0, 0.05, min(uv, 1.0 - uv));
    const float edge = inside.x * inside.y;
    if (edge <= 0.0)
    {
        return 0.0;
    }
    const float depth = sceneDepth[(uint2)(uv * size)];
    const float there = depthToDistance.y / (depth - depthToDistance.x);
    const float apart = abs(there - away) / (0.01 * away + 0.3);
    return float4(2.0 * scene.SampleLevel(linearClamp, uv, 0.0).rgb, edge * (1.0 - smoothstep(0.5, 1.0, apart)));
}

/* leaving (rsx_rtgi_shared.hlsli) for the eye: in the game's numbers, and people as they are drawn. */
float3 seenIn(Hit hit, float3 from, float3 to, out float kind)
{
    const uint2 texel = cellTexel(hit.cell, hit.corner);
    const float4 response = cellResponse[texel];
    kind = round(response.a * 3.0);
    const float2 inside = ((float2)(uint2(hit.cell % CELLS_ACROSS, hit.cell / CELLS_ACROSS) * CELL) +
                           clamp(hit.corner * (float)CELL, 0.5, CELL - 0.5)) / CELLS_SIZE;
    float3 game = cellLight.SampleLevel(linearClamp, inside, 0.0).rgb;
    if (cellsLit != 0u)
    {
        const uint at = hit.cell * 48u;
        const float3 first = asfloat(corners.Load3(at));
        float3 normal = cross(asfloat(corners.Load3(at + 16u)) - first, asfloat(corners.Load3(at + 32u)) - first);
        const bool behind = dot(normal, to) > 0.0;
        normal = normalize(behind ? -normal : normal);
        if (sunRays != 0u && sunReach > 0.0 && kind != 3.0)     /* shadows only where the scene has them */
        {
            const float3 sunlight = cellSunlight.SampleLevel(linearClamp, inside, 0.0);
            if (any(sunlight > 0.004))
            {
                game -= sunlight * shaded(from + to * hit.distance + normal * 0.05, sun, kind == 2.0 ? ITSELF : 0.0);
            }
        }
        if (kind == 1.0)
        {
            game += 2.0 * min(response.rgb, 0.225) * (2.0 * cellAround[aroundTexel(hit.cell, hit.corner, behind)] - ambient);
        }
    }
    return 2.0 * game;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const uint2 pixel = id.xy;
    if (any(pixel >= (uint2)size))
    {
        return;
    }
    const float4 drawn = scene[pixel];
    const float4 record = records[pixel];
    float3 colour = drawn.rgb;
    [branch] if (record.w > 0.5)
    {
        const float away = record.z;
        const float depth = sceneDepth[pixel];
        /* Not behind what is solid there now: true for a solid surface that is still
         * seen, and for a blended one that nothing solid has covered. */
        const float mine = depthToDistance.x + depthToDistance.y / away;
        const float near = 1.0 - smoothstep(1500.0, 2500.0, away);      /* as the light (rsx_rtgi_light.hlsl) */
        const float3 share = shares[pixel].rgb;
        [branch] if (near > 0.0 && any(share > 0.0005) && (depth >= 1.0 || mine <= depth + 4.0e-7 + 5.0e-4 * (1.0 - depth)))
        {
            const float3 was = taken[pixel].rgb;
            const float3 cube = was / max(share, 0.0005);
            const float3 place = placeAt(pixel, away);
            const float3 seenFrom = normalize(place - eye);
            const uint packed = (uint)record.w - 1u;
            float3 normal = unfold(float2(packed & 4095u, packed >> 12u) / 4095.0 * 2.0 - 1.0);
            normal = dot(normal, seenFrom) > 0.0 ? -normal : normal;
            float3 to = unfold(record.xy);
            /* Ripples turn some of them into the surface: those go along it. (Mirrored out of it they would draw
             * lines where they turn: only there the horizon would be seen.) */
            const float up = dot(to, normal);
            to = normalize(to + max(0.04 - up, 0.0) * normal);
            const float3 from = place + normal * max(0.1, 0.001 * away);
            Hit hit = (Hit)0;
            float kind = 0.0;
            float counts = 0.0;
            float pictured = 0.0;
            float3 found = 0.0;
            if (castRay(from, to, reach, hit))
            {
                if (hit.front || (hit.flags & (HOLES | LEAVES)) != 0u)
                {
                    found = seenIn(hit, from, to, kind);
                    const float4 there = inPicture(from + to * hit.distance);     /* finer than its cell */
                    pictured = there.a;
                    found = lerp(found, there.rgb, pictured);
                    const bool broken = any(isnan(found)) || any(isinf(found));
                    found = broken ? cube : clamp(found, 0.0, brightest);
                    counts = broken ? 0.0 : near * (1.0 - smoothstep(full, reach, hit.distance));
                }
            }
            if (show == 8u || show == 9u)       /* tests: 8 has to change nothing, 9 leaves the surface without a reflection */
            {
                found = show == 8u ? cube : 0.0;
                counts = 1.0;
            }
            if (counts > 0.0)
            {
                float3 change = share * found - was;
                change = kind == 2.0 || show >= 8u ? change : max(change, 0.0);
                colour = max(drawn.rgb + counts * change, 0.0);
            }
            if (show != 0u && show < 8u)
            {
                colour = show == 1u ? 0.5 * found * counts : show == 2u ? 0.5 * cube : show == 3u ? share
                       : show == 4u ? 0.35 * (to * 0.5 + 0.5) : show == 5u ? (0.5 * hit.distance / reach).xxx
                       : show == 7u ? 0.5 * float3(pictured, counts, 0.0)
                       : kind == 1.0 ? float3(0.1, 0.3, 0.1) : kind == 2.0 ? float3(0.35, 0.1, 0.1)
                       : kind == 3.0 ? float3(0.1, 0.1, 0.35) : float3(0.3, 0.3, 0.0);
            }
        }
    }
    output[pixel] = float4(colour, drawn.a);
}
