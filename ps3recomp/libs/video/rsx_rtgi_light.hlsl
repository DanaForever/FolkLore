/* The scene with the traced light in it. Every surface has been drawn with the
 * game's one ambient colour, and how it answers to light is in `response`; so
 * what the traced light is more or less than that colour is added, as the
 * surface would have shown it. */
#include "rsx_rtgi_shared.hlsli"

Texture2D<float4> sceneDepth : register(t16);
Texture2D<float4> scene : register(t17);
Texture2D<float4> response : register(t18);
Texture2D<float4> normals : register(t19);
Texture2D<float3> sunlight : register(t20);
RWTexture2D<float4> output : register(u1);
RWTexture2D<float2> own : register(u2);     /* see rsx_rtgi_frame.own */
RWTexture2D<unorm float4> noise : register(u3);     /* ... and .noise */

/* How much of the sun does not get to a place, by `rays` rays to it. It is a
 * disc, so a shadow's edge gets softer with the distance to what casts it. */
float sunLost(uint2 pixel, float3 from, float least, uint rays)
{
    const float3 side = normalize(cross(sun, abs(sun.y) < 0.9 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0)));
    const float3 over = cross(sun, side);
    const float3 luck = chance(pixel, 0u);
    const float turned = noisy ? luck.x : pattern(pixel, 0.0);
    const float outward = noisy ? luck.y : pattern(pixel.yx, 47.0);     /* a shift alone would leave it tied to the other */
    float lost = 0.0;
    for (uint index = 0; index < rays; index++)
    {
        const float angle = 6.2831853 * frac(turned + index * 0.61803399);
        const float wide = sunWidth * sqrt((index + outward) / rays);
        lost += shaded(from, normalize(sun + wide * (cos(angle) * side + sin(angle) * over)), least);
    }
    return lost / rays;
}

/* The surface itself, from the two nearest neighbours in depth. */
float3 flatOf(uint2 pixel, float depth, float3 place, float3 direction)
{
    const bool2 first = pixel == 0u;
    const bool2 last = pixel + 1u >= (uint2)size;
    const float left = first.x ? 1.0e6 : sceneDepth[pixel - uint2(1, 0)].x;
    const float right = last.x ? 1.0e6 : sceneDepth[pixel + uint2(1, 0)].x;
    const float above = first.y ? 1.0e6 : sceneDepth[pixel - uint2(0, 1)].x;
    const float below = last.y ? 1.0e6 : sceneDepth[pixel + uint2(0, 1)].x;
    const float3 across = abs(left - depth) < abs(right - depth) ? place - placeOf(pixel - uint2(1, 0), left)
                                                                 : placeOf(pixel + uint2(1, 0), right) - place;
    const float3 down = abs(above - depth) < abs(below - depth) ? place - placeOf(pixel - uint2(0, 1), above)
                                                                : placeOf(pixel + uint2(0, 1), below) - place;
    float3 normal = cross(across, down);
    normal *= dot(normal, direction) > 0.0 ? -1.0 : 1.0;
    return dot(normal, normal) > 1.0e-12 ? normalize(normal) : -direction;
}

/* A pixel's colour, in the game's numbers, in so much `light` from everywhere
 * (as light adds up). `left`: what it has without the sun it has lost, in the
 * game's one ambient colour. `known`: how much of the light is known. */
float3 shown(uint kind, float3 left, float3 surface, float known, float3 light)
{
    const float3 found = toGame(light);
    /* More than the game's own light comes softly: the game adds light up as
     * the display shows it, where a little more is a lot. */
    const float3 traced = min(found, ambient + max(found - ambient, 0.0) / (1.0 + 1.25 * max(found - ambient, 0.0)));
    float3 change = 0.0;
    if (kind == 1u)
    {
        /* Less light never takes more than most of what is there: some plants
         * are drawn with less than none of the ambient colour, as a trick. */
        change = max(2.0 * known * surface * (traced - ambient), -0.7 * left);
        /* Without the game's coloured ambient light green leaves would turn
         * purple: what gets darker keeps most of its hue. Not at once where
         * the two are the same, or a line would be seen there. */
        const float3 weights = float3(0.2126, 0.7152, 0.0722);
        const float factor = dot(left + change, weights) / max(dot(left, weights), 1.0e-4);
        change = lerp(change, left * (factor - 1.0), 0.7 * (1.0 - smoothstep(0.9, 1.1, factor)));
    }
    else if (kind == 2u)
    {
        /* People's lights are not the place's. Half of them follow it. */
        change = 0.5 * known * left * (clamp((traced + 0.1) / (ambient + 0.1), 0.4, 1.8) - 1.0);
    }
    return left + change;
}

/* The light that comes to a place along one way. Chance picks it as light counts
 * on a surface, so the mean of many is all the light there is: round corners, off
 * bright walls, past leaves. `about`: what the probes say of it; `sure`: they do
 * say something. `keeps`: what is close by leaves of a light nobody knows the way
 * of (the game's lamps cast no shadows), as in rsx_rtgi_occlude.hlsl. */
float3 oneWay(uint2 pixel, uint which, float3 from, float3 normal, float3 flat, float3 about, bool sure, out float keeps)
{
    const float3 counts = float3(0.2126, 0.7152, 0.0722);
    const float3 luck = chance(pixel, which);
    const float3 side = normalize(cross(normal, abs(normal.y) < 0.9 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0)));
    const float angle = 6.2831853 * luck.y;
    float3 to = normal * sqrt(1.0 - luck.x) + sqrt(luck.x) * (cos(angle) * side + sin(angle) * cross(normal, side));
    /* A shape of few triangles is shaded rounder than it is: not into it. */
    const float above = dot(to, flat);
    to = above < 0.02 ? normalize(to + (0.02 - 2.0 * min(above, 0.0)) * flat) : to;
    keeps = 1.0;
    Hit hit;
    if (!castRay(from, to, farthest, hit))
    {
        return toLight(ambient);
    }
    /* Cards with holes are seen from both sides. People's own lights shine on nothing but them. */
    const bool front = hit.front || (hit.flags & (HOLES | LEAVES));
    const bool person = round(cellResponse[cellTexel(hit.cell, hit.corner)].a * 3.0) == 2.0;
    float3 light = !front ? 0.0 : person ? 0.2 * about : leaving(hit, from, to);
    /* Something small and very bright, seldom met, would leave single bright
     * pixels, and something in a colour the place has little of coloured ones. */
    const float all = max(dot(about, counts), 0.01);
    const float bright = dot(light, counts);
    light *= bright > 8.0 * all ? 8.0 * all / bright : 1.0;
    light = min(light, 16.0 * max(about, 0.25 * all));
    keeps = lerp(1.0, !front ? 0.0 : sure ? min(dot(light, counts) / all, 3.0) : 0.35, saturate((16.0 - hit.distance) / 10.0));
    return light;
}

/* How much of the sun every pixel of a group has lost, -1: none shines there;
 * and how far away it is. */
groupshared float2 groupLost[64];

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint inGroup : SV_GroupIndex)
{
    const uint2 pixel = id.xy;
    const float4 drawn = scene[pixel];
    const float depth = all(pixel < (uint2)size) ? sceneDepth[pixel].x : 1.0;
    const float4 answer = response[pixel];
    const uint kind = (uint)round(answer.a * 3.0);
    const bool changes = depth < 1.0 && (kind || view || noisy);
    float3 place = 0.0;
    float3 direction = 0.0;
    float3 normal = 0.0;
    if (changes)
    {
        place = placeOf(pixel, depth);
        direction = normalize(place - eye);
        normal = normals[pixel].xyz * 2.0 - 1.0;
        if (normals[pixel].a < 0.5)
        {
            normal = flatOf(pixel, depth, place, direction);    /* not known */
        }
        normal = dot(normal, normal) > 1.0e-12 ? normalize(normal) : -direction;
    }

    /* The sun: one ray from every pixel. Where those of a block of 4 x 4 do not
     * agree there is a shadow's edge, and more are sent. */
    float3 shine = sunlight[pixel];
    float3 surface = answer.rgb;
    if (normals[pixel].a > 0.5 && normals[pixel].a < 0.8)
    {
        shine = 2.0 * answer.rgb * plantSun;        /* see ld_rt_finish_shader: what is in `answer` is its colour */
        surface = answer.rgb * plantAnswer;
    }
    const float away = length(place - eye);
    /* Far away there are the haze, the clouds and the sea: painted, not lit. */
    const float near = 1.0 - smoothstep(1500.0, 2500.0, away);
    const bool sunny = changes && near > 0.0 && sunRays && sunReach > 0.0 && kind != 3u && any(shine > 0.002);
    const float3 above = place + normal * max(0.1, 0.001 * away);
    const float least = kind == 2u ? ITSELF : max(0.1, 0.001 * away);   /* not the blade of grass it starts on */
    bool edge = false;
    float lost = sunny ? sunLost(pixel, above, least, 1u) : -1.0;
    groupLost[inGroup] = float2(lost, away);
    GroupMemoryBarrierWithGroupSync();
    if (sunny && !noisy)
    {
        float low = 1.0;
        float high = 0.0;
        for (uint other = 0; other < 16u; other++)
        {
            const float theirs = groupLost[(inGroup & 36u) + (other & 3u) + ((other & 12u) << 1)].x;
            if (theirs >= 0.0)
            {
                low = min(low, theirs);
                high = max(high, theirs);
            }
        }
        edge = high > low + 0.25;
        if (edge)
        {
            lost = sunLost(pixel, above, least, sunRays);
        }
    }
    GroupMemoryBarrierWithGroupSync();      /* everyone has read the first ones */
    groupLost[inGroup].x = lost;
    GroupMemoryBarrierWithGroupSync();
    if (edge)
    {
        /* Neighbours on the same surface have sent theirs to other parts of the sun. */
        const int2 here = int2(inGroup & 7u, inGroup >> 3);
        float2 sum = float2(2.0 * lost, 2.0);
        for (int other = 0; other < 9; other++)
        {
            const int2 there = here + int2(other % 3, other / 3) - 1;
            if (other != 4 && all(there >= 0) && all(there < 8))
            {
                const float2 theirs = groupLost[there.y * 8 + there.x];
                if (theirs.x >= 0.0 && abs(theirs.y - away) < 0.01 * away)
                {
                    sum += float2(theirs.x, 1.0);
                }
            }
        }
        lost = sum.x / sum.y;
    }
    lost = max(lost, 0.0);

    float3 colour = drawn.rgb;
    float3 calm = drawn.rgb;        /* the same by the probes' light alone */
    float2 part = float2(0.0, 1.0);
    if (changes)
    {
        const float4 around = lightAt(place, normal, direction);
        const float3 about = around.rgb / max(around.a, 1.0e-3);
        const float3 counts = float3(0.2126, 0.7152, 0.0722);
        const float3 left = max(drawn.rgb - near * lost * shine, 0.0);
        colour = shown(kind, left, surface, near * around.a, about);
        calm = colour;
        if (noisy && near > 0.0)
        {
            /* One way's light in place of the probes'. The game adds its lights up
             * as a display shows them, and what comes after this gathers them as
             * light adds up: the mean is right only for something that goes evenly
             * with the light. So it is a straight line, through what the probes'
             * light gives and a quarter of it. */
            const bool sure = around.a > 0.05;
            const float3 smooth = max(about, max(0.05 * toLight(ambient), max(0.1 * dot(about, counts), 1.0e-4)));
            /* A blade of grass is taken for something that faces up. Started above
             * it the ray would still be in its plane, and meet it. */
            const float3 flat = flatOf(pixel, depth, place, direction);
            const float3 from = place + flat * max(0.1, 0.001 * away);
            float keeps;
            const float3 light = oneWay(pixel, 1u, from, normal, flat, smooth, sure, keeps);
            float3 made = toLight(colour);
            if (kind == 1u && sure)
            {
                const float3 here = toLight(shown(kind, left, surface, near * around.a, smooth));
                made = here + (light / smooth - 1.0) / 0.75 *
                                  (here - toLight(shown(kind, left, surface, near * around.a, 0.25 * smooth)));
            }
            /* What is neither from the sun nor from everywhere is from lamps, or
             * people's own; what is more than any lamp would make of the surface
             * it has of itself: a lit window, water. Nothing close by takes that away. */
            const float3 known = kind == 1u ? (1.0 - near * lost) * shine + max(2.0 * surface * ambient + colour - left, 0.0) : 0.0;
            const float lamps = saturate(min(dot(colour - known, counts), 8.0 * dot(surface, counts)) / max(dot(colour, counts), 1.0e-4));
            made *= 1.0 + lamps * saturate((1200.0 - away) / 1000.0) * (keeps - 1.0);
            colour = toGame(made);
        }
        part.x = kind != 3u && around.a > 0.05 ? dot(around.rgb / around.a, counts) : 0.0;
        if (sunny && kind == 1u)
        {
            /* What stands beside a place has cast its shadow from the sun already. Lamps cast none. */
            part.y = saturate(1.0 - dot((1.0 - near * lost) * shine, counts) / max(dot(colour, counts), 1.0e-4));
        }
        if (view == 1u)
        {
            colour = 0.5 * toGame(about);
        }
        else if (view == 2u)
        {
            colour = answer.rgb;
        }
        else if (view == 3u)
        {
            colour = 0.35 * (normal * 0.5 + 0.5);
        }
        else if (view == 4u)
        {
            colour = 0.25 + colour - left;
        }
        else if (view == 5u)
        {
            Hit hit;
            colour = castRay(eye, direction, 1.0e5, hit) ? cellLight[cellTexel(hit.cell, hit.corner)].rgb
                                                         : float3(0.35, 0.0, 0.35);
        }
        else if (view == 7u)
        {
            colour = (1.0 - lost) * shine;
        }
        else if (view == 6u)
        {
            colour = kind == 1u ? float3(0.1, 0.3, 0.1) : kind == 2u ? float3(0.35, 0.1, 0.1)
                   : kind == 3u ? float3(0.1, 0.1, 0.35) : float3(0.3, 0.3, 0.0);
            colour *= around.a;
        }
    }
    output[pixel] = float4(colour, drawn.a);
    own[pixel] = part;
    if (noisy)
    {
        noise[pixel] = float4(saturate(0.25 * (colour - calm) + 512.0 / 1023.0), 1.0);
    }
}
