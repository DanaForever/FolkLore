/*
 * rsx_live_draw_warp.h -- frame warp for the live D3D12 renderer, the part of
 * "NVIDIA Reflex + Frame Warp" that is not NVIDIA's. A part of rsx_live_draw.c,
 * which includes it once and whose static state it uses.
 *
 * A picture is seen some 30 ms after the controller was read for it, and the
 * camera in it is as old. Reflex 2 turns the finished picture to a newer camera
 * right before it is shown. This does the same a little earlier: when the scene
 * is complete and before the game's first UI draw (ld_fg_make), both the frame
 * and the one that frame generation made are turned to where the camera will
 * be when they are seen. That can be known, because the title tells how its
 * camera moves on (rsx_live_draw_camera.h), and Folklore's only follows the
 * stick over a quarter of a second: 33 ms ahead it is off by 0.03 degrees on
 * average, two pixels of 3840. The UI is drawn afterwards and stays where it is.
 *
 * Turning means turning around the player, as the game does it: things at
 * different distances move by different amounts, so every pixel is moved by its
 * depth (four compute passes: empty, spread, settle, fetch). What nothing has
 * moved to was hidden or outside the picture; there the background beside it
 * goes on, mirrored, and softer the farther in. A made picture shows everything
 * half way between two frames. It has no depth of its own, so the frame's is
 * carried back that half along its motion first: the turn is the only thing that
 * is added, and what walks or runs stays half way.
 *
 * The game turns its camera by the time the frame before took, so it lags where
 * a frame takes longer and jumps in the next one. The picture is turned by that
 * much more or less as well, and the camera goes on evenly.
 *
 * When the camera is not the player's any more in the middle of a turn (a
 * script stops it, another kind of camera takes over), what the pictures are
 * ahead by is given back over a quarter of a second, as the game lets a turn run
 * out. Only a cut ends it at once.
 *
 * NVIDIA's own runtime for this (nvngx_latewarp.dll 310.7, NGX feature 15) runs
 * here as well and was tried on recorded turns against the frames that really
 * came next. It moves whole pixels and leaves the old picture wherever
 * something is uncovered, which doubles the outline of everything in front:
 * 10.3 and 12.1 of 1023 steps off on average one frame ahead in two realms,
 * these passes 7.0 and 6.1, and 37 and 85 without any.
 */

/* Further than this a picture is not turned (2 degrees), and once more as far
 * after a frame that came late: a strip at its side as wide as that has never
 * been drawn. */
#define LD_WARP_MOST 0.035
#define LD_WARP_CONSTANTS 60u
/* No picture is turned for a time farther ahead than this, nor where frames take
 * longer, in seconds. */
#define LD_WARP_LONGEST 0.05
/* The stick counts as it was on average over this time, seconds: held right at
 * the edge of its dead zone it would shake the picture. */
#define LD_WARP_STICK_TIME 0.05

typedef struct {
    ID3D12RootSignature* signature;
    ID3D12PipelineState* passes[4];
    ID3D12Resource* nearest;      /* all three rest in UNORDERED_ACCESS */
    ID3D12Resource* plan;
    ID3D12Resource* result;
    u32 width, height;
    DXGI_FORMAT format;
    int refused;                  /* could not be made: not tried again until it is turned off and on */
    double strength;              /* 0-1: grows over some frames where it may begin */
    double strengthBefore;        /* ... and for the last frame */
    double left[2];               /* yaw and pitch that are still being given back, after the player's camera ended */
    double ahead[2];              /* what the last frame was turned by */
    const char* why;              /* the last scene was left as it is, for this reason; NULL: it was not */
    u32 frame;                    /* ... and which one that was (g_ld_frames) */
    /* For the [warp] log lines. */
    u32 statTurned;
    u32 statStill;
    u32 statLeft;
    double statSum;
    double statMost;
    double statAge;
    double statKept;
    u64 statSince;
} ld_warp_state;

static ld_warp_state g_ld_warp;
/* From reading the controller to the frame's own picture on the screen, in
 * microseconds (ld_note_delay); 0: not measured yet. */
static volatile LONG g_ld_shown_after = 0;

static int ld_warp_chosen(void)
{
    static LONG forced = -2;
    if (forced == -2)
    {
        const char* text = getenv("LD_WARP");        /* a test: 0 or 1, whatever the setting */
        forced = text && *text ? atoi(text) : -1;
    }
    return forced >= 0 ? forced != 0 : InterlockedCompareExchange(&g_ld_requested_limiter, 0, 0) == RSX_LIMITER_REFLEX_WARP;
}

static int ld_warp_wanted(void)
{
    return ld_warp_chosen() && !g_ld_warp.refused && g.dlss_w != 0u;
}

/* For the menu: what it does now, and in `why` the reason if there is one. */
static const char* ld_warp_says(const char** why)
{
    const ld_warp_state* warp = &g_ld_warp;
    const int known = InterlockedCompareExchangePointer((PVOID volatile*)&g_ld_camera_source, NULL, NULL) != NULL;
    const char* stops =
        warp->refused                                             ? "it could not be set up on this card"
        : !known                                                  ? "this release of the game is not known well enough"
        : !g.dlss_w                                               ? "it needs DLSS, DLAA for example, when the game is started"
        : g_ld_dlss.failed                                        ? "DLSS failed while the game was running"
        : g_ld_hdr_frame_active && !ld_float_targets_active()     ? "HDR was turned on while the game runs. Start it again for both"
                                                                  : NULL;
    *why = stops                               ? stops
           : g_ld_frames - warp->frame > 30u   ? "no 3D scene"
                                               : warp->why;
    return stops ? "not available" : *why ? "waiting" : "on";
}

/* What all four passes share, then each of them. */
#define LD_WARP_SHARED_HLSL \
    "cbuffer WarpConstants : register(b0)\n" \
    "{\n" \
    "    row_major float4x4 toShown;   /* clip space of the picture -> as it is shown; points are columns, z as the depth buffer has it */\n" \
    "    row_major float4x4 toDrawn;   /* ... and back */\n" \
    "    row_major float4x4 toBefore;  /* clip space of the frame the depth is of -> of the one before it */\n" \
    "    float2 size;                  /* of the picture */\n" \
    "    float2 away;                  /* which way what is far moves past what is near, in pixels, as long as one */\n" \
    "    float between;                /* the picture is a made one, so far on the way back to the frame before; 0: it is the frame itself */\n" \
    "    float2 depthShift;            /* where a pixel's depth lies: how far the frame was shifted for DLSS, in the depth's pixels, */\n" \
    "    float unused;\n" \
    "    float2 motionScale;           /* motion's unit in pixels */\n" \
    "    float2 depthScale;            /* ... and the depth's size over the picture's */\n" \
    "};\n" \
    "Texture2D<float> depth : register(t0);          /* 0 near, 1 far */\n" \
    "Texture2D<uint> nearestIn : register(t1);\n" \
    "Texture2D<uint> planIn : register(t2);\n" \
    "Texture2D<float4> scene : register(t3);\n" \
    "Texture2D<float2> motion : register(t4);        /* from a pixel of the frame to its place in the one before */\n" \
    "Texture2D<float4> frame : register(t5);         /* with `between`: the frame the depth is of */\n" \
    "RWTexture2D<uint> nearest : register(u0);       /* the depth as it will be shown, as bits: they sort like the numbers */\n" \
    "RWTexture2D<uint> plan : register(u1);          /* ... with the cracks closed; or, with the highest bit, what to go on with where nothing is */\n" \
    "RWTexture2D<float4> result : register(u2);\n" \
    "SamplerState linearClamp : register(s0);\n" \
    "\n" \
    "static const uint kNothing = 0xFFFFFFFFu;\n" \
    "static const int kSearch = 384;\n" \
    "static const float kApart = 1.12;               /* that much nearer is another thing */\n" \
    "static const float kSoften = 0.5;               /* a filled place is blurred by so much of how far in it is */\n" \
    "\n" \
    "float4 carried(row_major float4x4 turn, float2 at, float z)\n" \
    "{\n" \
    "    return mul(turn, float4(at / size * float2(2.0, -2.0) + float2(-1.0, 1.0), z, 1.0));\n" \
    "}\n" \
    "\n" \
    "float2 pixelOf(float4 clip)\n" \
    "{\n" \
    "    return (clip.xy / clip.w * float2(0.5, -0.5) + 0.5) * size;\n" \
    "}\n" \
    "\n" \
    "/* Directions beside `away`, the first two its own and the other way. */\n" \
    "static const float2 kAround[8] = {{1.0, 0.0}, {-1.0, 0.0}, {0.0, 1.0}, {0.0, -1.0}, {0.7071, 0.7071}, {0.7071, -0.7071}, {-0.7071, 0.7071}, {-0.7071, -0.7071}};\n" \
    "\n" \
    "/* The pixel of the depth, and of the motion, for one of the frame. */\n" \
    "int2 texelOf(int2 pixel)\n" \
    "{\n" \
    "    const float2 at = ((float2)clamp(pixel, 0, (int2)size - 1) + 0.5) * depthScale + depthShift;\n" \
    "    return clamp(int2(floor(at)), 0, int2(size * depthScale) - 1);\n" \
    "}\n" \
    "\n" \
    "/* Almost one over the distance: large is near. */\n" \
    "float closeness(int2 pixel)\n" \
    "{\n" \
    "    return 1.0 - depth[texelOf(pixel)];\n" \
    "}\n" \
    "\n" \
    "/* From a pixel of the frame to its place in the picture made between it and the one before. */\n" \
    "float2 wayBack(int2 pixel)\n" \
    "{\n" \
    "    return between * motion[texelOf(pixel)] * motionScale;\n" \
    "}\n" \
    "\n" \
    "uint shown(int2 pixel)\n" \
    "{\n" \
    "    return any(pixel < 0) || any(pixel >= (int2)size) ? kNothing : nearestIn[pixel];\n" \
    "}\n" \
    "\n" \
    "/* ... with the cracks closed that open where something is spread a little: both\n" \
    " * sides are there, and between them is nothing, or something far behind. */\n" \
    "uint whole(int2 pixel)\n" \
    "{\n" \
    "    const uint here = shown(pixel);\n" \
    "    const uint left = shown(pixel - int2(1, 0));\n" \
    "    const uint right = shown(pixel + int2(1, 0));\n" \
    "    const uint above = shown(pixel - int2(0, 1));\n" \
    "    const uint below = shown(pixel + int2(0, 1));\n" \
    "    uint sides = kNothing;\n" \
    "    if (left != kNothing && right != kNothing)\n" \
    "    {\n" \
    "        sides = max(left, right);\n" \
    "    }\n" \
    "    if (above != kNothing && below != kNothing)\n" \
    "    {\n" \
    "        sides = min(sides, max(above, below));\n" \
    "    }\n" \
    "    if (sides != kNothing && (here == kNothing || 1.0 - asfloat(sides) > 1.08 * (1.0 - asfloat(here))))\n" \
    "    {\n" \
    "        return sides;\n" \
    "    }\n" \
    "    return here;\n" \
    "}\n"

static const char* const k_ld_warp_hlsl[4] = {
    /* empty */
    LD_WARP_SHARED_HLSL
    "[numthreads(8, 8, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "    nearest[id.xy] = kNothing;\n"
    "}\n",
    /* spread */
    LD_WARP_SHARED_HLSL
    "/* Every pixel goes to its new place; the nearest stays. The last pixel of what\n"
    " * is behind something has some of its colour in it, the soft edge of its\n"
    " * outline: it goes with what is in front. */\n"
    "[numthreads(8, 8, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "    const int2 pixel = int2(id.xy);\n"
    "    if (any(pixel >= (int2)size))\n"
    "    {\n"
    "        return;\n"
    "    }\n"
    "    const float own = closeness(pixel);\n"
    "    const float left = closeness(pixel - int2(1, 0));\n"
    "    const float right = closeness(pixel + int2(1, 0));\n"
    "    const float above = closeness(pixel - int2(0, 1));\n"
    "    const float below = closeness(pixel + int2(0, 1));\n"
    "    float here = own;\n"
    "    int2 with = pixel;\n"
    "    if (max(left, right) > kApart * own + 1.0e-6 && min(left, right) < 1.04 * own + 1.0e-6)\n"
    "    {\n"
    "        here = max(left, right);\n"
    "        with = pixel + int2(left > right ? -1 : 1, 0);\n"
    "    }\n"
    "    if (max(above, below) > kApart * own + 1.0e-6 && min(above, below) < 1.04 * own + 1.0e-6 && max(above, below) > here)\n"
    "    {\n"
    "        here = max(above, below);\n"
    "        with = pixel + int2(0, above > below ? -1 : 1);\n"
    "    }\n"
    "    float2 from = (float2)pixel + 0.5;\n"
    "    float z = 1.0 - here;\n"
    "    [branch] if (between > 0.0)\n"
    "    {\n"
    "        /* In a made picture it is elsewhere, and a little nearer or farther. */\n"
    "        const float4 before = carried(toBefore, from, z);\n"
    "        z = before.w > 0.0 ? lerp(z, saturate(before.z / before.w), between) : z;\n"
    "        from += wayBack(with);\n"
    "    }\n"
    "    const float4 clip = carried(toShown, from, z);\n"
    "    const float2 at = pixelOf(clip);\n"
    "    if (clip.w <= 0.0 || any(at < 0.0) || any(at >= size))\n"
    "    {\n"
    "        return;\n"
    "    }\n"
    "    uint previous;\n"
    "    InterlockedMin(nearest[(uint2)at], asuint(saturate(clip.z / clip.w)), previous);\n"
    "}\n",
    /* settle */
    LD_WARP_SHARED_HLSL
    "/* From a hole on, going `way`: how far it is to the first thing that is there,\n"
    " * and how close that is. 0: nothing before the edge of the picture. It looks at\n"
    " * every pixel at first, then at fewer and fewer, and goes back to the first. */\n"
    "int ground(int2 pixel, float2 way, int most, out float close)\n"
    "{\n"
    "    close = 0.0;\n"
    "    int stride = 1;\n"
    "    [loop] for (int steps = 1; steps <= most; steps += stride)\n"
    "    {\n"
    "        const int2 at = pixel + int2(round(way * steps));\n"
    "        if (any(at < 0) || any(at >= (int2)size))\n"
    "        {\n"
    "            return 0;\n"
    "        }\n"
    "        if (nearestIn[at] != kNothing)\n"
    "        {\n"
    "            const uint beyond = whole(at + int2(round(way * 2.0)));\n"
    "            if (beyond != kNothing)\n"
    "            {\n"
    "                close = 1.0 - asfloat(beyond);\n"
    "                int first = steps;\n"
    "                [loop] for (int back = 1; back < stride; back++)\n"
    "                {\n"
    "                    if (nearestIn[pixel + int2(round(way * (steps - back)))] == kNothing)\n"
    "                    {\n"
    "                        break;\n"
    "                    }\n"
    "                    first = steps - back;\n"
    "                }\n"
    "                return first + 2;\n"
    "            }\n"
    "        }\n"
    "        stride = 1 + steps / 16;\n"
    "    }\n"
    "    return 0;\n"
    "}\n"
    "\n"
    "/* What is where in the shown picture. What nothing went to was hidden behind\n"
    " * something, or lay outside the picture: there the ground beside it goes on,\n"
    " * mirrored, and the less sharp the farther in. */\n"
    "[numthreads(8, 8, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "    const int2 pixel = int2(id.xy);\n"
    "    if (any(pixel >= (int2)size))\n"
    "    {\n"
    "        return;\n"
    "    }\n"
    "    const uint z = whole(pixel);\n"
    "    if (z != kNothing)\n"
    "    {\n"
    "        plan[id.xy] = min(z, asuint(1.0));\n"
    "        return;\n"
    "    }\n"
    "    /* What is farthest away was behind, and of that the nearest by. */\n"
    "    float2 way = away;\n"
    "    int steps = 0;\n"
    "    float behind = 0.0;\n"
    "    float best = 1.0e9;\n"
    "    [loop] for (int turn = 0; turn < 8; turn++)\n"
    "    {\n"
    "        const float2 along = float2(kAround[turn].x * away.x - kAround[turn].y * away.y,\n"
    "                                    kAround[turn].x * away.y + kAround[turn].y * away.x);\n"
    "        float close;\n"
    "        const int found = ground(pixel, along, turn < 2 ? kSearch : 96, close);\n"
    "        if (found)\n"
    "        {\n"
    "            /* A tenth nearer weighs as much as three times as far to go, and\n"
    "             * another direction than that of the turn as much, too: a hole is\n"
    "             * filled in one direction where it can be. */\n"
    "            const float cost = log(max((float)found, 1.0)) + 11.0 * log(max(close, 1.0e-5)) + (turn ? 1.1 : 0.0);\n"
    "            if (cost < best)\n"
    "            {\n"
    "                best = cost;\n"
    "                way = along;\n"
    "                steps = found;\n"
    "                behind = close;\n"
    "            }\n"
    "        }\n"
    "    }\n"
    "    int2 from = 0;\n"
    "    if (steps)\n"
    "    {\n"
    "        /* Back and forth over the ground there is, up to as much as is needed. */\n"
    "        int there = 1;\n"
    "        [loop] while (there < steps)\n"
    "        {\n"
    "            const uint next = shown(pixel + int2(round(way * (steps + there))));\n"
    "            if (next == kNothing || 1.0 - asfloat(next) > kApart * behind)\n"
    "            {\n"
    "                break;\n"
    "            }\n"
    "            there += 1 + there / 16;\n"
    "        }\n"
    "        there = min(there, steps);\n"
    "        const int round2 = (int)((uint)steps % (uint)max(2 * there, 1));\n"
    "        from = int2(round(way * (steps + (round2 < there ? round2 : 2 * there - 1 - round2))));\n"
    "        if (whole(pixel + from) == kNothing)\n"
    "        {\n"
    "            from = int2(round(way * steps));\n"
    "        }\n"
    "    }\n"
    "    const uint rings = min((uint)(0.5 * kSoften * (float)max(steps - 2, 0) + 0.5), 31u);   /* two pixels each */\n"
    "    const int2 far2 = clamp(from, -4096, 4095);\n"
    "    plan[id.xy] = 0x80000000u | (rings << 26) | (((uint)far2.y & 0x1FFFu) << 13) | ((uint)far2.x & 0x1FFFu);\n"
    "}\n",
    /* fetch */
    LD_WARP_SHARED_HLSL
    "float4 cubicWeights(float t)\n"
    "{\n"
    "    const float t2 = t * t;\n"
    "    const float t3 = t2 * t;\n"
    "    return float4(-0.5 * t + t2 - 0.5 * t3, 1.0 - 2.5 * t2 + 1.5 * t3, 0.5 * t + 2.0 * t2 - 1.5 * t3, -0.5 * t2 + 0.5 * t3);\n"
    "}\n"
    "\n"
    "/* `picture` at `from`, between its pixels too (Catmull-Rom, kept within the four\n"
    " * pixels around). */\n"
    "float4 filtered(Texture2D<float4> picture, float2 from)\n"
    "{\n"
    "    const float2 base = floor(from - 0.5);\n"
    "    const float2 part = from - 0.5 - base;\n"
    "    const float4 across = cubicWeights(part.x);\n"
    "    const float4 down = cubicWeights(part.y);\n"
    "    float4 sum = 0.0;\n"
    "    float4 least = 1.0e6;\n"
    "    float4 most = -1.0e6;\n"
    "    [unroll] for (int row = 0; row < 4; row++)\n"
    "    {\n"
    "        [unroll] for (int column = 0; column < 4; column++)\n"
    "        {\n"
    "            const float4 texel = picture[clamp(int2(base) + int2(column - 1, row - 1), 0, (int2)size - 1)];\n"
    "            sum += texel * across[column] * down[row];\n"
    "            if ((row == 1 || row == 2) && (column == 1 || column == 2))\n"
    "            {\n"
    "                least = min(least, texel);\n"
    "                most = max(most, texel);\n"
    "            }\n"
    "        }\n"
    "    }\n"
    "    return clamp(sum, least, most);\n"
    "}\n"
    "\n"
    "/* Where what is shown at `at`, `bits` deep, is in the picture. In a made one it\n"
    " * may be hidden there, or lie beside it, and yet be in the frame that follows:\n"
    " * then that has it (`late`), and this is its place there. */\n"
    "float2 placeOf(float2 at, uint bits, out bool late)\n"
    "{\n"
    "    late = false;\n"
    "    const float4 clip = carried(toDrawn, at, asfloat(bits));\n"
    "    if (clip.w <= 0.0)\n"
    "    {\n"
    "        return at;\n"
    "    }\n"
    "    const float2 place = pixelOf(clip);\n"
    "    [branch] if (between > 0.0)\n"
    "    {\n"
    "        const float z = saturate(clip.z / clip.w);\n"
    "        const float limit = kApart * (1.0 - z) + 1.0e-6;\n"
    "        bool hidden = any(place < 0.0) || any(place >= size);\n"
    "        [unroll] for (int side = -1; side <= 1; side++)\n"
    "        {\n"
    "            const float2 other = place + side * 2.0 * away;\n"
    "            hidden = hidden || closeness(int2(floor(other - wayBack(int2(floor(other)))))) > limit;\n"
    "        }\n"
    "        [branch] if (hidden)\n"
    "        {\n"
    "            /* The picture shows it half way between its places in the two frames. */\n"
    "            float2 then = place;\n"
    "            [unroll] for (int closer = 0; closer < 3; closer++)\n"
    "            {\n"
    "                const float4 before = carried(toBefore, then, z);\n"
    "                then += place - lerp(then, before.w > 0.0 ? pixelOf(before) : then, between);\n"
    "            }\n"
    "            if (all(then >= 0.0) && all(then < size) && closeness(int2(then)) <= limit)\n"
    "            {\n"
    "                late = true;\n"
    "                return then;\n"
    "            }\n"
    "        }\n"
    "    }\n"
    "    return place;\n"
    "}\n"
    "\n"
    "/* Beyond the picture's edge it goes on mirrored. */\n"
    "float2 inside(float2 at)\n"
    "{\n"
    "    return clamp(size - abs(size - abs(at)), 0.0, size - 0.001);\n"
    "}\n"
    "\n"
    "float4 sharp(float2 at, uint bits)\n"
    "{\n"
    "    bool late = false;\n"
    "    const float2 place = inside(placeOf(at, bits, late));\n"
    "    float4 colour = 0.0;\n"
    "    [branch] if (late)\n"
    "    {\n"
    "        colour = filtered(frame, place);\n"
    "    }\n"
    "    else\n"
    "    {\n"
    "        colour = filtered(scene, place);\n"
    "    }\n"
    "    return colour;\n"
    "}\n"
    "\n"
    "[numthreads(8, 8, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "    if (any(id.xy >= (uint2)size))\n"
    "    {\n"
    "        return;\n"
    "    }\n"
    "    const float2 here = (float2)id.xy + 0.5;\n"
    "    const uint what = planIn[id.xy];\n"
    "    [branch] if (!(what & 0x80000000u))\n"
    "    {\n"
    "        result[id.xy] = sharp(here, what);\n"
    "        return;\n"
    "    }\n"
    "    const float2 from = here + float2((int)(what << 19) >> 19, (int)(what << 6) >> 19);\n"
    "    const float blur = 2.0 * (float)((what >> 26) & 31u);\n"
    "    const uint bits = min(whole(int2(from)), asuint(1.0));\n"
    "    float4 sum = 0.0;\n"
    "    float weights = 0.0;\n"
    "    [branch] if (blur > 0.0)\n"
    "    {\n"
    "        /* The ground around, without what is in front of it. */\n"
    "        const float limit = kApart * (1.0 - asfloat(bits)) + 1.0e-6;\n"
    "        [loop] for (int tap = 0; tap < 24; tap++)\n"
    "        {\n"
    "            const float part = ((float)tap + 0.5) / 24.0;\n"
    "            const float angle = 2.3999632 * (float)tap;\n"
    "            const float2 at = from + blur * sqrt(part) * float2(cos(angle), sin(angle));\n"
    "            const uint there = shown(int2(floor(at)));\n"
    "            if (there != kNothing && 1.0 - asfloat(there) <= limit)\n"
    "            {\n"
    "                bool late = false;\n"
    "                const float2 place = inside(placeOf(at, there, late)) / size;\n"
    "                const float4 colour = late ? frame.SampleLevel(linearClamp, place, 0.0) : scene.SampleLevel(linearClamp, place, 0.0);\n"
    "                const float weight = 1.0 - 0.8 * part;\n"
    "                sum += weight * colour;\n"
    "                weights += weight;\n"
    "            }\n"
    "        }\n"
    "    }\n"
    "    [branch] if (weights > 0.0)\n"
    "    {\n"
    "        result[id.xy] = sum / weights;\n"
    "    }\n"
    "    else\n"
    "    {\n"
    "        result[id.xy] = sharp(from, bits);\n"
    "    }\n"
    "}\n",
};

static void ld_warp_release(void)
{
    ld_warp_state* warp = &g_ld_warp;
    ID3D12Resource** const textures[3] = {&warp->nearest, &warp->plan, &warp->result};
    for (u32 index = 0; index < 3u; index++)
    {
        if (*textures[index])
        {
            retire_texture(*textures[index]);
            *textures[index] = NULL;
        }
    }
    warp->width = 0;
}

/* The next picture is not turned, and those after it begin anew. */
static void ld_warp_drop(void)
{
    ld_warp_state* warp = &g_ld_warp;
    warp->strength = warp->strengthBefore = 0.0;
    warp->left[0] = warp->left[1] = warp->ahead[0] = warp->ahead[1] = 0.0;
}

/* Once a present. */
static void ld_warp_update(void)
{
    if (!ld_warp_chosen())
    {
        g_ld_warp.refused = 0;
        ld_warp_drop();
        if (g_ld_warp.width)
        {
            ld_warp_release();
        }
    }
}

static int ld_warp_make_pipelines(void)
{
    ld_warp_state* warp = &g_ld_warp;
    if (warp->passes[3])              /* the last one that is made */
    {
        return 1;
    }
    D3D12_DESCRIPTOR_RANGE ranges[2];
    memset(ranges, 0, sizeof(ranges));
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = LD_DLSS_UAV_IN_TABLE;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = SRV_TABLE_SIZE - LD_DLSS_UAV_IN_TABLE;
    ranges[1].OffsetInDescriptorsFromTableStart = LD_DLSS_UAV_IN_TABLE;
    D3D12_ROOT_PARAMETER parameters[2];
    memset(parameters, 0, sizeof(parameters));
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants.Num32BitValues = LD_WARP_CONSTANTS;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[1].DescriptorTable.NumDescriptorRanges = 2;
    parameters[1].DescriptorTable.pDescriptorRanges = ranges;
    D3D12_STATIC_SAMPLER_DESC sampler;
    memset(&sampler, 0, sizeof(sampler));
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    D3D12_ROOT_SIGNATURE_DESC description;
    memset(&description, 0, sizeof(description));
    description.NumParameters = 2;
    description.pParameters = parameters;
    description.NumStaticSamplers = 1;
    description.pStaticSamplers = &sampler;
    warp->signature = warp->signature ? warp->signature : ld_dlss_root_signature(&description);
    static const char* const entryPoints[4] = {"empty", "spread", "settle", "fetch"};
    for (u32 pass = 0; pass < 4u && warp->signature; pass++)
    {
        if (warp->passes[pass])
        {
            continue;
        }
        ID3DBlob* shader = ld_dlss_compile(k_ld_warp_hlsl[pass], "main", "cs_5_0", 'C');
        if (shader)
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline;
            memset(&pipeline, 0, sizeof(pipeline));
            pipeline.pRootSignature = warp->signature;
            pipeline.CS.pShaderBytecode = shader->lpVtbl->GetBufferPointer(shader);
            pipeline.CS.BytecodeLength = shader->lpVtbl->GetBufferSize(shader);
            if (FAILED(g.dev->lpVtbl->CreateComputePipelineState(g.dev, &pipeline, &IID_ID3D12PipelineState,
                                                                 (void**)&warp->passes[pass])))
            {
                warp->passes[pass] = NULL;
            }
            shader->lpVtbl->Release(shader);
        }
        if (!warp->passes[pass])
        {
            fprintf(stderr, "[warp] the pass \"%s\" could not be made\n", entryPoints[pass]);
            return 0;
        }
    }
    return warp->passes[3] != NULL;
}

static int ld_warp_make_textures(u32 width, u32 height, DXGI_FORMAT format)
{
    ld_warp_state* warp = &g_ld_warp;
    if (warp->width == width && warp->height == height && warp->format == format)
    {
        return 1;
    }
    ld_warp_release();
    const D3D12_RESOURCE_FLAGS writable = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    warp->nearest = ld_dlss_texture(width, height, DXGI_FORMAT_R32_UINT, writable, rest, L"warp depth");
    warp->plan = ld_dlss_texture(width, height, DXGI_FORMAT_R32_UINT, writable, rest, L"warp plan");
    warp->result = ld_dlss_texture(width, height, format, writable, rest, L"warp picture");
    if (!warp->nearest || !warp->plan || !warp->result)
    {
        ld_warp_release();
        return 0;
    }
    srv_write(SRV_WARP_NEAREST, warp->nearest);
    srv_write(SRV_WARP_PLAN, warp->plan);
    ld_dlss_uav_write(UAV_WARP_NEAREST, warp->nearest);
    ld_dlss_uav_write(UAV_WARP_PLAN, warp->plan);
    ld_dlss_uav_write(UAV_WARP_RESULT, warp->result);
    warp->width = width;
    warp->height = height;
    warp->format = format;
    return 1;
}

static double ld_warp_wrapped(double angle)
{
    while (angle > 3.14159265358979)
    {
        angle -= 6.28318530717959;
    }
    while (angle < -3.14159265358979)
    {
        angle += 6.28318530717959;
    }
    return angle;
}

/* The camera's angles `seconds` after its frame, in the game's own steps, the
 * first of them of another length: the stick stays as it is in there. */
static void ld_warp_ahead(const rsx_live_camera* camera, double seconds, double first, double later, double* yaw,
                          double* pitch)
{
    double restYaw = camera->restYaw;
    double restPitch = camera->restPitch;
    *yaw = camera->yaw;
    *pitch = camera->pitch;
    double step = first;
    for (u32 count = 0; count < 64u && seconds > 0.0; count++, seconds -= step, step = later)
    {
        const double part = seconds < step ? seconds / step : 1.0;
        restYaw += camera->rateYaw * step;
        restPitch += camera->ratePitch * step;
        restPitch = restPitch < camera->lowestPitch - *pitch ? camera->lowestPitch - *pitch : restPitch;
        restPitch = restPitch > camera->highestPitch - *pitch ? camera->highestPitch - *pitch : restPitch;
        const double stepYaw = camera->fedOut * step * restYaw;
        const double stepPitch = camera->fedOut * step * restPitch;
        *yaw += part * stepYaw;
        *pitch += part * stepPitch;
        restYaw -= stepYaw;
        restPitch -= stepPitch;
    }
}

static void ld_warp_times(const double one[4][4], const double other[4][4], double result[4][4])
{
    for (u32 row = 0; row < 4u; row++)
    {
        for (u32 column = 0; column < 4u; column++)
        {
            result[row][column] = one[row][0] * other[0][column] + one[row][1] * other[1][column] +
                                  one[row][2] * other[2][column] + one[row][3] * other[3][column];
        }
    }
}

/* Clip space of a picture drawn with `camera`, z as in the depth buffer, ->
 * that of the same camera turned about its pivot by `yaw` and `pitch`, and
 * back. Points are columns. */
static int ld_warp_turn(const rsx_live_camera* camera, double yaw, double pitch, double toShown[4][4], double toDrawn[4][4])
{
    ld_dlss_matrix drawn;
    ld_dlss_matrix inverse;
    for (u32 column = 0; column < 4u; column++)
    {
        drawn.m[0][column] = camera->worldToClip[0][column];
        drawn.m[1][column] = camera->worldToClip[1][column];
        drawn.m[2][column] = 0.5 * ((double)camera->worldToClip[2][column] + (double)camera->worldToClip[3][column]);
        drawn.m[3][column] = camera->worldToClip[3][column];
    }
    const double length = sqrt(drawn.m[0][0] * drawn.m[0][0] + drawn.m[0][1] * drawn.m[0][1] + drawn.m[0][2] * drawn.m[0][2]);
    if (!(length > 1.0e-6) || !ld_dlss_invert(&drawn, &inverse))
    {
        return 0;
    }
    /* First about the axis to the right, then about the upright one. */
    const double right[3] = {drawn.m[0][0] / length, drawn.m[0][1] / length, drawn.m[0][2] / length};
    const double cp = cos(pitch), sp = sin(pitch), cy = cos(yaw), sy = sin(yaw);
    const double cross[3][3] = {{0.0, -right[2], right[1]}, {right[2], 0.0, -right[0]}, {-right[1], right[0], 0.0}};
    double tilt[3][3];
    double turn[3][3];
    for (u32 row = 0; row < 3u; row++)
    {
        for (u32 column = 0; column < 3u; column++)
        {
            tilt[row][column] = (row == column ? cp : 0.0) + sp * cross[row][column] +
                                (1.0 - cp) * right[row] * right[column];
        }
    }
    for (u32 column = 0; column < 3u; column++)
    {
        turn[0][column] = cy * tilt[0][column] + sy * tilt[2][column];
        turn[1][column] = tilt[1][column];
        turn[2][column] = -sy * tilt[0][column] + cy * tilt[2][column];
    }
    /* The camera turned is the world turned the other way. */
    double world[2][4][4];
    memset(world, 0, sizeof(world));
    for (u32 row = 0; row < 3u; row++)
    {
        world[0][row][3] = world[1][row][3] = camera->pivot[row];
        for (u32 column = 0; column < 3u; column++)
        {
            world[0][row][column] = turn[column][row];
            world[1][row][column] = turn[row][column];
            world[0][row][3] -= turn[column][row] * camera->pivot[column];
            world[1][row][3] -= turn[row][column] * camera->pivot[column];
        }
    }
    world[0][3][3] = world[1][3][3] = 1.0;
    double half[4][4];
    ld_warp_times((const double(*)[4])drawn.m, (const double(*)[4])world[0], half);
    ld_warp_times((const double(*)[4])half, (const double(*)[4])inverse.m, toShown);
    ld_warp_times((const double(*)[4])drawn.m, (const double(*)[4])world[1], half);
    ld_warp_times((const double(*)[4])half, (const double(*)[4])inverse.m, toDrawn);
    return 1;
}

/* Where the middle of the picture moves at depth `z`, in pixels. */
static void ld_warp_moved(const double toShown[4][4], double z, double size[2], double moved[2])
{
    const double w = toShown[3][2] * z + toShown[3][3];
    moved[0] = 0.5 * size[0] * (toShown[0][2] * z + toShown[0][3]) / w;
    moved[1] = -0.5 * size[1] * (toShown[1][2] * z + toShown[1][3]) / w;
}

/* Turns `picture` (SRV `source`, in RENDER_TARGET before and after). `between`:
 * how far it is on the way from the frame `frame` (an SRV) back to the one
 * before, 0: it is that frame. That and the frame's depth and motion are in
 * NON_PIXEL_SHADER_RESOURCE. */
static void ld_warp_picture(ID3D12Resource* picture, u32 source, u32 frame, const double toShown[4][4],
                            const double toDrawn[4][4], const double away[2], float between)
{
    ld_warp_state* warp = &g_ld_warp;
    float constants[LD_WARP_CONSTANTS];
    memset(constants, 0, sizeof(constants));
    for (u32 index = 0; index < 16u; index++)
    {
        constants[index] = (float)toShown[index / 4u][index % 4u];
        constants[16u + index] = (float)toDrawn[index / 4u][index % 4u];
        constants[32u + index] = (float)g_ld_dlss.camera[index / 4u][index % 4u];   /* used with `between` only, and known then */
    }
    constants[48] = (float)warp->width;
    constants[49] = (float)warp->height;
    constants[50] = (float)away[0];
    constants[51] = (float)away[1];
    constants[52] = between;
    constants[53] = g_ld_dlss.jitter[0];
    constants[54] = g_ld_dlss.jitter[1];
    constants[56] = (float)warp->width / (float)g.dlss_w;
    constants[57] = (float)warp->height / (float)g.dlss_h;
    constants[58] = 1.0f / constants[56];
    constants[59] = 1.0f / constants[57];
    u32 slots[SRV_TABLE_SIZE];
    for (u32 slot = 0; slot < SRV_TABLE_SIZE; slot++)
    {
        slots[slot] = slot < LD_DLSS_UAV_IN_TABLE ? SRV_WHITE : UAV_WARP_RESULT;
    }
    slots[0] = SRV_ZDEPTH_BASE + g_ld_dlss.resultDepth - 1u;   /* not steadyDepth: its edges are soft, and half way is nowhere */
    slots[1] = SRV_WARP_NEAREST;
    slots[2] = SRV_WARP_PLAN;
    slots[3] = source;
    slots[4] = SRV_DLSS_MOTION;
    slots[5] = frame;
    slots[LD_DLSS_UAV_IN_TABLE + 0u] = UAV_WARP_NEAREST;
    slots[LD_DLSS_UAV_IN_TABLE + 1u] = UAV_WARP_PLAN;
    slots[LD_DLSS_UAV_IN_TABLE + 2u] = UAV_WARP_RESULT;
    const D3D12_GPU_DESCRIPTOR_HANDLE table = srv_table(slots);
    if (!table.ptr)
    {
        return;
    }
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    D3D12_RESOURCE_BARRIER barriers[4];
    D3D12_RESOURCE_BARRIER written;
    memset(&written, 0, sizeof(written));
    written.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    written.UAV.pResource = warp->nearest;
    ld_dlss_barrier(&barriers[0], picture, D3D12_RESOURCE_STATE_RENDER_TARGET, read);
    g.list->lpVtbl->ResourceBarrier(g.list, 1, barriers);
    ID3D12DescriptorHeap* heaps[] = {g.srv_heap, g.smp_heap};
    g.list->lpVtbl->SetDescriptorHeaps(g.list, 2, heaps);
    g.list->lpVtbl->SetComputeRootSignature(g.list, warp->signature);
    g.list->lpVtbl->SetComputeRoot32BitConstants(g.list, 0, LD_WARP_CONSTANTS, constants, 0);
    g.list->lpVtbl->SetComputeRootDescriptorTable(g.list, 1, table);
    for (u32 pass = 0; pass < 4u; pass++)
    {
        if (pass == 1u)
        {
            g.list->lpVtbl->ResourceBarrier(g.list, 1, &written);
        }
        else if (pass >= 2u)
        {
            ld_dlss_barrier(&barriers[0], pass == 2u ? warp->nearest : warp->plan, write, read);
            g.list->lpVtbl->ResourceBarrier(g.list, 1, barriers);
        }
        g.list->lpVtbl->SetPipelineState(g.list, warp->passes[pass]);
        g.list->lpVtbl->Dispatch(g.list, (warp->width + 7u) / 8u, (warp->height + 7u) / 8u, 1);
    }
    ld_dlss_barrier(&barriers[0], warp->nearest, read, write);
    ld_dlss_barrier(&barriers[1], warp->plan, read, write);
    ld_dlss_barrier(&barriers[2], warp->result, write, D3D12_RESOURCE_STATE_COPY_SOURCE);
    ld_dlss_barrier(&barriers[3], picture, read, D3D12_RESOURCE_STATE_COPY_DEST);
    g.list->lpVtbl->ResourceBarrier(g.list, 4, barriers);
    g.list->lpVtbl->CopyResource(g.list, picture, warp->result);
    ld_dlss_barrier(&barriers[0], warp->result, D3D12_RESOURCE_STATE_COPY_SOURCE, write);
    ld_dlss_barrier(&barriers[1], picture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->lpVtbl->ResourceBarrier(g.list, 2, barriers);
}

/* How far a picture is to be turned that could do with `wanted`: all of it at
 * first, less and less of what comes near LD_WARP_MOST. */
static double ld_warp_held(double wanted)
{
    const double whole = 0.7 * LD_WARP_MOST;
    return wanted <= whole ? wanted : LD_WARP_MOST - (LD_WARP_MOST - whole) * exp(-(wanted - whole) / (LD_WARP_MOST - whole));
}

static void ld_warp_log(void)
{
    ld_warp_state* warp = &g_ld_warp;
    const u64 now = gcm_perf_now_ns();
    if (now - warp->statSince < 10000000000ull)
    {
        return;
    }
    if (warp->statTurned + warp->statStill + warp->statLeft && now - warp->statSince < 100000000000ull)
    {
        fprintf(stderr, "[warp] %u pictures turned, %.2f degrees on average and %.2f at most; %u stood still, %u left alone%s%s%s",
                warp->statTurned, warp->statTurned ? 57.29578 * warp->statSum / warp->statTurned : 0.0, 57.29578 * warp->statMost,
                warp->statStill, warp->statLeft, warp->statLeft && warp->why ? " (" : "",
                warp->statLeft && warp->why ? warp->why : "", warp->statLeft && warp->why ? ")" : "");
        if (warp->statTurned)
        {
            fprintf(stderr, "; their camera is %.1f ms old when seen instead of %.1f", 1000.0 * warp->statKept / warp->statTurned,
                    1000.0 * warp->statAge / warp->statTurned);
        }
        fputc('\n', stderr);
    }
    warp->statTurned = warp->statStill = warp->statLeft = 0;
    warp->statSum = warp->statMost = warp->statAge = warp->statKept = 0.0;
    warp->statSince = now;
}

/* What is known of the camera when a frame's picture is turned. */
typedef struct {
    rsx_live_camera camera;       /* the frame's, with the stick as it was of late */
    double step;                  /* seconds between two frames of late */
    double last;                  /* ... and between the last two: the game takes its next step by this */
    double late;                  /* ... by how much that was longer: this frame's step does not have it yet */
    double stickTurn[2];          /* how much of its last step, yaw and pitch, was the player's turning */
} ld_warp_view;

static const ld_flip_camera* ld_warp_flip(u32 flip)
{
    const ld_flip_camera* kept = &g_ld_flip_cameras[flip & 31u];
    return InterlockedCompareExchange((volatile LONG*)&kept->flip, 0, 0) == (LONG)flip && kept->known ? kept : NULL;
}

/* Whether the player turns the camera of frame `flip`, which follows on from the
 * frame before. NULL, and the view filled in; else the reason why not. `cut` is
 * set when nothing goes on from there at all. */
static const char* ld_warp_look(u32 flip, ld_warp_view* view, int* cut)
{
    const ld_flip_camera* now = ld_warp_flip(flip);
    const ld_flip_camera* before = ld_warp_flip(flip - 1u);
    *cut = !now || !before;
    if (!now)
    {
        return "the player does not turn the camera";
    }
    view->camera = now->camera;
    if (!before)
    {
        return "a cut";
    }
    /* The middle one of the last steps, so that a late frame and the quick one
     * after it do not count, and the stick over some time. */
    double steps[5];
    u32 count = 0;
    double rates[2] = {now->camera.rateYaw, now->camera.ratePitch};
    u32 rateCount = 1;
    const ld_flip_camera* later = now;
    for (u32 back = 1; back <= 8u; back++)
    {
        const ld_flip_camera* earlier = ld_warp_flip(flip - back);
        if (!earlier || earlier->readAt >= later->readAt)
        {
            break;
        }
        if (count < 5u)
        {
            const double step = 1.0e-9 * (double)(later->readAt - earlier->readAt);
            u32 place = count++;
            for (; place > 0 && steps[place - 1u] > step; place--)
            {
                steps[place] = steps[place - 1u];
            }
            steps[place] = step;
        }
        if (1.0e-9 * (double)(now->readAt - earlier->readAt) < LD_WARP_STICK_TIME)
        {
            rates[0] += earlier->camera.rateYaw;
            rates[1] += earlier->camera.ratePitch;
            rateCount++;
        }
        later = earlier;
    }
    view->step = count ? steps[count / 2u] : 0.0;
    view->camera.rateYaw = (float)(rates[0] / rateCount);
    view->camera.ratePitch = (float)(rates[1] / rateCount);
    const double last = now->readAt > before->readAt ? 1.0e-9 * (double)(now->readAt - before->readAt) : 0.0;
    const ld_flip_camera* earlier = ld_warp_flip(flip - 2u);
    const double taken = earlier && before->readAt > earlier->readAt ? 1.0e-9 * (double)(before->readAt - earlier->readAt) : last;
    view->last = last;
    view->late = last - view->step;
    view->late = view->late < -view->step ? -view->step : view->late > 0.025 ? 0.025 : view->late;
    const double yaw = ld_warp_wrapped((double)now->camera.yaw - before->camera.yaw);
    const double pitch = (double)now->camera.pitch - before->camera.pitch;
    if (!now->camera.byPlayer || !before->camera.byPlayer)
    {
        *cut = !g_ld_dlss.cameraKnown;    /* its angles say nothing */
        return "the player does not turn the camera";
    }
    if (fabs(yaw) > 0.1 + 2.0 * last || fabs(pitch) > 0.1 + 2.0 * last || last > 0.25)
    {
        *cut = 1;
        return "a cut";
    }
    if (!(view->step > 0.0005) || view->step > LD_WARP_LONGEST)
    {
        return "the frames take too long";
    }
    /* A camera that should have moved by the stick and has not at all is
     * stopped, whatever by. */
    double dueYaw = 0.0;
    double duePitch = 0.0;
    rsx_live_camera due = before->camera;
    due.rateYaw = now->camera.rateYaw;
    due.ratePitch = now->camera.ratePitch;
    ld_warp_ahead(&due, taken, taken, taken, &dueYaw, &duePitch);
    if (yaw == 0.0 && pitch == 0.0 && hypot(dueYaw - before->camera.yaw, duePitch - before->camera.pitch) > 0.0003)
    {
        return "the game has stopped the camera";
    }
    const double fed = (double)now->camera.fedOut * (taken < 0.1 ? taken : 0.1);
    view->stickTurn[0] = now->camera.restYaw * fed / (1.0 - fed);
    view->stickTurn[1] = now->camera.restPitch * fed / (1.0 - fed);
    return NULL;
}

/* Frame `flip`'s scene is complete in surface `target` (RENDER_TARGET), and
 * `made` is the picture half way to it from the frame before (the same), or
 * NULL. Needs LD_WARP_TABLES free descriptor tables; changes all other state of
 * the list. */
static void ld_warp_scene(u32 target, u32 flip, ID3D12Resource* made, u32 madeSource)
{
    ld_warp_state* warp = &g_ld_warp;
    const surface_t* surface = &g.surfaces[target];
    const u32 width = ld_surface_x(surface, surface->w);
    const u32 height = ld_surface_scaled(surface, surface->h);
    const zdepth_t* depthBuffer = &g.zdepths[g_ld_dlss.resultDepth - 1u];
    const int usable = width == g_ld_dlss.outputWidth && height == g_ld_dlss.outputHeight && depthBuffer->snapshot &&
                       depthBuffer->snapshot_valid && depthBuffer->snapshot_state == D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    ld_warp_view view;
    memset(&view, 0, sizeof(view));
    int cut = 1;
    const char* why = usable ? ld_warp_look(flip, &view, &cut) : "a scene of another size";
    if (warp->frame + 1u != g_ld_frames)
    {
        ld_warp_drop();                   /* scenes in between were not looked at, or there were none */
    }
    warp->frame = g_ld_frames;
    warp->why = why;
    warp->strengthBefore = warp->strength;
    if (cut)
    {
        ld_warp_drop();
    }
    else if (why)
    {
        if (warp->strength > 0.0)
        {
            warp->left[0] = warp->ahead[0];
            warp->left[1] = warp->ahead[1];
            warp->strength = warp->strengthBefore = 0.0;
        }
    }
    else
    {
        warp->strength = warp->strength + 0.125 > 1.0 ? 1.0 : warp->strength + 0.125;
    }
    const double giveBack = 1.0 - 4.0 * (view.step > 0.0 && view.step < 0.1 ? view.step : 0.0167);
    warp->left[0] *= giveBack;
    warp->left[1] *= giveBack;
    const u32 pictures = made ? 2u : 1u;
    if (why && hypot(warp->left[0], warp->left[1]) * (double)width < 0.1)
    {
        ld_warp_drop();
        warp->statLeft += pictures;
        ld_warp_log();
        return;
    }
    if (!ld_warp_make_pipelines() || !ld_warp_make_textures(width, height, surface->fmt))
    {
        warp->refused = 1;
        ld_warp_drop();
        fprintf(stderr, "[warp] it could not be set up for %ux%u\n", width, height);
        return;
    }
    const LONG measured = InterlockedCompareExchange(&g_ld_shown_after, 0, 0);
    double shownAfter = measured > 0 ? 1.0e-6 * (double)measured : 0.033;
    shownAfter = shownAfter > LD_WARP_LONGEST ? LD_WARP_LONGEST : shownAfter;
    int reads = 0;
    const rsx_live_camera* camera = &view.camera;
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ID3D12Resource* const depth = depthBuffer->snapshot;
    D3D12_RESOURCE_BARRIER barriers[3];
    /* The made one first: what it hides is taken from the frame as it is. */
    for (u32 which = pictures; which-- > 0u;)
    {
        /* How far the player turns the camera from where it is in the picture:
         * the frame's, or half a step before it. What the game turns it by
         * itself is none of this: the made picture shows that half way. */
        const double back = which ? 0.5 : 0.0;
        double turn[2] = {0.0, 0.0};
        double wanted = 0.0;
        if (!why)
        {
            double yaw = 0.0;
            double pitch = 0.0;
            double evenYaw = 0.0;
            double evenPitch = 0.0;
            const double seconds = shownAfter - back * view.step;
            ld_warp_ahead(camera, seconds, view.last, view.step, &yaw, &pitch);
            ld_warp_ahead(camera, seconds + view.late, view.last, view.step, &evenYaw, &evenPitch);
            const double wantedYaw = yaw - camera->yaw + back * view.stickTurn[0];
            const double wantedPitch = pitch - camera->pitch + back * view.stickTurn[1];
            wanted = hypot(wantedYaw * cos(pitch), wantedPitch);
            const double strength = warp->strength + back * (warp->strengthBefore - warp->strength);
            const double share = wanted > 1.0e-9 ? strength * ld_warp_held(wanted) / wanted : 0.0;
            const double even = hypot(evenYaw - yaw, evenPitch - pitch);
            const double evenShare = even > LD_WARP_MOST ? strength * LD_WARP_MOST / even : strength;
            turn[0] = share * wantedYaw + evenShare * (evenYaw - yaw);
            turn[1] = share * wantedPitch + evenShare * (evenPitch - pitch);
        }
        turn[0] += warp->left[0] * (1.0 + back * (1.0 / giveBack - 1.0));
        turn[1] += warp->left[1] * (1.0 + back * (1.0 / giveBack - 1.0));
        const double turned = hypot(turn[0] * cos((double)camera->pitch), turn[1]);
        if (!which)
        {
            warp->ahead[0] = turn[0];
            warp->ahead[1] = turn[1];
        }
        if (turned * (double)width < 0.1)                  /* less than a tenth of a pixel, about */
        {
            warp->statStill++;
            continue;
        }
        double toShown[4][4];
        double toDrawn[4][4];
        if (!ld_warp_turn(camera, turn[0], turn[1], toShown, toDrawn))
        {
            warp->statLeft++;
            warp->why = "the camera's matrix cannot be turned";
            continue;
        }
        double size[2] = {(double)width, (double)height};
        double distant[2];
        double pivot[2];
        const double pivotW = camera->worldToClip[3][0] * camera->pivot[0] +
                              camera->worldToClip[3][1] * camera->pivot[1] +
                              camera->worldToClip[3][2] * camera->pivot[2] + camera->worldToClip[3][3];
        const double pivotZ = camera->worldToClip[2][0] * camera->pivot[0] +
                              camera->worldToClip[2][1] * camera->pivot[1] +
                              camera->worldToClip[2][2] * camera->pivot[2] + camera->worldToClip[2][3];
        ld_warp_moved((const double(*)[4])toShown, 0.99999, size, distant);
        ld_warp_moved((const double(*)[4])toShown, pivotW > 1.0 ? 0.5 * pivotZ / pivotW + 0.5 : 0.98, size, pivot);
        double away[2] = {distant[0] - pivot[0], distant[1] - pivot[1]};
        const double length = hypot(away[0], away[1]);
        away[0] = length > 1.0e-6 ? away[0] / length : 1.0;
        away[1] = length > 1.0e-6 ? away[1] / length : 0.0;
        if (!reads)
        {
            reads = 1;
            ld_dlss_barrier(&barriers[0], depth, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, read);
            ld_dlss_barrier(&barriers[1], g_ld_dlss.motion, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read);
            g.list->lpVtbl->ResourceBarrier(g.list, 2, barriers);
        }
        if (which)
        {
            ld_dlss_barrier(&barriers[2], surface->tex, D3D12_RESOURCE_STATE_RENDER_TARGET, read);
            g.list->lpVtbl->ResourceBarrier(g.list, 1, &barriers[2]);
        }
        ld_warp_picture(which ? made : surface->tex, which ? madeSource : SRV_SURFACE_BASE + target,
                        which ? SRV_SURFACE_BASE + target : SRV_WHITE, (const double(*)[4])toShown,
                        (const double(*)[4])toDrawn, away, (float)back);
        if (which)
        {
            ld_dlss_barrier(&barriers[2], surface->tex, read, D3D12_RESOURCE_STATE_RENDER_TARGET);
            g.list->lpVtbl->ResourceBarrier(g.list, 1, &barriers[2]);
        }
        warp->statTurned++;
        warp->statSum += turned;
        warp->statMost = turned > warp->statMost ? turned : warp->statMost;
        warp->statAge += shownAfter;
        warp->statKept += wanted > turned ? (1.0 - turned / wanted) * shownAfter : 0.0;
    }
    if (reads)
    {
        ld_dlss_barrier(&barriers[0], depth, read, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        ld_dlss_barrier(&barriers[1], g_ld_dlss.motion, read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        g.list->lpVtbl->ResourceBarrier(g.list, 2, barriers);
    }
    ld_warp_log();
}
