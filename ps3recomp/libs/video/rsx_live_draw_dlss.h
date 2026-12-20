/*
 * rsx_live_draw_dlss.h -- NVIDIA DLSS for the live D3D12 renderer. A part of
 * rsx_live_draw.c, which includes it once and whose static state it uses; the
 * SDK itself is behind rsx_dlss.h.
 *
 * Folklore draws its 3D scene into 2560x720 buffers (the PS3's 2x-wide
 * anti-aliasing) with one depth buffer, adds its transparent effects there,
 * and then resolves the result to the 1280x720 screen buffer in one draw (the
 * depth of field). The UI comes after that. So DLSS fits between the two:
 *
 *   - the 2x-wide buffers are drawn at DLSS's render size instead
 *     (ld_surface_scale_for, ld_surface_scale_x_for), the screen buffers and
 *     everything after the resolve at the render scale as before;
 *   - everything 3D drawn into them is shifted by a fraction of a pixel, a
 *     different one each frame (ld_dlss_jitter_draw);
 *   - right before the resolve, DLSS makes a render-scale picture of the
 *     scene from this frame, its depth, where each pixel was the frame before
 *     and its own history, and the resolve reads that (ld_dlss_run).
 *
 * The game has no motion vectors, so they are worked out here. Every draw
 * that writes depth is remembered with the constants its position depends on
 * (ld_dlss_note_draw, rsx_vp_analyze_position) and found again in the frame
 * before by its geometry. The camera's movement is the one most draws agree
 * on (ld_dlss_find_camera), and with it and the depth buffer every pixel of
 * anything that stands still is traced back. What moved on its own is drawn
 * once more with a shader made from the game's own vertex program, run twice:
 * with this frame's constants and the last one's (ld_dlss_velocity_source).
 *
 * Not every frame is like that. The comic pages that tell the story draw up to
 * four scenes a frame, finish each inside the scene buffers and blend them
 * into the page. DLSS keeps one history for one picture, so for such frames it
 * stays out and everything is drawn as without it, into surfaces as large as
 * without it (g.dlss_plain, surface_t.raised). How a frame was put together
 * is followed as it is drawn (ld_dlss_follow_draw) and decides about the next
 * one (ld_dlss_frame_ends).
 */

#define LD_DLSS_MAX_DRAWS 8192u
#define LD_DLSS_HASH_SLOTS 16384u
/* vec4s a frame: 4 + a few for a solid object, 512 for a skinned one. */
#define LD_DLSS_MAX_CONSTANTS 262144u
/* Two constant blocks (now, before) for every draw that moved. */
#define LD_DLSS_UPLOAD_BANK_BYTES (16u * 1024u * 1024u)
/* "no object moved here" in the velocity target. */
#define LD_DLSS_NO_VELOCITY 65504.0f
#define LD_DLSS_GUIDES 3u

typedef struct {
    u64 key;                  /* what was drawn: geometry and vertex program */
    u32 entry;                /* its pipeline, in g.psos */
    u32 constants;            /* the first of its constants in the log */
    u32 next;                 /* the next draw with this key in the frame, + 1 */
    u32 last;                 /* ... and in the first one, the last, + 1 */
    u32 geometryEpoch;        /* g_ld_geometry_epoch: the buffers below still hold it */
    u32 count;
    int indexed;
    int colour;               /* it writes colour (not only the depth pass before) */
    float transform[8];       /* the viewport transform, without jitter */
    D3D12_VIEWPORT viewport;
    D3D12_RECT scissor;
    D3D12_VERTEX_BUFFER_VIEW vertices;
    D3D12_INDEX_BUFFER_VIEW indices;
} ld_dlss_draw;

typedef struct {
    u32 picture;              /* g.dlss_picture it is of */
    u32 drawCount;
    u32 constantCount;
    u32 heads[LD_DLSS_HASH_SLOTS];   /* first draw of a key, + 1 */
    ld_dlss_draw draws[LD_DLSS_MAX_DRAWS];
    u32 constants[LD_DLSS_MAX_CONSTANTS][4];
} ld_dlss_log;

typedef struct {
    rsx_dlss_mode mode;
    char status[192];
    u32 outputWidth, outputHeight;
    int failed;               /* DLSS made one frame and then could not: not used again */
    /* Ray Reconstruction in place of DLSS's own upscaling (ld_dlss_turn). */
    int reconstructs;
    int reconstructRefused;   /* it could not be made, or failed: not again until it has been turned off */
    char reconstructStatus[192];
    int startsOver;           /* what is in DLSS's place now has seen no picture yet */
    /* This picture's jitter: in render pixels, and in clip space. */
    u32 jitterPicture;
    u32 jitterPhase;
    float jitter[2];
    float jitterClip[2];
    ld_dlss_log* logs[2];
    u32 logNow;               /* the frame being drawn; the other is the last one DLSS saw */
    int logBeforeValid;
    /* The picture DLSS last made, from which surface, and that surface's
     * write count then: anything drawn into it since is not in the result. */
    u32 resultPicture;
    u32 resultSurface;
    u32 resultGeneration;
    LONGLONG resultTicks;
    /* What that picture was made with, for frame generation. */
    u32 runs;                       /* counts them */
    u32 resultDepth;                /* its depth buffer, in g.zdepths, + 1 */
    int cameraKnown;
    double camera[4][4];            /* clip space now -> clip space the frame before (ld_dlss_matrix) */
    ID3D12RootSignature* computeSignature;
    ID3D12PipelineState* preparePipeline;
    ID3D12PipelineState* finishPipeline;
    ID3D12RootSignature* velocitySignature;
    ID3DBlob* velocityPixelShader;
    ID3D12Resource* velocity;       /* render size, what moved on its own; rests in PIXEL_SHADER_RESOURCE */
    ID3D12Resource* linearColour;   /* render size, the scene as DLSS takes it; rests in UNORDERED_ACCESS */
    ID3D12Resource* motion;         /* render size; rests in UNORDERED_ACCESS */
    ID3D12Resource* guides[LD_DLSS_GUIDES];     /* render size, for Ray Reconstruction: albedo, normals, gloss
                                                 * (rsx_dlss_frame); rest in UNORDERED_ACCESS */
    ID3D12Resource* output;         /* render scale, from DLSS; rests in UNORDERED_ACCESS */
    ID3D12Resource* encoded;        /* ... and as the game's surfaces hold it; rests in PIXEL_SHADER_RESOURCE */
    ID3D12Resource* steadyDepth[2]; /* render scale, this frame's and the last one's; PIXEL_SHADER_RESOURCE */
    u32 steadyNow;
    const char* shadeSource;        /* the title's scene shading in preparePipeline */
    ID3D12Resource* upload;
    u8* uploadMapped;
    /* How this frame is put together so far. */
    struct {
        int scene;            /* 3D was drawn into a scene buffer */
        int pending;          /* ... and has not gone to the screen yet */
        int restarts;         /* ... and was cleared before it had, for another picture */
        int resolved;         /* the scene went to a screen-sized buffer whole, in one opaque draw */
        int blended;          /* ... or was blended into one before that */
        int mixed;            /* 3D was drawn over something flat (a menu with a model in it) */
        int direct;           /* 3D straight into a screen-sized buffer */
    } flow;
    u32 fittingFrames;        /* in a row: frames DLSS can take ... */
    u32 oddFrames;            /* ... and ones it cannot */
    u32 uploadBank;           /* the upload buffer's bank in use, and how far */
    u32 uploadFrame;
    u32 uploadUsed;
    /* For the [dlss] log lines. */
    u32 statFrames;
    u32 statDraws;
    u32 statMatched;
    u32 statMoved;
    u32 statVelocityDraws;
    u32 statNoPipeline;
    u32 statResets;
    u64 statTicks;
} ld_dlss_state;

static ld_dlss_state g_ld_dlss;

/* rsx_live_draw_rt.h: whether there is traced light, and at which level; the
 * response and the normals of the scene that is drawn at this size with this
 * depth buffer. 0: there are none. */
static int ld_rt_on(void);
static int ld_rt_level(void);
static int ld_rt_guides(u32 depthSlot, u32 width, u32 height, u32 slots[2], ID3D12Resource* textures[2]);
/* ... whether there is noise of one ray a pixel in that surface; and that surface without it, in this slot (0: no). */
static u32 ld_rt_noise_in(u32 index);
static u32 ld_rt_calm(u32 index);

/* Whether the scene that is being drawn may have the noise of light by one ray a
 * pixel in it: Ray Reconstruction is in DLSS's place, and everything looks as if
 * the picture went through it before anybody sees it. Where it does not after all
 * ld_rt_calm takes the noise out, and with it the finer light. */
static int ld_dlss_takes_noise(void)
{
    const ld_dlss_state* dlss = &g_ld_dlss;
    return g.dlss_w && dlss->reconstructs && !dlss->reconstructRefused && !g.dlss_plain && dlss->fittingFrames >= 2u &&
           !dlss->flow.restarts && !dlss->flow.resolved && !dlss->flow.blended && !dlss->flow.mixed;
}

/* ---------------------------------------------------------------------------
 * Shaders
 * -----------------------------------------------------------------------*/
static const char k_ld_dlss_declarations_hlsl[] =
    "Texture2D<float4> sceneColour : register(t0);    /* the scene, as the game draws it */\n"
    "Texture2D<float4> sceneDepth : register(t1);\n"
    "Texture2D<float2> objectMotion : register(t2);   /* what moved on its own, or the no-velocity mark */\n"
    "Texture2D<float4> upscaled : register(t3);       /* what DLSS made */\n"
    "Texture2D<float2> motionIn : register(t4);\n"
    "Texture2D<float4> depthBefore : register(t5);    /* steadyDepth of the frame before */\n"
    "Texture2D<float4> response : register(t6);       /* rsx_live_draw_rt.h */\n"
    "Texture2D<float4> normals : register(t7);\n"
    "RWTexture2D<float4> linearColour : register(u0);\n"
    "RWTexture2D<float2> motion : register(u1);\n"
    "RWTexture2D<float4> encoded : register(u2);\n"
    "RWTexture2D<float> steadyDepth : register(u3);\n"
    "RWTexture2D<unorm float4> albedoOut : register(u4);\n"
    "RWTexture2D<float4> normalsOut : register(u5);\n"
    "RWTexture2D<unorm float4> glossOut : register(u6);\n"
    "SamplerState linearClamp : register(s0);\n"
    "cbuffer DlssConstants : register(b0)\n"
    "{\n"
    "    row_major float4x4 reprojection;  /* (x, y, 1 - z, 1) in clip space now -> clip space the frame before */\n"
    "    float4 renderSize;                /* w, h, 1/w, 1/h */\n"
    "    float4 outputSize;\n"
    "    float2 jitter;                    /* how far the picture is shifted, in render pixels */\n"
    "    float cameraKnown;\n"
    "    float highRange;                  /* 1: the scene may exceed white */\n"
    "    float view;                       /* diagnostics: 1 motion, 2 what moved on its own */\n"
    "    float frameTurn;                  /* 0-1, another value every frame: turns a noise pattern */\n"
    "    float guided;                     /* 1: there are a response and normals */\n"
    "    float shaded;                     /* 1: rsx_scene_shade counts; 0: its light has that in it already */\n"
    "};\n";

/* From the scene as drawn to what DLSS takes. RSX_SCENE_SHADE: the title has
 * given a function that darkens it (rsx_live_draw_set_scene_shade). */
static const char k_ld_dlss_prepare_hlsl[] =
    "[numthreads(8, 8, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "    if (any(id.xy >= (uint2)renderSize.xy))\n"
    "    {\n"
    "        return;\n"
    "    }\n"
    "    /* The game's surfaces hold display-encoded colour, above 1 with HDR:\n"
    "     * DLSS wants that linear, and a picture within 0-1 encoded. */\n"
    "    float3 colour = max(sceneColour[id.xy].rgb, 0.0);\n"
    "#ifdef RSX_SCENE_SHADE\n"
    "    if (shaded > 0.5)\n"
    "    {\n"
    "        colour *= rsx_scene_shade(id.xy, ((float2)id.xy + 0.5) * renderSize.zw, frameTurn);\n"
    "    }\n"
    "#endif\n"
    "    linearColour[id.xy] = float4(highRange > 0.5 ? pow(colour, 2.2) : min(colour, 1.0), 1.0);\n"
    "    float2 moved = objectMotion[id.xy];\n"
    "    if (moved.x > 60000.0)\n"
    "    {\n"
    "        moved = 0.0;\n"
    "        const float2 pixel = (float2)id.xy + 0.5 - jitter;\n"
    "        const float2 clip = pixel * renderSize.zw * float2(2.0, -2.0) + float2(-1.0, 1.0);\n"
    "        const float4 before = mul(reprojection, float4(clip, 1.0 - sceneDepth[id.xy].x, 1.0));\n"
    "        if (cameraKnown > 0.5)\n"
    "        {\n"
    "            /* What was behind the camera was nowhere in the last picture. */\n"
    "            moved = before.w > 1.0e-6 ? (before.xy / before.w * float2(0.5, -0.5) + 0.5) * renderSize.xy - pixel\n"
    "                                      : 4.0 * renderSize.xy;\n"
    "        }\n"
    "    }\n"
    "    motion[id.xy] = clamp(moved, -4.0 * renderSize.xy, 4.0 * renderSize.xy);\n"
    "#ifdef RSX_RECONSTRUCT\n"
    "    /* What Ray Reconstruction goes by. The response is half of what the game's\n"
    "     * shader makes of a lamp of 1, the scene half of what is shown, both in the\n"
    "     * numbers of a display: four times it, as light adds up, is the part a\n"
    "     * surface sends back. Things with a light of their own (a lamp, water, the\n"
    "     * sky) have none; what is seen of them is the next best. Nothing in the game\n"
    "     * says how rough something is. */\n"
    "    const float4 answer = guided > 0.5 ? response[id.xy] : 0.0;\n"
    "    const float4 known = guided > 0.5 ? normals[id.xy] : 0.0;\n"
    "    const float3 normal = known.xyz * 2.0 - 1.0;\n"
    "    const bool painted = max(answer.r, max(answer.g, answer.b)) > 0.005;\n"
    "    const float3 paint = painted ? 4.0 * answer.rgb : 2.0 * colour / (1.0 + max(colour.r, max(colour.g, colour.b)));\n"
    "    const bool nothing = sceneDepth[id.xy].x >= 1.0;\n"
    "    albedoOut[id.xy] = float4(nothing ? 0.5 : clamp(pow(paint, 2.2), 0.01, 1.0), 1.0);\n"
    "    normalsOut[id.xy] = float4(!nothing && known.a > 0.9 && dot(normal, normal) > 0.1 ? normalize(normal) : 0.0, nothing ? 0.0 : 0.8);\n"
    "    glossOut[id.xy] = nothing ? 0.0 : 0.03;\n"
    "#endif\n"
    "}\n";

/* From what DLSS made to what the game's resolve reads: the picture encoded
 * as the game's surfaces are, and a depth buffer to match it. The depth is
 * gathered over the frames as DLSS gathers the colour: the plain one is
 * coarser than the picture and shifts with the jitter, so the edges of the
 * depth of field would crawl. */
static const char k_ld_dlss_finish_hlsl[] =
    "[numthreads(8, 8, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "    if (any(id.xy >= (uint2)outputSize.xy))\n"
    "    {\n"
    "        return;\n"
    "    }\n"
    "    const float2 place = ((float2)id.xy + 0.5) * outputSize.zw;\n"
    "    float3 colour = max(upscaled[id.xy].rgb, 0.0);\n"
    "    colour = highRange > 0.5 ? pow(colour, 1.0 / 2.2) : min(colour, 1.0);\n"
    "    const float alpha = sceneColour.SampleLevel(linearClamp, place + jitter * renderSize.zw, 0.0).a;\n"
    "    if (view > 0.5)\n"
    "    {\n"
    "        const uint2 texel = (uint2)(place * renderSize.xy);\n"
    "        const float2 moved = view > 1.5 ? objectMotion[texel] : motionIn[texel];\n"
    "        colour = moved.x > 60000.0 ? colour * 0.25 : float3(0.5 + moved / 32.0, 0.5);\n"
    "    }\n"
    "    encoded[id.xy] = float4(colour, alpha);\n"
    "    const float2 from = place * renderSize.xy + jitter;\n"
    "    const int2 last = (int2)renderSize.xy - 1;\n"
    "    const int2 nearest = clamp((int2)floor(from), 0, last);\n"
    "    const float depth = sceneDepth[nearest].x;\n"
    "    float lowest = depth;\n"
    "    float highest = depth;\n"
    "    [unroll] for (int y = -1; y <= 1; y++)\n"
    "    {\n"
    "        [unroll] for (int x = -1; x <= 1; x++)\n"
    "        {\n"
    "            const float around = sceneDepth[clamp(nearest + int2(x, y), 0, last)].x;\n"
    "            lowest = min(lowest, around);\n"
    "            highest = max(highest, around);\n"
    "        }\n"
    "    }\n"
    "    float steady = depth;\n"
    "    const float2 before = place + motionIn[nearest] * renderSize.zw;\n"
    "    if (cameraKnown > 0.5 && all(before > 0.0) && all(before < 1.0))\n"
    "    {\n"
    "        const float apart = saturate(1.0 - length(from - ((float2)nearest + 0.5)));\n"
    "        steady = lerp(clamp(depthBefore.SampleLevel(linearClamp, before, 0.0).x, lowest, highest), depth,\n"
    "                      0.25 * apart * apart);\n"
    "    }\n"
    "    steadyDepth[id.xy] = steady;\n"
    "}\n";

/* An object that moved: where each of its visible pixels was. Visible means
 * at the depth the scene's depth buffer has there, so holes in a cut-out and
 * parts behind something else stay with what is seen there. */
static const char k_ld_dlss_velocity_ps_hlsl[] =
    "Texture2D<float4> sceneDepth : register(t0);\n"
    "cbuffer DlssVelocityConstants : register(b1)\n"
    "{\n"
    "    float2 renderSize;\n"
    "    float2 jitter;\n"
    "};\n"
    "struct DlssVelocityVertex\n"
    "{\n"
    "    float4 position : SV_Position;\n"
    "    float4 before : DLSSBEFORE;\n"
    "};\n"
    "float2 main(DlssVelocityVertex input) : SV_Target\n"
    "{\n"
    "    const float depth = sceneDepth.Load(int3(input.position.xy, 0)).x;\n"
    "    if (abs(input.position.z - depth) > 2.0e-6 + 0.002 * (1.0 - depth) || input.before.w <= 1.0e-6)\n"
    "    {\n"
    "        discard;\n"
    "    }\n"
    "    const float2 before = (input.before.xy / input.before.w * float2(0.5, -0.5) + 0.5) * renderSize;\n"
    "    return clamp(before - (input.position.xy - jitter), -4.0 * renderSize, 4.0 * renderSize);\n"
    "}\n";

/* The vertex shader of that pass: the game's program as translated for the
 * draw itself, and once more with the frame before's constants. Returns an
 * allocated text, or NULL when the program cannot be used for it. */
static char* ld_dlss_velocity_source(const char* vertexSource)
{
    static const char entry[] = "VSOutput main(VSInput input) {";
    const char* body = strstr(vertexSource, entry);
    if (!body || strstr(vertexSource, "rsx_vtex"))
    {
        return NULL;                     /* a vertex texture: not bound in this pass */
    }
    static const char nowBegin[] = "#define main _dlss_now\n";
    static const char between[] =
        "\n#undef main\n"
        "cbuffer VPConstBefore : register(b2) {\n"
        "    float4 _dlss_c[512];\n"
        "    float4 _dlss_posscale;\n"
        "    float4 _dlss_posoffset;\n"
        "};\n"
        "#define vp_c _dlss_c\n"
        "#define vp_posscale _dlss_posscale\n"
        "#define vp_posoffset _dlss_posoffset\n"
        "#define main _dlss_before\n";
    static const char end[] =
        "\n#undef main\n"
        "#undef vp_c\n"
        "#undef vp_posscale\n"
        "#undef vp_posoffset\n"
        "struct DlssVelocityVertex { float4 position : SV_Position; float4 before : DLSSBEFORE; };\n"
        "DlssVelocityVertex main(VSInput input) {\n"
        "    DlssVelocityVertex result;\n"
        "    result.position = _dlss_now(input).pos;\n"
        "    result.before = _dlss_before(input).pos;\n"
        "    return result;\n"
        "}\n";
    const size_t wholeLength = strlen(vertexSource);
    const size_t bodyLength = strlen(body);
    char* text = (char*)malloc(sizeof(nowBegin) + wholeLength + sizeof(between) + bodyLength + sizeof(end));
    if (!text)
    {
        return NULL;
    }
    char* cursor = text;
    memcpy(cursor, nowBegin, sizeof(nowBegin) - 1u);
    cursor += sizeof(nowBegin) - 1u;
    memcpy(cursor, vertexSource, wholeLength);
    cursor += wholeLength;
    memcpy(cursor, between, sizeof(between) - 1u);
    cursor += sizeof(between) - 1u;
    memcpy(cursor, body, bodyLength);
    cursor += bodyLength;
    memcpy(cursor, end, sizeof(end));
    return text;
}

/* A shader through the same memory and disk caches as the game's. Also runs
 * on the background compile workers. */
static ID3DBlob* ld_dlss_compile(const char* source, const char* entryPoint, const char* profile, u32 stage)
{
    const u32 length = (u32)strlen(source);
    const u64 hash = fnv1a(source, length, 1469598103934665603ull);
    AcquireSRWLockExclusive(&g_ld_shader_cache_lock);
    ID3DBlob* shader = shader_disk_cache_load(stage, source, length, hash);
    ReleaseSRWLockExclusive(&g_ld_shader_cache_lock);
    if (shader)
    {
        return shader;
    }
    ID3DBlob* errors = NULL;
    const HRESULT result = D3DCompile(source, length, "dlss", NULL, NULL, entryPoint, profile, 0, 0, &shader, &errors);
    if (FAILED(result))
    {
        static u32 logged = 0;
        if (logged++ < 8)
        {
            fprintf(stderr, "[dlss] shader %s: %.512s\n", entryPoint,
                    errors ? (const char*)errors->lpVtbl->GetBufferPointer(errors) : "did not compile");
        }
        shader = NULL;
    }
    if (errors)
    {
        errors->lpVtbl->Release(errors);
    }
    if (shader)
    {
        AcquireSRWLockExclusive(&g_ld_shader_cache_lock);
        shader_disk_cache_store(stage, source, length, hash, shader);
        ReleaseSRWLockExclusive(&g_ld_shader_cache_lock);
    }
    return shader;
}

/* The pipeline that draws an object's movement, built right after the game's
 * own one (also on the compile workers). NULL for draws that never need it. */
static ID3D12PipelineState* ld_dlss_build_velocity_pso(const char* vertexSource, const render_state_t* renderState,
                                                       const rsx_vertex_layout_plan* layout, int packedPayload)
{
    if (!g.dlss_w || !g_ld_dlss.velocitySignature || !renderState->depth_test || !renderState->depth_write ||
        !renderState->color_mask || renderState->draw_scale_x != ld_scene_scale_x())
    {
        return NULL;
    }
    char* source = ld_dlss_velocity_source(vertexSource);
    if (!source)
    {
        return NULL;
    }
    ID3DBlob* vertexShader = ld_dlss_compile(source, "main", "vs_5_0", 'V');
    free(source);
    if (!vertexShader)
    {
        return NULL;
    }
    D3D12_INPUT_ELEMENT_DESC elements[16];
    const u32 elementCount = layout ? layout->count : RSX_DSP_NUM_VERTEX_ATTR;
    for (u32 slot = 0; slot < elementCount; slot++)
    {
        const u32 attribute = layout ? layout->attrs[slot] : slot;
        D3D12_INPUT_ELEMENT_DESC element = {
            "ATTR", attribute, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,
            layout && !packedPayload ? attribute * 16u : slot * 16u, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0
        };
        elements[slot] = element;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC description;
    memset(&description, 0, sizeof(description));
    apply_render_state(&description, renderState);
    memset(&description.BlendState, 0, sizeof(description.BlendState));
    memset(&description.DepthStencilState, 0, sizeof(description.DepthStencilState));
    description.BlendState.RenderTarget[0].RenderTargetWriteMask =
        D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN;
    description.pRootSignature = g_ld_dlss.velocitySignature;
    description.VS.pShaderBytecode = vertexShader->lpVtbl->GetBufferPointer(vertexShader);
    description.VS.BytecodeLength = vertexShader->lpVtbl->GetBufferSize(vertexShader);
    description.PS.pShaderBytecode = g_ld_dlss.velocityPixelShader->lpVtbl->GetBufferPointer(
        g_ld_dlss.velocityPixelShader);
    description.PS.BytecodeLength = g_ld_dlss.velocityPixelShader->lpVtbl->GetBufferSize(g_ld_dlss.velocityPixelShader);
    description.InputLayout.pInputElementDescs = elementCount ? elements : NULL;
    description.InputLayout.NumElements = elementCount;
    description.SampleMask = 0xFFFFFFFFu;
    description.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    description.NumRenderTargets = 1;
    description.RTVFormats[0] = DXGI_FORMAT_R16G16_FLOAT;
    description.DSVFormat = DXGI_FORMAT_UNKNOWN;
    description.SampleDesc.Count = 1;
    ID3D12PipelineState* pipeline = NULL;
    const HRESULT result = g.dev->lpVtbl->CreateGraphicsPipelineState(g.dev, &description, &IID_ID3D12PipelineState,
                                                                      (void**)&pipeline);
    vertexShader->lpVtbl->Release(vertexShader);
    if (FAILED(result))
    {
        static u32 logged = 0;
        if (logged++ < 4)
        {
            fprintf(stderr, "[dlss] a motion pipeline was not made (0x%08lX)\n", (unsigned long)result);
        }
        return NULL;
    }
    return pipeline;
}

/* What a new pipeline's vertex program needs kept for the next frame. */
static void ld_dlss_describe_program(psocache_t* entry, const u8* programCode, u32 programBytes)
{
    rsx_vp_position_analysis analysis;
    entry->clip_matrix = -1;
    entry->clip_flat = 0;
    entry->position_all = 1;
    entry->position_count = RSX_DSP_NUM_CONSTANTS;
    memset(entry->position_constants, 0xFF, sizeof(entry->position_constants));
    if (!g.dlss_w || rsx_vp_analyze_position(programCode, programBytes, &analysis) < 0)
    {
        return;
    }
    entry->clip_matrix = (s16)analysis.matrix;
    entry->clip_flat = (u8)(analysis.flat != 0);
    entry->position_all = analysis.indexed || !analysis.exact;
    if (entry->position_all)
    {
        return;
    }
    memcpy(entry->position_constants, analysis.constants, sizeof(entry->position_constants));
    if (analysis.matrix >= 0)
    {
        for (u32 row = (u32)analysis.matrix; row < (u32)analysis.matrix + 4u; row++)
        {
            entry->position_constants[row >> 5] |= 1u << (row & 31u);
        }
    }
    u32 count = 0;
    for (u32 slot = 0; slot < RSX_DSP_NUM_CONSTANTS; slot++)
    {
        if (entry->position_constants[slot >> 5] & (1u << (slot & 31u)))
        {
            if ((int)slot == analysis.matrix)
            {
                entry->clip_matrix_at = (u16)count;
            }
            count++;
        }
    }
    entry->position_count = (u16)count;
}

/* ---------------------------------------------------------------------------
 * Start-up
 * -----------------------------------------------------------------------*/
static ID3D12Resource* ld_dlss_texture_mips(u32 width, u32 height, u32 mips, DXGI_FORMAT format,
                                            D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                                            const wchar_t* name)
{
    D3D12_HEAP_PROPERTIES heap;
    memset(&heap, 0, sizeof(heap));
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC description;
    memset(&description, 0, sizeof(description));
    description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    description.Width = width;
    description.Height = height;
    description.DepthOrArraySize = 1;
    description.MipLevels = (UINT16)mips;
    description.Format = format;
    description.SampleDesc.Count = 1;
    description.Flags = flags;
    D3D12_CLEAR_VALUE clear;
    memset(&clear, 0, sizeof(clear));
    clear.Format = format;
    if (format == DXGI_FORMAT_R16G16_FLOAT)
    {
        clear.Color[0] = LD_DLSS_NO_VELOCITY;
        clear.Color[1] = LD_DLSS_NO_VELOCITY;
    }
    ID3D12Resource* texture = NULL;
    if (FAILED(g.dev->lpVtbl->CreateCommittedResource(
            g.dev, &heap, D3D12_HEAP_FLAG_NONE, &description, state,
            (flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ? &clear : NULL, &IID_ID3D12Resource, (void**)&texture)))
    {
        return NULL;
    }
    texture->lpVtbl->SetName(texture, name);
    return texture;
}

static ID3D12Resource* ld_dlss_texture(u32 width, u32 height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
                                       D3D12_RESOURCE_STATES state, const wchar_t* name)
{
    return ld_dlss_texture_mips(width, height, 1, format, flags, state, name);
}

static void ld_dlss_uav_write(u32 slot, ID3D12Resource* texture)
{
    g.dev->lpVtbl->CreateUnorderedAccessView(g.dev, texture, NULL, NULL, srv_cpu(slot));
}

static ID3D12RootSignature* ld_dlss_root_signature(const D3D12_ROOT_SIGNATURE_DESC* description)
{
    ID3DBlob* serialized = NULL;
    ID3DBlob* errors = NULL;
    ID3D12RootSignature* signature = NULL;
    if (SUCCEEDED(D3D12SerializeRootSignature(description, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors)))
    {
        if (FAILED(g.dev->lpVtbl->CreateRootSignature(
                g.dev, 0, serialized->lpVtbl->GetBufferPointer(serialized), serialized->lpVtbl->GetBufferSize(serialized),
                &IID_ID3D12RootSignature, (void**)&signature)))
        {
            signature = NULL;
        }
        serialized->lpVtbl->Release(serialized);
    }
    if (errors)
    {
        errors->lpVtbl->Release(errors);
    }
    return signature;
}

/* u0-u7 follow t0-t7 in the one descriptor table. */
#define LD_DLSS_UAV_IN_TABLE 8u
#define LD_DLSS_COMPUTE_CONSTANTS 32u

/* `shade`: the title's scene shading, for the first pass; NULL for none.
 * `reconstruct`: that pass also makes what Ray Reconstruction goes by. */
static ID3D12PipelineState* ld_dlss_compute_pipeline(const char* pass, const char* shade, int reconstruct)
{
    static const char shadeDefine[] = "\n#define RSX_SCENE_SHADE 1\n";
    const char* reconstructDefine = reconstruct ? "\n#define RSX_RECONSTRUCT 1\n" : "";
    const size_t length = sizeof(k_ld_dlss_declarations_hlsl) + strlen(pass) + strlen(reconstructDefine) +
                          (shade ? sizeof(shadeDefine) + strlen(shade) : 0u) + 1u;
    char* source = (char*)malloc(length);
    if (!source)
    {
        return NULL;
    }
    snprintf(source, length, "%s%s%s%s%s", k_ld_dlss_declarations_hlsl, shade ? shade : "", shade ? shadeDefine : "",
             reconstructDefine, pass);
    ID3DBlob* shader = ld_dlss_compile(source, "main", "cs_5_0", 'C');
    free(source);
    if (!shader)
    {
        return NULL;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC description;
    memset(&description, 0, sizeof(description));
    description.pRootSignature = g_ld_dlss.computeSignature;
    description.CS.pShaderBytecode = shader->lpVtbl->GetBufferPointer(shader);
    description.CS.BytecodeLength = shader->lpVtbl->GetBufferSize(shader);
    ID3D12PipelineState* pipeline = NULL;
    if (FAILED(g.dev->lpVtbl->CreateComputePipelineState(g.dev, &description, &IID_ID3D12PipelineState,
                                                         (void**)&pipeline)))
    {
        pipeline = NULL;
    }
    shader->lpVtbl->Release(shader);
    return pipeline;
}

static int ld_dlss_make_pipelines(void)
{
    D3D12_DESCRIPTOR_RANGE ranges[2];
    memset(ranges, 0, sizeof(ranges));
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = LD_DLSS_UAV_IN_TABLE;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = SRV_TABLE_SIZE - LD_DLSS_UAV_IN_TABLE;
    ranges[1].OffsetInDescriptorsFromTableStart = LD_DLSS_UAV_IN_TABLE;
    D3D12_ROOT_PARAMETER parameters[4];
    memset(parameters, 0, sizeof(parameters));
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants.Num32BitValues = LD_DLSS_COMPUTE_CONSTANTS;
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
    g_ld_dlss.computeSignature = ld_dlss_root_signature(&description);

    D3D12_DESCRIPTOR_RANGE depthRange;
    memset(&depthRange, 0, sizeof(depthRange));
    depthRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    depthRange.NumDescriptors = SRV_TABLE_SIZE;
    memset(parameters, 0, sizeof(parameters));
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[0].Descriptor.ShaderRegister = 0;
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[1].Descriptor.ShaderRegister = 2;
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[2].Constants.ShaderRegister = 1;
    parameters[2].Constants.Num32BitValues = 4;
    parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[3].DescriptorTable.NumDescriptorRanges = 1;
    parameters[3].DescriptorTable.pDescriptorRanges = &depthRange;
    parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    memset(&description, 0, sizeof(description));
    description.NumParameters = 4;
    description.pParameters = parameters;
    description.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    g_ld_dlss.velocitySignature = ld_dlss_root_signature(&description);
    g_ld_dlss.velocityPixelShader = ld_dlss_compile(k_ld_dlss_velocity_ps_hlsl, "main", "ps_5_0", 'P');
    if (!g_ld_dlss.computeSignature || !g_ld_dlss.velocitySignature || !g_ld_dlss.velocityPixelShader)
    {
        return 0;
    }
    g_ld_dlss.preparePipeline = ld_dlss_compute_pipeline(k_ld_dlss_prepare_hlsl, NULL, 0);
    g_ld_dlss.finishPipeline = ld_dlss_compute_pipeline(k_ld_dlss_finish_hlsl, NULL, 0);
    return g_ld_dlss.preparePipeline && g_ld_dlss.finishPipeline;
}

static int ld_dlss_make_resources(u32 width, u32 height)
{
    ld_dlss_state* dlss = &g_ld_dlss;
    const D3D12_RESOURCE_FLAGS writable = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    dlss->velocity = ld_dlss_texture(width, height, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                     D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, L"dlss object motion");
    dlss->linearColour = ld_dlss_texture(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, writable,
                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"dlss colour in");
    dlss->motion = ld_dlss_texture(width, height, DXGI_FORMAT_R16G16_FLOAT, writable,
                                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"dlss motion in");
    dlss->output = ld_dlss_texture(dlss->outputWidth, dlss->outputHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, writable,
                                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"dlss out");
    dlss->encoded = ld_dlss_texture(dlss->outputWidth, dlss->outputHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, writable,
                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, L"dlss picture");
    for (u32 index = 0; index < 2; index++)
    {
        dlss->steadyDepth[index] = ld_dlss_texture(dlss->outputWidth, dlss->outputHeight, DXGI_FORMAT_R32_FLOAT, writable,
                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, L"dlss depth out");
    }
    if (!dlss->velocity || !dlss->linearColour || !dlss->motion || !dlss->output || !dlss->encoded ||
        !dlss->steadyDepth[0] || !dlss->steadyDepth[1])
    {
        return 0;
    }
    for (u32 index = 0; index < 2; index++)
    {
        srv_write_zdepth(SRV_DLSS_DEPTH0 + index, dlss->steadyDepth[index]);
        uav_write_zdepth(UAV_DLSS_DEPTH0 + index, dlss->steadyDepth[index]);
    }
    g.dev->lpVtbl->CreateRenderTargetView(g.dev, dlss->velocity, NULL, rtv_handle(RTV_DLSS_VELOCITY));
    srv_write(SRV_DLSS_VELOCITY, dlss->velocity);
    srv_write(SRV_DLSS_MOTION, dlss->motion);
    srv_write(SRV_DLSS_OUTPUT, dlss->output);
    srv_write(SRV_DLSS_ENCODED, dlss->encoded);
    ld_dlss_uav_write(UAV_DLSS_LINEAR, dlss->linearColour);
    ld_dlss_uav_write(UAV_DLSS_MOTION, dlss->motion);
    ld_dlss_uav_write(UAV_DLSS_ENCODED, dlss->encoded);

    D3D12_HEAP_PROPERTIES heap;
    memset(&heap, 0, sizeof(heap));
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC buffer;
    memset(&buffer, 0, sizeof(buffer));
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = (u64)LD_DLSS_UPLOAD_BANK_BYTES * LD_BANKS;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_RANGE nothingRead = {0, 0};
    if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &heap, D3D12_HEAP_FLAG_NONE, &buffer,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource,
                                                      (void**)&dlss->upload)) ||
        FAILED(dlss->upload->lpVtbl->Map(dlss->upload, 0, &nothingRead, (void**)&dlss->uploadMapped)))
    {
        return 0;
    }
    dlss->logs[0] = (ld_dlss_log*)calloc(1, sizeof(ld_dlss_log));
    dlss->logs[1] = (ld_dlss_log*)calloc(1, sizeof(ld_dlss_log));
    dlss->uploadFrame = UINT32_MAX;
    return dlss->logs[0] && dlss->logs[1];
}

static const char* ld_dlss_mode_name(rsx_dlss_mode mode)
{
    static const char* const names[6] = {"off", "DLAA", "Quality", "Balanced", "Performance", "Ultra Performance"};
    return (u32)mode < 6u ? names[mode] : "off";
}

/* At renderer start, once the render scale is settled and before the first
 * surface is made: their sizes follow from it. */
static void ld_dlss_start(void)
{
    ld_dlss_state* dlss = &g_ld_dlss;
    g.dlss_w = 0;
    g.dlss_h = 0;
    LONG mode = InterlockedCompareExchange(&g_ld_requested_dlss, 0, 0);
    const char* override = getenv("LD_DLSS");   /* 0-5, as rsx_dlss_mode */
    if (override && *override)
    {
        mode = atoi(override);
    }
    if (mode <= RSX_DLSS_OFF || mode > RSX_DLSS_ULTRA_PERFORMANCE)
    {
        snprintf(dlss->status, sizeof(dlss->status), "Off");
        return;
    }
    dlss->mode = (rsx_dlss_mode)mode;
    if (!g.present_pso[0])
    {
        snprintf(dlss->status, sizeof(dlss->status), "Not available: the display pass is missing");
        return;
    }
    wchar_t programFolder[MAX_PATH];
    wchar_t dataFolder[MAX_PATH];
    const DWORD pathLength = GetModuleFileNameW(NULL, programFolder, MAX_PATH);
    if (!pathLength || pathLength >= MAX_PATH || !GetTempPathW(MAX_PATH, dataFolder))
    {
        snprintf(dlss->status, sizeof(dlss->status), "Not available: the program's folder was not found");
        return;
    }
    wchar_t* lastSeparator = wcsrchr(programFolder, L'\\');
    if (lastSeparator)
    {
        *lastSeparator = 0;
    }
    char reason[160] = "";
    if (!rsx_dlss_start(g.dev, programFolder, dataFolder, reason, sizeof(reason)))
    {
        snprintf(dlss->status, sizeof(dlss->status), "Not available: %s", reason);
        fprintf(stderr, "[dlss] %s\n", dlss->status);
        return;
    }
    dlss->outputWidth = ld_scaled_x(g.width);
    dlss->outputHeight = ld_scaled(g.height);
    u32 width = 0;
    u32 height = 0;
    /* The feature itself is made now as well: if the card has no room for it,
     * nothing is made at the smaller size yet. */
    const int highRange = ld_float_targets_active();
    if (!rsx_dlss_render_size(dlss->mode, dlss->outputWidth, dlss->outputHeight, &width, &height) ||
        !ld_dlss_make_pipelines() || !ld_dlss_make_resources(width, height) ||
        !rsx_dlss_create(g.list, dlss->mode, width, height, dlss->outputWidth, dlss->outputHeight, highRange, 0))
    {
        snprintf(dlss->status, sizeof(dlss->status), "Not available: it could not be set up for %ux%u",
                 dlss->outputWidth, dlss->outputHeight);
        fprintf(stderr, "[dlss] %s\n", dlss->status);
        rsx_dlss_stop();
        return;
    }
    g.dlss_w = width;
    g.dlss_h = height;
    dlss->jitterPicture = 0;
    dlss->resultPicture = 0;
    g.dlss_picture = 1;
    snprintf(dlss->status, sizeof(dlss->status), "%s: %ux%u to %ux%u", ld_dlss_mode_name(dlss->mode), width, height,
             dlss->outputWidth, dlss->outputHeight);
    fprintf(stderr, "[dlss] %s, %s colour\n", dlss->status, highRange ? "linear high range" : "display-encoded");
}

static void ld_dlss_release(void* object)
{
    if (object)
    {
        ((IUnknown*)object)->lpVtbl->Release((IUnknown*)object);
    }
}

/* The textures Ray Reconstruction goes by; the GPU must be done with them. */
static void ld_dlss_release_guides(void)
{
    for (u32 index = 0; index < LD_DLSS_GUIDES; index++)
    {
        ld_dlss_release(g_ld_dlss.guides[index]);
        g_ld_dlss.guides[index] = NULL;
    }
}

static int ld_dlss_make_guides(void)
{
    static const DXGI_FORMAT formats[LD_DLSS_GUIDES] = {DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                                        DXGI_FORMAT_R8G8B8A8_UNORM};
    static const wchar_t* const names[LD_DLSS_GUIDES] = {L"dlss albedo", L"dlss normals", L"dlss gloss"};
    for (u32 index = 0; index < LD_DLSS_GUIDES; index++)
    {
        g_ld_dlss.guides[index] = ld_dlss_texture(g.dlss_w, g.dlss_h, formats[index], D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS, names[index]);
        if (!g_ld_dlss.guides[index])
        {
            return 0;
        }
        ld_dlss_uav_write(UAV_DLSS_ALBEDO + index, g_ld_dlss.guides[index]);
    }
    return 1;
}

/* At shutdown: the GPU is idle and no pipeline is being built. */
static void ld_dlss_stop(void)
{
    ld_dlss_state* dlss = &g_ld_dlss;
    rsx_dlss_stop();
    for (u32 entryIndex = 0; entryIndex < g.n_psos; entryIndex++)
    {
        ld_dlss_release((void*)g.psos[entryIndex].velocity_pso);
        g.psos[entryIndex].velocity_pso = NULL;
    }
    ld_dlss_release(dlss->computeSignature);
    ld_dlss_release(dlss->preparePipeline);
    ld_dlss_release(dlss->finishPipeline);
    ld_dlss_release(dlss->velocitySignature);
    ld_dlss_release(dlss->velocityPixelShader);
    ld_dlss_release(dlss->velocity);
    ld_dlss_release(dlss->linearColour);
    ld_dlss_release(dlss->motion);
    ld_dlss_release_guides();
    ld_dlss_release(dlss->output);
    ld_dlss_release(dlss->encoded);
    ld_dlss_release(dlss->steadyDepth[0]);
    ld_dlss_release(dlss->steadyDepth[1]);
    ld_dlss_release(dlss->upload);
    free(dlss->logs[0]);
    free(dlss->logs[1]);
    memset(dlss, 0, sizeof(*dlss));
}

/* The mip bias that goes with drawing smaller than the output, in hundredths
 * (the SDK's formula; DLAA gets its -1 too): DLSS puts the finer texture
 * detail together over several frames. */
static LONG ld_dlss_lod_bias(void)
{
    if (!g.dlss_h || g.dlss_plain || !g_ld_dlss.resultPicture)
    {
        return 0;                        /* ... or it has not made a picture yet */
    }
    static LONG extra = LONG_MIN;
    if (extra == LONG_MIN)
    {
        const char* text = getenv("LD_DLSS_LOD");
        extra = text && *text ? (LONG)(atof(text) * 100.0) : -100;
    }
    return (LONG)(100.0 * log2((double)g.dlss_h / (double)g_ld_dlss.outputHeight)) + extra;
}

/* ---------------------------------------------------------------------------
 * While the scene is drawn
 * -----------------------------------------------------------------------*/
static float ld_dlss_halton(u32 index, u32 base)
{
    float result = 0.0f;
    float fraction = 1.0f;
    while (index)
    {
        fraction /= (float)base;
        result += fraction * (float)(index % base);
        index /= base;
    }
    return result;
}

/* Whether the current draw is a flat picture: the same w for every vertex,
 * from the program itself or from an orthographic matrix in its constants. */
static int ld_dlss_flat_draw(void)
{
    const psocache_t* entry = &g.psos[g_ld_current_pso.entry];
    if (entry->clip_flat || !entry->position_count)
    {
        return 1;                        /* ... or vertices already in clip space */
    }
    if (entry->clip_matrix < 0)
    {
        return 0;
    }
    const u32* rowW = g.rsx.constants[entry->clip_matrix + 3];
    return ((rowW[0] | rowW[1] | rowW[2]) & 0x7FFFFFFFu) == 0u;
}

/* Whether the draw about to be made into `target` is part of the 3D scene,
 * so that it takes this frame's jitter: anything going into a scene buffer
 * DLSS draws smaller except flat pictures (the copy from one buffer to the
 * other, the shadow quad, tints), which must stay pixel on pixel. */
static int ld_dlss_jitter_draw(u32 target)
{
    if (!ld_surface_dlss_sized(&g.surfaces[target]) || ld_dlss_flat_draw())
    {
        return 0;
    }
    ld_dlss_state* dlss = &g_ld_dlss;
    if (dlss->jitterPicture != g.dlss_picture)
    {
        dlss->jitterPicture = g.dlss_picture;
        const double ratio = (double)dlss->outputHeight / (double)g.dlss_h;
        u32 phases = (u32)(8.0 * ratio * ratio + 0.999);
        phases = dlss->reconstructs && phases < 64u ? 64u : phases;      /* it wants more of them, 32 at least */
        const u32 index = dlss->jitterPhase % phases + 1u;
        dlss->jitter[0] = ld_dlss_halton(index, 2) - 0.5f;
        dlss->jitter[1] = ld_dlss_halton(index, 3) - 0.5f;
        static int off = -1;
        if (off < 0)
        {
            const char* text = getenv("LD_DLSS_JITTER");
            off = text && *text == '0';
        }
        if (off)
        {
            dlss->jitter[0] = 0.0f;
            dlss->jitter[1] = 0.0f;
        }
        dlss->jitterClip[0] = 2.0f * dlss->jitter[0] / (float)g.dlss_w;
        dlss->jitterClip[1] = -2.0f * dlss->jitter[1] / (float)g.dlss_h;
    }
    return 1;
}

/* For soft cut-outs (rsx_fp_apply_alpha_coverage): where their 4x4 pattern
 * starts this frame, so that DLSS gathers it into a partly covered edge, and
 * the mip bias DLSS adds. Zeros without DLSS. */
static void ld_dlss_cutout_options(float options[3])
{
    options[0] = 0.0f;
    options[1] = 0.0f;
    options[2] = 0.0f;
    if (!g.dlss_w || g.dlss_plain)
    {
        return;
    }
    /* 5 steps through the 16 places with every four frames spread out. */
    const u32 place = (g_ld_dlss.jitterPhase * 5u) & 15u;
    options[0] = (float)(place & 3u);
    options[1] = (float)(place >> 2);
    options[2] = (float)ld_dlss_lod_bias() / 100.0f;
}

/* After a draw into a scene buffer. `jittered`: ld_dlss_jitter_draw said so;
 * `transform` as used (with the jitter then). */
static void ld_dlss_note_draw(u32 depthSlot, int depthTest, int depthWrite, int jittered, const float transform[8],
                              const D3D12_VIEWPORT* viewport, const D3D12_RECT* scissor,
                              const D3D12_VERTEX_BUFFER_VIEW* vertices, const D3D12_INDEX_BUFFER_VIEW* indices,
                              u32 count)
{
    if (!jittered || !depthSlot || !depthTest || !depthWrite || !g_ld_draw_geometry_key)
    {
        return;
    }
    ld_dlss_log* log = g_ld_dlss.logs[g_ld_dlss.logNow];
    if (log->picture != g.dlss_picture)
    {
        log->picture = g.dlss_picture;
        log->drawCount = 0;
        log->constantCount = 0;
        memset(log->heads, 0, sizeof(log->heads));
    }
    const u32 entryIndex = g_ld_current_pso.entry;
    const psocache_t* entry = &g.psos[entryIndex];
    const int colour = rsx_dsp_reg(&g.rsx, M_COLOR_MASK) != 0u;
    if (!colour && entry->position_all)
    {
        return;                          /* only good for a vote on the camera, and 8 KB */
    }
    if (log->drawCount >= LD_DLSS_MAX_DRAWS || log->constantCount + entry->position_count > LD_DLSS_MAX_CONSTANTS)
    {
        static int logged = 0;
        if (!logged)
        {
            logged = 1;
            fprintf(stderr, "[dlss] frame %u: more than %u draws to remember; the rest move with the camera\n",
                    g_ld_frames, log->drawCount);
        }
        return;
    }
    u64 key = rsx_geom_hash_u64(g_ld_draw_geometry_key, g_ld_current_pso.vp_hash);
    key = rsx_geom_hash_u64(key, ((u64)count << 1) | (u64)(colour ? 1 : 0));
    key |= 1u;
    const u32 drawIndex = log->drawCount++;
    ld_dlss_draw* draw = &log->draws[drawIndex];
    draw->key = key;
    draw->entry = entryIndex;
    draw->constants = log->constantCount;
    draw->next = 0;
    draw->last = drawIndex + 1u;
    draw->geometryEpoch = g_ld_geometry_epoch;
    draw->count = count;
    draw->indexed = indices != NULL;
    draw->colour = colour;
    memcpy(draw->transform, transform, sizeof(draw->transform));
    draw->transform[4] -= g_ld_dlss.jitterClip[0];
    draw->transform[5] -= g_ld_dlss.jitterClip[1];
    draw->viewport = *viewport;
    draw->scissor = *scissor;
    draw->vertices = *vertices;
    if (indices)
    {
        draw->indices = *indices;
    }
    u32 (*kept)[4] = &log->constants[log->constantCount];
    if (entry->position_all)
    {
        memcpy(kept, g.rsx.constants, (size_t)RSX_DSP_NUM_CONSTANTS * 16u);
    }
    else
    {
        u32 keptCount = 0;
        for (u32 word = 0; word < 16; word++)
        {
            unsigned long bits = entry->position_constants[word];
            unsigned long bit = 0;
            while (_BitScanForward(&bit, bits))
            {
                bits &= bits - 1u;
                memcpy(kept[keptCount++], g.rsx.constants[word * 32u + bit], 16);
            }
        }
    }
    log->constantCount += entry->position_count;

    u32 slot = (u32)(key ^ (key >> 29)) & (LD_DLSS_HASH_SLOTS - 1u);
    while (log->heads[slot] && log->draws[log->heads[slot] - 1u].key != key)
    {
        slot = (slot + 1u) & (LD_DLSS_HASH_SLOTS - 1u);
    }
    if (!log->heads[slot])
    {
        log->heads[slot] = drawIndex + 1u;
    }
    else
    {
        ld_dlss_draw* first = &log->draws[log->heads[slot] - 1u];
        log->draws[first->last - 1u].next = drawIndex + 1u;
        first->last = drawIndex + 1u;
    }
}

/* Follows how the frame is put together, draw by draw: which scene buffers
 * hold this frame's 3D, with which depth, and how it gets to the screen. */
static void ld_dlss_follow_draw(u32 target, u32 depthSlot, const u32* sources, u32 sourceCount)
{
    ld_dlss_state* dlss = &g_ld_dlss;
    surface_t* surface = &g.surfaces[target];
    /* Perspective without the depth test is part of the scene as well, unless
     * the frame began flat (ld_flat_scene_target_wanted). */
    const int solid = depthSlot && !ld_dlss_flat_draw() &&
                      ((rsx_dsp_reg(&g.rsx, M_DEPTH_TEST_ENABLE) & 1u) || surface->dlss_flat != g.dlss_picture);
    if (ld_surface_is_scene(surface->w, surface->h))
    {
        if (solid)
        {
            /* What comes after the scene has gone to the screen is not in this
             * picture: in the Netherworld the creatures are drawn once more, on
             * their own, into a buffer of fading trails (0x3440000) that the
             * next frame's scene gets laid over it. */
            dlss->flow.scene = 1;
            dlss->flow.pending |= !dlss->flow.resolved;
            dlss->flow.mixed |= !dlss->flow.resolved && surface->dlss_flat == g.dlss_picture;
            surface->dlss_picture = g.dlss_picture;
            surface->dlss_zslot = depthSlot;
            return;
        }
        /* A flat draw that reads a scene hands it on (the copy before the
         * effects are drawn). */
        for (u32 sourceIndex = 0; sourceIndex < sourceCount; sourceIndex++)
        {
            const surface_t* source = &g.surfaces[sources[sourceIndex]];
            if (ld_surface_is_scene(source->w, source->h) && source->dlss_picture == g.dlss_picture)
            {
                surface->dlss_picture = g.dlss_picture;
                surface->dlss_zslot = source->dlss_zslot;
                surface->noise_picture = source->noise_picture;
            }
        }
        if (surface->dlss_picture != g.dlss_picture)
        {
            surface->dlss_flat = g.dlss_picture;
        }
        return;
    }
    if (surface->w != g.width || surface->h != g.height)
    {
        return;
    }
    dlss->flow.direct |= solid;
    for (u32 sourceIndex = 0; sourceIndex < sourceCount; sourceIndex++)
    {
        const surface_t* source = &g.surfaces[sources[sourceIndex]];
        if (!ld_surface_is_scene(source->w, source->h) || source->dlss_picture != g.dlss_picture)
        {
            continue;
        }
        if (!(rsx_dsp_reg(&g.rsx, M_BLEND_ENABLE) & 1u))
        {
            dlss->flow.resolved = 1;
            dlss->flow.pending = 0;
        }
        else if (!dlss->flow.resolved)
        {
            dlss->flow.blended = 1;
        }
    }
}

/* ... and a clear of a scene buffer: what it held is done with. */
static void ld_dlss_follow_clear(u32 target)
{
    surface_t* surface = &g.surfaces[target];
    if (!g.dlss_w || !ld_surface_is_scene(surface->w, surface->h))
    {
        return;
    }
    if (surface->dlss_picture == g.dlss_picture)
    {
        if (g_ld_dlss.flow.resolved)
        {
            /* The scene has gone to the screen: this is the game's next frame,
             * in the same shown one. It gets a jitter and a result of its own. */
            g.dlss_picture++;
            g_ld_ring_epoch++;           /* no repeat of a draw from before (ld_repeat_draw) */
            g_ld_dlss.flow.resolved = 0;
            g_ld_dlss.flow.pending = 0;
        }
        else
        {
            g_ld_dlss.flow.restarts++;
        }
    }
    surface->dlss_picture = 0;
    surface->dlss_flat = 0;
}

/* At the end of every shown frame: whether the next one is for DLSS. A
 * picture that goes to the screen whole is. After two frames in a row of
 * anything else (a single one turns up when a menu opens) everything is drawn
 * as without DLSS, until a few have been like that again. Frames without 3D
 * (menus) do not count. */
static void ld_dlss_frame_ends(void)
{
    ld_dlss_state* dlss = &g_ld_dlss;
    if (!g.dlss_w)
    {
        return;
    }
    const int before = g.dlss_plain;
    if (dlss->flow.scene)
    {
        const int fits = !dlss->flow.restarts && !dlss->flow.pending && !dlss->flow.blended && !dlss->flow.mixed;
        dlss->fittingFrames = fits ? dlss->fittingFrames + 1u : 0u;
        dlss->oddFrames = fits ? 0u : dlss->oddFrames + 1u;
        g.dlss_plain = g.dlss_plain ? dlss->fittingFrames < 3u : dlss->oddFrames >= 2u;
    }
    static int forced = -1;
    if (forced < 0)
    {
        const char* text = getenv("LD_DLSS_PLAIN");   /* 1: always as without DLSS, for comparison */
        forced = text && *text == '1';
    }
    if (dlss->failed || forced)
    {
        g.dlss_plain = 1;
    }
    if (g.dlss_plain != before)
    {
        dlss->logBeforeValid = 0;        /* what it remembers is from before the break */
        static u32 logged = 0;
        if (logged++ < 24u)
        {
            fprintf(stderr, g.dlss_plain ? "[dlss] frame %u: drawn as without DLSS from here (%s)\n"
                                         : "[dlss] frame %u: DLSS again%s\n",
                    g_ld_frames,
                    !g.dlss_plain              ? ""
                    : dlss->failed             ? "it failed"
                    : dlss->flow.restarts      ? "several pictures in one frame"
                    : dlss->flow.blended       ? "the scene is blended into the page"
                    : dlss->flow.mixed         ? "a menu with 3D in it"
                                               : "the scene does not go to the screen whole");
        }
    }
    memset(&dlss->flow, 0, sizeof(dlss->flow));
    g.dlss_picture++;
}

/* What a replacement shader is told about the scene it reads
 * (LD_DLSS_SCENE_DEFINES): y, its picture's width over the scene buffer's; w,
 * whether DLSS made that picture. They share the vec4 of the alpha reference. */
static void ld_dlss_scene_options(u32 pixelConstants, int upscaled, const u32* sources, u32 sourceCount)
{
    if (!g.psos[g_ld_current_pso.entry].scene_reader || !g.ps_cb_mapped || !ld_fp_constants_buffered())
    {
        return;
    }
    float squeeze = 1.0f;
    for (u32 sourceIndex = 0; sourceIndex < sourceCount && !upscaled; sourceIndex++)
    {
        const surface_t* source = &g.surfaces[sources[sourceIndex]];
        if (ld_surface_is_scene(source->w, source->h))
        {
            squeeze = source->halved ? 1.0f : 0.5f;
            break;
        }
    }
    const float made = upscaled ? 1.0f : 0.0f;
    u8* options = g.ps_cb_mapped + pixelConstants + (size_t)(g.fp_constants.count ? g.fp_constants.count : 1u) * 16u;
    memcpy(options + 4, &squeeze, sizeof(squeeze));
    memcpy(options + 12, &made, sizeof(made));
}

/* ---------------------------------------------------------------------------
 * A scene buffer's two surfaces
 * -----------------------------------------------------------------------*/

/* Whether two surfaces are one scene buffer of the game's: the one DLSS draws
 * smaller and its render-scale twin. */
static int ld_dlss_same_buffer(u32 first, u32 second)
{
    const surface_t* one = &g.surfaces[first];
    const surface_t* other = &g.surfaces[second];
    return g.dlss_w && one->raised != other->raised && one->tex && other->tex && one->location == other->location &&
           one->offset == other->offset && one->w == other->w && one->h == other->h && one->fmt == other->fmt &&
           ld_surface_is_scene(one->w, one->h);
}

static void ld_dlss_barrier(D3D12_RESOURCE_BARRIER* barrier, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                            D3D12_RESOURCE_STATES after)
{
    memset(barrier, 0, sizeof(*barrier));
    barrier->Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier->Transition.pResource = resource;
    barrier->Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier->Transition.StateBefore = before;
    barrier->Transition.StateAfter = after;
}

/* Whether what DLSS made last is the picture surface `index` still holds. */
static int ld_dlss_result_is(u32 index)
{
    const ld_dlss_state* dlss = &g_ld_dlss;
    return dlss->resultPicture && dlss->resultSurface == index &&
           dlss->resultGeneration == g.surfaces[index].last_write_generation;
}

/* Brings the picture in surface `twinIndex` into `target`, as DLSS finished it
 * if it did, with its alpha: the Netherworld's trails of light are laid over
 * the scene by theirs, and without it they covered everything with black. Two
 * descriptor tables. */
static void ld_dlss_take_twin(u32 target, u32 twinIndex)
{
    surface_t* surface = &g.surfaces[target];
    surface_t* twin = &g.surfaces[twinIndex];
    ID3D12PipelineState* pipeline =
        surface->fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? g.present_pso_float[LD_PRESENT_COPY] : g.present_pso[LD_PRESENT_COPY];
    u32 slots[SRV_TABLE_SIZE];
    for (u32 slotIndex = 0; slotIndex < SRV_TABLE_SIZE; slotIndex++)
    {
        slots[slotIndex] = SRV_WHITE;
    }
    const int finished = ld_dlss_result_is(twinIndex);
    const u32 calm = finished ? 0u : ld_rt_calm(twinIndex);
    slots[0] = finished ? SRV_DLSS_ENCODED : calm ? calm : SRV_SURFACE_BASE + twinIndex;
    const D3D12_GPU_DESCRIPTOR_HANDLE table = srv_table(slots);
    if (!pipeline || !table.ptr)
    {
        return;
    }
    const float fromWidth = (float)(finished ? g_ld_dlss.outputWidth : ld_surface_x(twin, twin->w));
    const float fromHeight = (float)(finished ? g_ld_dlss.outputHeight : ld_surface_scaled(twin, twin->h));
    const float width = (float)ld_surface_x(surface, surface->w);
    const float height = (float)ld_surface_scaled(surface, surface->h);
    const float constants[12] = {fromWidth, fromHeight, 1.0f / fromWidth, 1.0f / fromHeight, width, height,
                                 1.0f / width, 1.0f / height, 0.0f, 0.0f, 0.0f, 0.0f};
    D3D12_RESOURCE_BARRIER barrier;
    ld_dlss_barrier(&barrier, twin->tex, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
    const D3D12_CPU_DESCRIPTOR_HANDLE renderTarget = rtv_handle(LD_SWAP_BUFFERS + target);
    const D3D12_VIEWPORT viewport = {0.0f, 0.0f, width, height, 0.0f, 1.0f};
    const D3D12_RECT scissor = {0, 0, (LONG)width, (LONG)height};
    ID3D12DescriptorHeap* heaps[] = {g.srv_heap, g.smp_heap};
    g.list->lpVtbl->OMSetRenderTargets(g.list, 1, &renderTarget, FALSE, NULL);
    g.list->lpVtbl->RSSetViewports(g.list, 1, &viewport);
    g.list->lpVtbl->RSSetScissorRects(g.list, 1, &scissor);
    g.list->lpVtbl->SetDescriptorHeaps(g.list, 2, heaps);
    g.list->lpVtbl->SetGraphicsRootSignature(g.list, g.present_rootsig);
    g.list->lpVtbl->SetPipelineState(g.list, pipeline);
    g.list->lpVtbl->SetGraphicsRoot32BitConstants(g.list, 0, 12, constants, 0);
    g.list->lpVtbl->SetGraphicsRootDescriptorTable(g.list, 1, table);
    g.list->lpVtbl->IASetPrimitiveTopology(g.list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->lpVtbl->DrawInstanced(g.list, 3, 1, 0, 0);
    ld_dlss_barrier(&barrier, twin->tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
    surface->hdr_stage = twin->hdr_stage;
    surface->hdr_frame = twin->hdr_frame;
    surface->occluded = twin->occluded;
    ld_surface_note_write(target, LD_SURFACE_WRITE_COPY);
}

/* Before a draw into surface `target`: when it is half of a scene buffer and
 * the other half was drawn into last, it takes over that picture first. Changes
 * all of the list's state; 0 when the renderer has stopped. */
static int ld_dlss_sync_twin(u32 target)
{
    const surface_t* surface = &g.surfaces[target];
    if (!g.dlss_w || !ld_surface_is_scene(surface->w, surface->h))
    {
        return 1;
    }
    for (u32 index = 0; index < g.n_surfaces; index++)
    {
        const surface_t* twin = &g.surfaces[index];
        if (!ld_dlss_same_buffer(index, target))
        {
            continue;
        }
        const int bothCleared = surface->last_write_generation == surface->last_clear_generation &&
                                twin->last_write_generation == twin->last_clear_generation;
        if (twin->last_write_generation <= surface->last_write_generation || bothCleared)
        {
            return 1;
        }
        if (g.srv_ring_used + 2u > ld_srv_end())
        {
            ld_flush(LD_FLUSH_DESCRIPTOR_RING);
            if (!g.ready)
            {
                return 0;
            }
            g.srv_ring_used = ld_srv_base();
            g_ld_ring_epoch++;
        }
        if (ld_surface_dlss_sized(surface) && twin->dlss_flat == g.dlss_picture && !g_ld_dlss.flow.resolved &&
            (rsx_dsp_reg(&g.rsx, M_DEPTH_TEST_ENABLE) & 1u))
        {
            g_ld_dlss.flow.mixed = 1;
        }
        ld_dlss_take_twin(target, index);
        return 1;
    }
    return 1;
}

/* Whether the picture about to be shown needs no more anti-aliasing: DLSS
 * made this frame's scene, or there is no 3D in the frame (a menu, a message
 * over a stored picture that DLSS made). */
static int ld_dlss_antialiased(void)
{
    const ld_dlss_state* dlss = &g_ld_dlss;
    return g.dlss_w && (dlss->resultPicture == g.dlss_picture || (!dlss->flow.scene && !dlss->flow.direct));
}

/* ---------------------------------------------------------------------------
 * What moved, and the camera
 * -----------------------------------------------------------------------*/

/* Row-major 4x4; a point is a column. */
typedef struct {
    double m[4][4];
} ld_dlss_matrix;

static int ld_dlss_invert(const ld_dlss_matrix* source, ld_dlss_matrix* result)
{
    /* Gauss-Jordan with partial pivoting. */
    double work[4][8];
    for (u32 row = 0; row < 4; row++)
    {
        for (u32 column = 0; column < 4; column++)
        {
            work[row][column] = source->m[row][column];
            work[row][column + 4] = row == column ? 1.0 : 0.0;
        }
    }
    for (u32 column = 0; column < 4; column++)
    {
        u32 pivot = column;
        for (u32 row = column + 1; row < 4; row++)
        {
            if (fabs(work[row][column]) > fabs(work[pivot][column]))
            {
                pivot = row;
            }
        }
        if (!(fabs(work[pivot][column]) > 1.0e-30))
        {
            return 0;
        }
        if (pivot != column)
        {
            for (u32 entry = 0; entry < 8; entry++)
            {
                const double swapped = work[pivot][entry];
                work[pivot][entry] = work[column][entry];
                work[column][entry] = swapped;
            }
        }
        const double scale = 1.0 / work[column][column];
        for (u32 entry = 0; entry < 8; entry++)
        {
            work[column][entry] *= scale;
        }
        for (u32 row = 0; row < 4; row++)
        {
            const double factor = work[row][column];
            if (row == column || factor == 0.0)
            {
                continue;
            }
            for (u32 entry = 0; entry < 8; entry++)
            {
                work[row][entry] -= factor * work[column][entry];
            }
        }
    }
    for (u32 row = 0; row < 4; row++)
    {
        for (u32 column = 0; column < 4; column++)
        {
            result->m[row][column] = work[row][column + 4];
        }
    }
    return 1;
}

static void ld_dlss_multiply(const ld_dlss_matrix* first, const ld_dlss_matrix* second, ld_dlss_matrix* result)
{
    for (u32 row = 0; row < 4; row++)
    {
        for (u32 column = 0; column < 4; column++)
        {
            result->m[row][column] = first->m[row][0] * second->m[0][column] + first->m[row][1] * second->m[1][column] +
                                     first->m[row][2] * second->m[2][column] + first->m[row][3] * second->m[3][column];
        }
    }
}

/* Object (or world) space to D3D clip space for a remembered draw. */
static int ld_dlss_clip_matrix(const ld_dlss_log* log, const ld_dlss_draw* draw, ld_dlss_matrix* result)
{
    const psocache_t* entry = &g.psos[draw->entry];
    if (entry->clip_matrix < 0)
    {
        return 0;
    }
    const u32 at = draw->constants + (entry->position_all ? (u32)entry->clip_matrix : entry->clip_matrix_at);
    float rows[4][4];
    memcpy(rows, log->constants[at], sizeof(rows));
    for (u32 column = 0; column < 4; column++)
    {
        const double w = rows[3][column];
        result->m[0][column] = (double)rows[0][column] * draw->transform[0] + w * draw->transform[4];
        result->m[1][column] = (double)rows[1][column] * draw->transform[1] + w * draw->transform[5];
        result->m[2][column] = (double)rows[2][column] * draw->transform[2] + w * draw->transform[6];
        result->m[3][column] = w;
    }
    return 1;
}

/* Clip space now -> clip space the frame before, for what this draw is
 * attached to. */
static int ld_dlss_draw_motion(const ld_dlss_log* now, const ld_dlss_draw* drawNow, const ld_dlss_log* before,
                               const ld_dlss_draw* drawBefore, ld_dlss_matrix* result, double* depth)
{
    ld_dlss_matrix clipNow;
    ld_dlss_matrix clipBefore;
    ld_dlss_matrix inverse;
    if (!ld_dlss_clip_matrix(now, drawNow, &clipNow) || !ld_dlss_clip_matrix(before, drawBefore, &clipBefore) ||
        !ld_dlss_invert(&clipNow, &inverse))
    {
        return 0;
    }
    ld_dlss_multiply(&clipBefore, &inverse, result);
    /* How far away it is, for comparing movements there: its origin, or
     * twenty near-plane distances when that is behind the camera. */
    const double originW = clipNow.m[3][3];
    const double originDepth = originW > 1.0 ? clipNow.m[2][3] / originW : 0.0;
    *depth = originDepth > 0.5 && originDepth < 1.0 ? originDepth : 0.95;
    return 1;
}

/* Whether two such movements take five places of the picture, `depth` away,
 * to within `tolerance` render pixels of each other. */
static int ld_dlss_same_motion(const ld_dlss_matrix* first, const ld_dlss_matrix* second, double depth,
                               double tolerance)
{
    static const double places[5][2] = {{0.0, 0.0}, {-0.7, -0.7}, {0.7, -0.7}, {-0.7, 0.7}, {0.7, 0.7}};
    const double limitX = tolerance * 2.0 / (double)g.dlss_w;
    const double limitY = tolerance * 2.0 / (double)g.dlss_h;
    for (u32 place = 0; place < 5; place++)
    {
        double at[2][4];
        for (u32 which = 0; which < 2; which++)
        {
            const ld_dlss_matrix* matrix = which ? second : first;
            for (u32 row = 0; row < 4; row++)
            {
                at[which][row] = matrix->m[row][0] * places[place][0] + matrix->m[row][1] * places[place][1] +
                                 matrix->m[row][2] * depth + matrix->m[row][3];
            }
        }
        if (at[0][3] <= 1.0e-9 || at[1][3] <= 1.0e-9)
        {
            if (at[0][3] <= 1.0e-9 && at[1][3] <= 1.0e-9)
            {
                continue;
            }
            return 0;
        }
        if (!(fabs(at[0][0] / at[0][3] - at[1][0] / at[1][3]) <= limitX) ||
            !(fabs(at[0][1] / at[0][3] - at[1][1] / at[1][3]) <= limitY))
        {
            return 0;
        }
    }
    return 1;
}

static const ld_dlss_draw* ld_dlss_first_of_key(const ld_dlss_log* log, u64 key)
{
    u32 slot = (u32)(key ^ (key >> 29)) & (LD_DLSS_HASH_SLOTS - 1u);
    while (log->heads[slot])
    {
        const ld_dlss_draw* draw = &log->draws[log->heads[slot] - 1u];
        if (draw->key == key)
        {
            return draw;
        }
        slot = (slot + 1u) & (LD_DLSS_HASH_SLOTS - 1u);
    }
    return NULL;
}

/* The camera's movement: the one most things agree on. Only draws whose
 * geometry was drawn once in each frame vote. */
#define LD_DLSS_VOTERS 64u
static int ld_dlss_find_camera(const ld_dlss_log* now, const ld_dlss_log* before, ld_dlss_matrix* camera)
{
    static ld_dlss_matrix motions[LD_DLSS_VOTERS];
    double depths[LD_DLSS_VOTERS];
    u32 voters = 0;
    const u32 step = now->drawCount / LD_DLSS_VOTERS + 1u;
    for (u32 offset = 0; offset < step && voters < LD_DLSS_VOTERS; offset++)
    {
        for (u32 drawIndex = offset; drawIndex < now->drawCount && voters < LD_DLSS_VOTERS; drawIndex += step)
        {
            const ld_dlss_draw* draw = &now->draws[drawIndex];
            if (g.psos[draw->entry].clip_matrix < 0 || draw->next || ld_dlss_first_of_key(now, draw->key) != draw)
            {
                continue;
            }
            const ld_dlss_draw* match = ld_dlss_first_of_key(before, draw->key);
            if (match && !match->next &&
                ld_dlss_draw_motion(now, draw, before, match, &motions[voters], &depths[voters]))
            {
                voters++;
            }
        }
        if (voters >= 16u)
        {
            break;
        }
    }
    /* Counted to a tenth of a pixel first, so that something drifting slowly
     * is not taken for the camera; more loosely if that finds no majority. */
    u32 best = 0;
    u32 bestVotes = 0;
    for (u32 pass = 0; pass < 2u && bestVotes * 2u <= voters; pass++)
    {
        bestVotes = 0;
        for (u32 candidate = 0; candidate < voters && candidate < 12u && bestVotes < voters; candidate++)
        {
            u32 votes = 0;
            for (u32 voter = 0; voter < voters; voter++)
            {
                votes += (u32)ld_dlss_same_motion(&motions[candidate], &motions[voter], depths[voter],
                                                  pass ? 0.5 : 0.1);
            }
            if (votes > bestVotes)
            {
                bestVotes = votes;
                best = candidate;
            }
        }
    }
    if (!bestVotes || (voters > 2u && bestVotes < 2u))
    {
        return 0;
    }
    /* A cut: the picture jumps by more than a quarter of its width at once.
     * Nothing turns that fast; DLSS is to start over. */
    static const ld_dlss_matrix standingStill = {
        {{1.0, 0.0, 0.0, 0.0}, {0.0, 1.0, 0.0, 0.0}, {0.0, 0.0, 1.0, 0.0}, {0.0, 0.0, 0.0, 1.0}}};
    *camera = motions[best];
    return ld_dlss_same_motion(camera, &standingStill, 0.95, 0.25 * (double)g.dlss_w);
}

/* How unlike two draws' constants are, for telling apart things that share
 * their geometry (four of the same creature). The camera's part is left out
 * by comparing the first one's matrix as the camera's movement predicts it. */
static double ld_dlss_difference(const ld_dlss_log* now, const ld_dlss_draw* drawNow, const ld_dlss_log* before,
                                 const ld_dlss_draw* drawBefore, const ld_dlss_matrix* camera)
{
    const psocache_t* entry = &g.psos[drawNow->entry];
    double difference = 0.0;
    ld_dlss_matrix clipNow;
    ld_dlss_matrix clipBefore;
    if (ld_dlss_clip_matrix(now, drawNow, &clipNow) && ld_dlss_clip_matrix(before, drawBefore, &clipBefore))
    {
        ld_dlss_matrix predicted;
        ld_dlss_multiply(camera, &clipNow, &predicted);
        for (u32 row = 0; row < 4; row++)
        {
            for (u32 column = 0; column < 4; column++)
            {
                difference += fabs(predicted.m[row][column] - clipBefore.m[row][column]);
            }
        }
    }
    const u32 matrixFirst = entry->clip_matrix < 0 ? UINT32_MAX
                                                   : (entry->position_all ? (u32)entry->clip_matrix : entry->clip_matrix_at);
    const u32 step = entry->position_count > 128u ? 3u : 1u;
    for (u32 index = 0; index < entry->position_count; index += step)
    {
        if (index >= matrixFirst && index < matrixFirst + 4u)
        {
            continue;
        }
        float valueNow[4];
        float valueBefore[4];
        memcpy(valueNow, now->constants[drawNow->constants + index], 16);
        memcpy(valueBefore, before->constants[drawBefore->constants + index], 16);
        for (u32 component = 0; component < 4; component++)
        {
            const double apart = fabs((double)valueNow[component] - (double)valueBefore[component]);
            difference += apart < 1.0e6 ? apart : 1.0e6;
        }
    }
    return difference;
}

/* The same things in the frame before, for all the draws of one geometry
 * (`first` and what follows it, at most LD_DLSS_GROUP): the only one there was,
 * or each the most alike of those not taken by another, the surest pairs
 * first. NULL for one that has come into view. Returns how many draws. */
#define LD_DLSS_GROUP 64u
#define LD_DLSS_GROUP_PAIRED 16u
static u32 ld_dlss_match_group(const ld_dlss_log* now, const ld_dlss_draw* first, const ld_dlss_log* before,
                               const ld_dlss_matrix* camera, const ld_dlss_draw* matches[LD_DLSS_GROUP], int* alone)
{
    const ld_dlss_draw* candidates[LD_DLSS_GROUP];
    u8 taken[LD_DLSS_GROUP] = {0};
    u32 candidateCount = 0;
    u32 count = 0;
    for (const ld_dlss_draw* candidate = ld_dlss_first_of_key(before, first->key);
         candidate && candidateCount < LD_DLSS_GROUP;
         candidate = candidate->next ? &before->draws[candidate->next - 1u] : NULL)
    {
        candidates[candidateCount++] = candidate;
    }
    const ld_dlss_draw* draws[LD_DLSS_GROUP];
    for (const ld_dlss_draw* draw = first; draw && count < LD_DLSS_GROUP;
         draw = draw->next ? &now->draws[draw->next - 1u] : NULL)
    {
        draws[count] = draw;
        matches[count++] = NULL;
    }
    *alone = count == 1u && candidateCount == 1u;
    if (*alone)
    {
        matches[0] = candidates[0];
        return 1;
    }
    if (count <= LD_DLSS_GROUP_PAIRED && candidateCount <= LD_DLSS_GROUP_PAIRED)
    {
        double difference[LD_DLSS_GROUP_PAIRED][LD_DLSS_GROUP_PAIRED];
        for (u32 place = 0; place < count; place++)
        {
            for (u32 other = 0; other < candidateCount; other++)
            {
                difference[place][other] = ld_dlss_difference(now, draws[place], before, candidates[other], camera);
            }
        }
        const u32 pairs = count < candidateCount ? count : candidateCount;
        for (u32 pair = 0; pair < pairs; pair++)
        {
            u32 bestPlace = LD_DLSS_GROUP;
            u32 bestOther = 0;
            for (u32 place = 0; place < count; place++)
            {
                for (u32 other = 0; other < candidateCount && !matches[place]; other++)
                {
                    if (!taken[other] &&
                        (bestPlace == LD_DLSS_GROUP || difference[place][other] < difference[bestPlace][bestOther]))
                    {
                        bestPlace = place;
                        bestOther = other;
                    }
                }
            }
            if (bestPlace == LD_DLSS_GROUP)
            {
                break;
            }
            matches[bestPlace] = candidates[bestOther];
            taken[bestOther] = 1;
        }
        return count;
    }
    /* Many of one thing (a fence, plants): each looks around its own place,
     * and a pair counts only when both are the other's most alike. One that
     * comes into view at the front then does not push all the rest on to their
     * neighbours. */
    const u32 window = 6u + (count > candidateCount ? count - candidateCount : candidateCount - count);
    u32 choice[LD_DLSS_GROUP];
    u32 chosenBy[LD_DLSS_GROUP];
    double chosenDifference[LD_DLSS_GROUP];
    for (u32 other = 0; other < candidateCount; other++)
    {
        chosenBy[other] = LD_DLSS_GROUP;
        chosenDifference[other] = 0.0;
    }
    for (u32 place = 0; place < count; place++)
    {
        double bestDifference = 0.0;
        choice[place] = LD_DLSS_GROUP;
        for (u32 other = place > window ? place - window : 0u; other < candidateCount && other <= place + window; other++)
        {
            const double difference = ld_dlss_difference(now, draws[place], before, candidates[other], camera);
            if (choice[place] == LD_DLSS_GROUP || difference < bestDifference)
            {
                choice[place] = other;
                bestDifference = difference;
            }
            if (chosenBy[other] == LD_DLSS_GROUP || difference < chosenDifference[other])
            {
                chosenBy[other] = place;
                chosenDifference[other] = difference;
            }
        }
    }
    for (u32 place = 0; place < count; place++)
    {
        if (choice[place] != LD_DLSS_GROUP && chosenBy[choice[place]] == place)
        {
            matches[place] = candidates[choice[place]];
        }
    }
    return count;
}

/* Whether anything but the camera's matrix changed in what the position is
 * made from (bones, sway). */
static int ld_dlss_shape_changed(const ld_dlss_log* now, const ld_dlss_draw* drawNow, const ld_dlss_log* before,
                                 const ld_dlss_draw* drawBefore)
{
    const psocache_t* entry = &g.psos[drawNow->entry];
    const u32 (*constantsNow)[4] = (const u32 (*)[4]) & now->constants[drawNow->constants];
    const u32 (*constantsBefore)[4] = (const u32 (*)[4]) & before->constants[drawBefore->constants];
    const u32 count = entry->position_count;
    if (entry->clip_matrix < 0)
    {
        return memcmp(constantsNow, constantsBefore, (size_t)count * 16u) != 0;
    }
    const u32 matrixFirst = entry->position_all ? (u32)entry->clip_matrix : entry->clip_matrix_at;
    const u32 after = matrixFirst + 4u;
    return memcmp(constantsNow, constantsBefore, (size_t)matrixFirst * 16u) != 0 ||
           memcmp(constantsNow + after, constantsBefore + after, (size_t)(count - after) * 16u) != 0;
}

static void ld_dlss_write_constants(u8* block, const ld_dlss_log* log, const ld_dlss_draw* draw, const float jitterClip[2])
{
    const psocache_t* entry = &g.psos[draw->entry];
    const u32 (*kept)[4] = (const u32 (*)[4]) & log->constants[draw->constants];
    if (entry->position_all)
    {
        memcpy(block, kept, (size_t)RSX_DSP_NUM_CONSTANTS * 16u);
    }
    else
    {
        u32 keptCount = 0;
        for (u32 word = 0; word < 16; word++)
        {
            unsigned long bits = entry->position_constants[word];
            unsigned long bit = 0;
            while (_BitScanForward(&bit, bits))
            {
                bits &= bits - 1u;
                memcpy(block + (size_t)(word * 32u + bit) * 16u, kept[keptCount++], 16);
            }
        }
    }
    float transform[8];
    memcpy(transform, draw->transform, sizeof(transform));
    if (jitterClip)
    {
        transform[4] += jitterClip[0];
        transform[5] += jitterClip[1];
    }
    memcpy(block + (size_t)RSX_DSP_NUM_CONSTANTS * 16u, transform, sizeof(transform));
}

/* Draws what moved on its own into the velocity target. `camera` is NULL when
 * the two frames have nothing in common. Leaves the target readable by
 * compute shaders. */
static void ld_dlss_draw_velocity(u32 depthSlot, const ld_dlss_matrix* camera)
{
    ld_dlss_state* dlss = &g_ld_dlss;
    const ld_dlss_log* now = dlss->logs[dlss->logNow];
    const ld_dlss_log* before = dlss->logs[dlss->logNow ^ 1u];
    D3D12_RESOURCE_BARRIER barrier;
    ld_dlss_barrier(&barrier, dlss->velocity, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
    const D3D12_CPU_DESCRIPTOR_HANDLE target = rtv_handle(RTV_DLSS_VELOCITY);
    const float nothing[4] = {LD_DLSS_NO_VELOCITY, LD_DLSS_NO_VELOCITY, 0.0f, 0.0f};
    g.list->lpVtbl->ClearRenderTargetView(g.list, target, nothing, 0, NULL);
    static int disabled = -1;
    if (disabled < 0)
    {
        const char* text = getenv("LD_DLSS_OBJECTS");   /* 0: camera movement only */
        disabled = text && *text == '0';
    }
    if (camera && now->picture == g.dlss_picture && !disabled)
    {
        u32 slots[SRV_TABLE_SIZE];
        for (u32 slotIndex = 0; slotIndex < SRV_TABLE_SIZE; slotIndex++)
        {
            slots[slotIndex] = SRV_WHITE;
        }
        slots[0] = SRV_ZDEPTH_BASE + depthSlot - 1u;
        const D3D12_GPU_DESCRIPTOR_HANDLE table = srv_table(slots);
        const u64 uploadAddress = dlss->upload->lpVtbl->GetGPUVirtualAddress(dlss->upload);
        if (dlss->uploadBank != g.bank || dlss->uploadFrame != g_ld_frames)
        {
            dlss->uploadBank = g.bank;
            dlss->uploadFrame = g_ld_frames;
            dlss->uploadUsed = 0;
        }
        u32 uploadAt = g.bank * LD_DLSS_UPLOAD_BANK_BYTES + dlss->uploadUsed;
        const u32 uploadEnd = (g.bank + 1u) * LD_DLSS_UPLOAD_BANK_BYTES;
        int bound = 0;
        for (u32 drawIndex = 0; table.ptr && drawIndex < now->drawCount; drawIndex++)
        {
            const ld_dlss_draw* first = &now->draws[drawIndex];
            if (!first->colour || ld_dlss_first_of_key(now, first->key) != first)
            {
                continue;                /* the depth pass, or handled with the first of its kind */
            }
            /* Hundreds of one thing (the towns' plants) stand still: the group
             * ends at LD_DLSS_GROUP. */
            const ld_dlss_draw* matches[LD_DLSS_GROUP];
            int alone = 1;
            const u32 groupSize = ld_dlss_match_group(now, first, before, camera, matches, &alone);
            const ld_dlss_draw* current = first;
            for (u32 place = 0; place < groupSize;
                 place++, current = current->next ? &now->draws[current->next - 1u] : current)
            {
                const psocache_t* entry = &g.psos[current->entry];
                const ld_dlss_draw* match = matches[place];
                if (!match || g.psos[match->entry].position_count != entry->position_count)
                {
                    continue;
                }
                dlss->statMatched++;
                ld_dlss_matrix motion;
                double depth = 0.95;
                const int placed = ld_dlss_draw_motion(now, current, before, match, &motion, &depth);
                if (placed && ld_dlss_same_motion(&motion, camera, depth, 0.1) &&
                    !ld_dlss_shape_changed(now, current, before, match))
                {
                    continue;            /* it stands still: the camera's movement is its own */
                }
                /* One of several, and nothing near where it would have been:
                 * another one of them, which has come into view. */
                if (!alone && placed && !ld_dlss_same_motion(&motion, camera, depth, 0.06 * (double)g.dlss_w))
                {
                    continue;
                }
                dlss->statMoved++;
                ID3D12PipelineState* pipeline = entry->velocity_pso;
                if (!pipeline)
                {
                    dlss->statNoPipeline++;
                    continue;
                }
                if (current->geometryEpoch != g_ld_geometry_epoch || uploadAt + 2u * CB_BLOCK_ALIGNED > uploadEnd)
                {
                    continue;
                }
                ld_dlss_write_constants(dlss->uploadMapped + uploadAt, now, current, dlss->jitterClip);
                ld_dlss_write_constants(dlss->uploadMapped + uploadAt + CB_BLOCK_ALIGNED, before, match, NULL);
                if (!bound)
                {
                    bound = 1;
                    ID3D12DescriptorHeap* heaps[] = {g.srv_heap, g.smp_heap};
                    const float constants[4] = {(float)g.dlss_w, (float)g.dlss_h, dlss->jitter[0], dlss->jitter[1]};
                    g.list->lpVtbl->OMSetRenderTargets(g.list, 1, &target, FALSE, NULL);
                    g.list->lpVtbl->SetDescriptorHeaps(g.list, 2, heaps);
                    g.list->lpVtbl->SetGraphicsRootSignature(g.list, dlss->velocitySignature);
                    g.list->lpVtbl->SetGraphicsRoot32BitConstants(g.list, 2, 4, constants, 0);
                    g.list->lpVtbl->SetGraphicsRootDescriptorTable(g.list, 3, table);
                    g.list->lpVtbl->IASetPrimitiveTopology(g.list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                }
                g.list->lpVtbl->SetPipelineState(g.list, pipeline);
                g.list->lpVtbl->SetGraphicsRootConstantBufferView(g.list, 0, uploadAddress + uploadAt);
                g.list->lpVtbl->SetGraphicsRootConstantBufferView(g.list, 1, uploadAddress + uploadAt + CB_BLOCK_ALIGNED);
                g.list->lpVtbl->RSSetViewports(g.list, 1, &current->viewport);
                g.list->lpVtbl->RSSetScissorRects(g.list, 1, &current->scissor);
                if (current->vertices.StrideInBytes)
                {
                    g.list->lpVtbl->IASetVertexBuffers(g.list, 0, 1, &current->vertices);
                }
                if (current->indexed)
                {
                    g.list->lpVtbl->IASetIndexBuffer(g.list, &current->indices);
                    g.list->lpVtbl->DrawIndexedInstanced(g.list, current->count, 1, 0, 0, 0);
                }
                else
                {
                    g.list->lpVtbl->DrawInstanced(g.list, current->count, 1, 0, 0);
                }
                uploadAt += 2u * CB_BLOCK_ALIGNED;
                dlss->uploadUsed += 2u * CB_BLOCK_ALIGNED;
                dlss->statVelocityDraws++;
            }
        }
    }
    ld_dlss_barrier(&barrier, dlss->velocity, D3D12_RESOURCE_STATE_RENDER_TARGET,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
}

/* ---------------------------------------------------------------------------
 * The upscale
 * -----------------------------------------------------------------------*/

/* Before a draw into `target` that reads `sources`: the scene buffer among
 * them whose picture DLSS should make first (or has made already), or
 * LD_INVALID_SURFACE. */
static u32 ld_dlss_scene_source(u32 target, const u32* sources, u32 sourceCount)
{
    const surface_t* screen = &g.surfaces[target];
    if (!g.dlss_w || g_ld_dlss.failed || screen->w != g.width || screen->h != g.height)
    {
        return LD_INVALID_SURFACE;
    }
    for (u32 sourceIndex = 0; sourceIndex < sourceCount; sourceIndex++)
    {
        const u32 source = sources[sourceIndex];
        const surface_t* scene = &g.surfaces[source];
        if (!ld_surface_dlss_sized(scene))
        {
            continue;
        }
        if (ld_dlss_result_is(source))
        {
            return source;               /* read again, or shown again without new 3D */
        }
        if (scene->dlss_picture != g.dlss_picture || !scene->dlss_zslot || g_ld_dlss.resultPicture == g.dlss_picture)
        {
            continue;
        }
        if (!(rsx_dsp_reg(&g.rsx, M_BLEND_ENABLE) & 1u))
        {
            return source;
        }
    }
    return LD_INVALID_SURFACE;
}

/* Descriptor tables ld_dlss_run takes. */
#define LD_DLSS_TABLES 4u

static void ld_dlss_dispatch(ID3D12PipelineState* pipeline, const u32 slots[SRV_TABLE_SIZE],
                             const float constants[LD_DLSS_COMPUTE_CONSTANTS], u32 width, u32 height)
{
    const D3D12_GPU_DESCRIPTOR_HANDLE table = srv_table(slots);
    if (!table.ptr)
    {
        return;
    }
    ID3D12DescriptorHeap* heaps[] = {g.srv_heap, g.smp_heap};
    g.list->lpVtbl->SetDescriptorHeaps(g.list, 2, heaps);
    g.list->lpVtbl->SetComputeRootSignature(g.list, g_ld_dlss.computeSignature);
    g.list->lpVtbl->SetPipelineState(g.list, pipeline);
    g.list->lpVtbl->SetComputeRoot32BitConstants(g.list, 0, LD_DLSS_COMPUTE_CONSTANTS, constants, 0);
    g.list->lpVtbl->SetComputeRootDescriptorTable(g.list, 1, table);
    g.list->lpVtbl->Dispatch(g.list, (width + 7u) / 8u, (height + 7u) / 8u, 1);
}

/* Diagnostics: one texture's texels as they are, into a file
 * ("RAW1", width, height, bytes per texel as u32, then the rows). */
static void ld_dlss_save_texture(ID3D12Resource* texture, D3D12_RESOURCE_STATES state, const char* path)
{
    D3D12_RESOURCE_DESC description;
    texture->lpVtbl->GetDesc(texture, &description);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    UINT64 bytes = 0;
    UINT64 rowBytes = 0;
    UINT rows = 0;
    g.dev->lpVtbl->GetCopyableFootprints(g.dev, &description, 0, 1, 0, &footprint, &rows, &rowBytes, &bytes);
    D3D12_HEAP_PROPERTIES heap;
    memset(&heap, 0, sizeof(heap));
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer;
    memset(&buffer, 0, sizeof(buffer));
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = bytes;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* readback = NULL;
    if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &heap, D3D12_HEAP_FLAG_NONE, &buffer,
                                                      D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource,
                                                      (void**)&readback)))
    {
        return;
    }
    D3D12_RESOURCE_BARRIER barrier;
    ld_dlss_barrier(&barrier, texture, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION from;
    D3D12_TEXTURE_COPY_LOCATION to;
    memset(&from, 0, sizeof(from));
    memset(&to, 0, sizeof(to));
    from.pResource = texture;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.pResource = readback;
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = footprint;
    g.list->lpVtbl->CopyTextureRegion(g.list, &to, 0, 0, 0, &from, NULL);
    ld_dlss_barrier(&barrier, texture, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
    ld_flush(LD_FLUSH_READBACK);
    u8* mapped = NULL;
    const D3D12_RANGE all = {0, (SIZE_T)bytes};
    FILE* file = fopen(path, "wb");
    if (file && SUCCEEDED(readback->lpVtbl->Map(readback, 0, &all, (void**)&mapped)))
    {
        const u32 header[3] = {(u32)description.Width, description.Height, (u32)(rowBytes / description.Width)};
        fwrite("RAW1", 1, 4, file);
        fwrite(header, 1, sizeof(header), file);
        for (u32 row = 0; row < rows; row++)
        {
            fwrite(mapped + (size_t)row * footprint.Footprint.RowPitch, 1, (size_t)rowBytes, file);
        }
        readback->lpVtbl->Unmap(readback, 0, NULL);
    }
    if (file)
    {
        fclose(file);
    }
    readback->lpVtbl->Release(readback);
}

/* LD_DLSS_DUMP=<dir>: when <dir>\go appears, what DLSS was given and made in
 * the next frames (as many as the number in it, 4 by default) goes into
 * <dir>\f<frame>.<name>.raw, with the jitter and the camera's movement in
 * f<frame>.txt. */
static void ld_dlss_dump(const zdepth_t* depth, const float constants[LD_DLSS_COMPUTE_CONSTANTS])
{
    static const char* folder = (const char*)-1;
    static u32 framesLeft = 0;
    if (folder == (const char*)-1)
    {
        folder = getenv("LD_DLSS_DUMP");
    }
    if (!folder || !*folder)
    {
        return;
    }
    char path[MAX_PATH * 2];
    if (!framesLeft)
    {
        snprintf(path, sizeof(path), "%s\\go", folder);
        FILE* gate = fopen(path, "rb");
        if (!gate)
        {
            return;
        }
        char text[16] = "";
        const size_t length = fread(text, 1, sizeof(text) - 1u, gate);
        text[length] = 0;
        fclose(gate);
        remove(path);
        framesLeft = atoi(text) > 0 ? (u32)atoi(text) : 4u;
    }
    framesLeft--;
    ld_dlss_state* dlss = &g_ld_dlss;
    const struct { const char* name; ID3D12Resource* texture; D3D12_RESOURCE_STATES state; } saved[6] = {
        {"colour", dlss->linearColour, D3D12_RESOURCE_STATE_UNORDERED_ACCESS},
        {"motion", dlss->motion, D3D12_RESOURCE_STATE_UNORDERED_ACCESS},
        {"objects", dlss->velocity, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE},
        {"depth", depth->snapshot, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE},
        {"output", dlss->output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS},
        {"steady", dlss->steadyDepth[dlss->steadyNow], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE},
    };
    for (u32 index = 0; index < 6 && g.ready; index++)
    {
        snprintf(path, sizeof(path), "%s\\f%06u.%s.raw", folder, g_ld_frames, saved[index].name);
        ld_dlss_save_texture(saved[index].texture, saved[index].state, path);
    }
    snprintf(path, sizeof(path), "%s\\f%06u.txt", folder, g_ld_frames);
    FILE* file = fopen(path, "wb");
    if (file)
    {
        for (u32 index = 0; index < LD_DLSS_COMPUTE_CONSTANTS; index++)
        {
            fprintf(file, "%.9g%s", (double)constants[index], index % 4u == 3u ? "\n" : " ");
        }
        fprintf(file, "\n");
        fclose(file);
    }
}

static void ld_dlss_log_statistics(void)
{
    ld_dlss_state* dlss = &g_ld_dlss;
    if (++dlss->statFrames < 600u)
    {
        return;
    }
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    const double frames = (double)dlss->statFrames;
    fprintf(stderr,
            "[dlss] a frame: %.0f draws remembered, %.0f found again, %.1f moved on their own, %.1f drawn for it "
            "(%.1f without a pipeline yet), %.2f ms of CPU; %u restarts in %u frames\n",
            (double)dlss->statDraws / frames, (double)dlss->statMatched / frames, (double)dlss->statMoved / frames,
            (double)dlss->statVelocityDraws / frames, (double)dlss->statNoPipeline / frames,
            1000.0 * (double)dlss->statTicks / (double)frequency.QuadPart / frames, dlss->statResets, dlss->statFrames);
    dlss->statFrames = 0;
    dlss->statDraws = 0;
    dlss->statMatched = 0;
    dlss->statMoved = 0;
    dlss->statVelocityDraws = 0;
    dlss->statNoPipeline = 0;
    dlss->statResets = 0;
    dlss->statTicks = 0;
}

/* Makes the render-scale picture of scene buffer `source` (in RENDER_TARGET,
 * left there). Needs LD_DLSS_TABLES free descriptor tables; changes all of
 * the list's state. 1 when SRV_DLSS_ENCODED holds it, with its depth in
 * SRV_DLSS_DEPTH0 + g_ld_dlss.steadyNow. */
static int ld_dlss_run(u32 source)
{
    ld_dlss_state* dlss = &g_ld_dlss;
    surface_t* scene = &g.surfaces[source];
    if (ld_dlss_result_is(source))
    {
        return 1;
    }
    const u32 depthSlot = scene->dlss_zslot;
    zdepth_t* depth = &g.zdepths[depthSlot - 1u];
    if (!zdepth_snapshot(depthSlot) || ld_surface_x(scene, scene->w) != g.dlss_w ||
        ld_surface_scaled(scene, scene->h) != g.dlss_h || ld_scale_pixels(depth->snapshot_w, depth->scale_x) < g.dlss_w ||
        ld_scale_pixels(depth->snapshot_h, depth->scale) < g.dlss_h)
    {
        static u32 logged = 0;
        if (logged++ < 8)
        {
            fprintf(stderr, "[dlss] frame %u: scene 0x%X %ux%u with depth 0x%X (%ux%u known) not upscaled\n", g_ld_frames,
                    scene->offset, scene->w, scene->h, depth->offset, depth->snapshot_w, depth->snapshot_h);
        }
        return 0;
    }
    LARGE_INTEGER began;
    QueryPerformanceCounter(&began);
    const int highRange = ld_float_targets_active() || dlss->reconstructs;
    const ld_dlss_log* now = dlss->logs[dlss->logNow];
    const ld_dlss_log* before = dlss->logs[dlss->logNow ^ 1u];
    ld_dlss_matrix camera;
    const int cameraKnown = dlss->logBeforeValid && now->picture == g.dlss_picture && ld_dlss_find_camera(now, before, &camera);
    dlss->statDraws += now->picture == g.dlss_picture ? now->drawCount : 0u;
    dlss->statResets += cameraKnown ? 0u : 1u;
    dlss->runs++;
    dlss->resultDepth = depthSlot;
    dlss->cameraKnown = cameraKnown;
    if (cameraKnown)
    {
        memcpy(dlss->camera, camera.m, sizeof(dlss->camera));
    }
    ld_dlss_draw_velocity(depthSlot, cameraKnown ? &camera : NULL);

    float constants[LD_DLSS_COMPUTE_CONSTANTS];
    memset(constants, 0, sizeof(constants));
    if (cameraKnown)
    {
        /* The shader gives 1 - z, which keeps its precision far away. */
        for (u32 row = 0; row < 4; row++)
        {
            constants[row * 4u + 0u] = (float)camera.m[row][0];
            constants[row * 4u + 1u] = (float)camera.m[row][1];
            constants[row * 4u + 2u] = (float)-camera.m[row][2];
            constants[row * 4u + 3u] = (float)(camera.m[row][3] + camera.m[row][2]);
        }
    }
    constants[16] = (float)g.dlss_w;
    constants[17] = (float)g.dlss_h;
    constants[18] = 1.0f / (float)g.dlss_w;
    constants[19] = 1.0f / (float)g.dlss_h;
    constants[20] = (float)dlss->outputWidth;
    constants[21] = (float)dlss->outputHeight;
    constants[22] = 1.0f / (float)dlss->outputWidth;
    constants[23] = 1.0f / (float)dlss->outputHeight;
    constants[24] = dlss->jitter[0];
    constants[25] = dlss->jitter[1];
    constants[26] = cameraKnown ? 1.0f : 0.0f;
    constants[27] = highRange ? 1.0f : 0.0f;
    static float view = -1.0f;
    if (view < 0.0f)
    {
        const char* text = getenv("LD_DLSS_VIEW");   /* 1: the motion it gets; 2: what moved on its own */
        view = text && *text ? (float)atoi(text) : 0.0f;
    }
    constants[28] = view;
    constants[29] = (float)fmod((double)dlss->jitterPhase * 0.6180339887498949, 1.0);
    u32 guideSlots[2] = {SRV_WHITE, SRV_WHITE};
    ID3D12Resource* guidesFrom[2] = {NULL, NULL};
    const int guided = dlss->reconstructs && ld_rt_guides(depthSlot, g.dlss_w, g.dlss_h, guideSlots, guidesFrom);
    constants[30] = guided ? 1.0f : 0.0f;
    constants[31] = ld_rt_noise_in(source) ? 0.0f : 1.0f;

    /* The title's shading of the scene, rebuilt when it changes (a setting). */
    const char* shade = (const char*)InterlockedCompareExchangePointer(&g_ld_scene_shade, NULL, NULL);
    if (shade != dlss->shadeSource)
    {
        ID3D12PipelineState* pipeline = ld_dlss_compute_pipeline(k_ld_dlss_prepare_hlsl, shade, dlss->reconstructs);
        if (pipeline)
        {
            ld_wait_idle();
            ld_dlss_release(dlss->preparePipeline);
            dlss->preparePipeline = pipeline;
        }
        dlss->shadeSource = shade;
    }

    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_BARRIER barriers[11u + LD_DLSS_GUIDES];
    ld_dlss_barrier(&barriers[0], scene->tex, D3D12_RESOURCE_STATE_RENDER_TARGET, read);
    ld_dlss_barrier(&barriers[1], depth->snapshot, rest, read);
    if (guided)
    {
        ld_dlss_barrier(&barriers[2], guidesFrom[0], D3D12_RESOURCE_STATE_RENDER_TARGET, read);
        ld_dlss_barrier(&barriers[3], guidesFrom[1], D3D12_RESOURCE_STATE_RENDER_TARGET, read);
    }
    g.list->lpVtbl->ResourceBarrier(g.list, guided ? 4u : 2u, barriers);
    u32 slots[SRV_TABLE_SIZE];
    for (u32 slotIndex = 0; slotIndex < SRV_TABLE_SIZE; slotIndex++)
    {
        slots[slotIndex] = slotIndex < LD_DLSS_UAV_IN_TABLE ? SRV_WHITE : UAV_DLSS_ENCODED;
    }
    slots[0] = SRV_SURFACE_BASE + source;
    slots[1] = SRV_ZDEPTH_BASE + depthSlot - 1u;
    slots[2] = SRV_DLSS_VELOCITY;
    slots[LD_DLSS_UAV_IN_TABLE + 0u] = UAV_DLSS_LINEAR;
    slots[LD_DLSS_UAV_IN_TABLE + 1u] = UAV_DLSS_MOTION;
    slots[LD_DLSS_UAV_IN_TABLE + 2u] = UAV_DLSS_ENCODED;
    if (dlss->reconstructs)
    {
        slots[6] = guideSlots[0];
        slots[7] = guideSlots[1];
        slots[LD_DLSS_UAV_IN_TABLE + 4u] = UAV_DLSS_ALBEDO;
        slots[LD_DLSS_UAV_IN_TABLE + 5u] = UAV_DLSS_NORMALS;
        slots[LD_DLSS_UAV_IN_TABLE + 6u] = UAV_DLSS_GLOSS;
    }
    ld_dlss_dispatch(dlss->preparePipeline, slots, constants, g.dlss_w, g.dlss_h);
    const u32 guideCount = dlss->reconstructs ? LD_DLSS_GUIDES : 0u;
    ld_dlss_barrier(&barriers[0], dlss->linearColour, write, read);
    ld_dlss_barrier(&barriers[1], dlss->motion, write, read);
    for (u32 index = 0; index < guideCount; index++)
    {
        ld_dlss_barrier(&barriers[2u + index], dlss->guides[index], write, read);
    }
    g.list->lpVtbl->ResourceBarrier(g.list, 2u + guideCount, barriers);

    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    rsx_dlss_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.colour = dlss->linearColour;
    frame.depth = depth->snapshot;
    frame.motion = dlss->motion;
    frame.output = dlss->output;
    frame.jitterX = dlss->jitter[0];
    frame.jitterY = dlss->jitter[1];
    frame.reset = !cameraKnown || dlss->startsOver;
    frame.albedo = dlss->guides[0];
    frame.normals = dlss->guides[1];
    frame.gloss = dlss->guides[2];
    const double milliseconds =
        dlss->resultTicks ? 1000.0 * (double)(began.QuadPart - dlss->resultTicks) / (double)frequency.QuadPart : 16.7;
    frame.frameMilliseconds = (float)(milliseconds < 1.0 ? 1.0 : (milliseconds > 100.0 ? 100.0 : milliseconds));
    const int upscaled = rsx_dlss_evaluate(g.list, &frame);
    dlss->startsOver = 0;

    const u32 steadyBefore = dlss->steadyNow;
    const u32 steadyNow = steadyBefore ^ 1u;
    ld_dlss_barrier(&barriers[0], dlss->output, write, read);
    ld_dlss_barrier(&barriers[1], dlss->encoded, rest, write);
    ld_dlss_barrier(&barriers[2], dlss->steadyDepth[steadyBefore], rest, read);
    ld_dlss_barrier(&barriers[3], dlss->steadyDepth[steadyNow], rest, write);
    g.list->lpVtbl->ResourceBarrier(g.list, 4, barriers);
    if (upscaled)
    {
        slots[3] = SRV_DLSS_OUTPUT;
        slots[4] = SRV_DLSS_MOTION;
        slots[5] = SRV_DLSS_DEPTH0 + steadyBefore;
        slots[LD_DLSS_UAV_IN_TABLE + 3u] = UAV_DLSS_DEPTH0 + steadyNow;
        dlss->steadyNow = steadyNow;
        ld_dlss_dispatch(dlss->finishPipeline, slots, constants, dlss->outputWidth, dlss->outputHeight);
    }
    ld_dlss_barrier(&barriers[0], dlss->output, read, write);
    ld_dlss_barrier(&barriers[1], dlss->encoded, write, rest);
    ld_dlss_barrier(&barriers[2], dlss->linearColour, read, write);
    ld_dlss_barrier(&barriers[3], dlss->motion, read, write);
    ld_dlss_barrier(&barriers[4], dlss->velocity, read, rest);
    ld_dlss_barrier(&barriers[5], depth->snapshot, read, rest);
    ld_dlss_barrier(&barriers[6], scene->tex, read, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ld_dlss_barrier(&barriers[7], dlss->steadyDepth[steadyBefore], read, rest);
    ld_dlss_barrier(&barriers[8], dlss->steadyDepth[steadyNow], write, rest);
    u32 backCount = 9;
    for (u32 index = 0; index < guideCount; index++)
    {
        ld_dlss_barrier(&barriers[backCount++], dlss->guides[index], read, write);
    }
    for (u32 index = 0; index < (guided ? 2u : 0u); index++)
    {
        ld_dlss_barrier(&barriers[backCount++], guidesFrom[index], read, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    g.list->lpVtbl->ResourceBarrier(g.list, backCount, barriers);
    ld_dlss_dump(depth, constants);

    /* This frame is the next one's "before". */
    if (now->picture == g.dlss_picture)
    {
        dlss->logNow ^= 1u;
        dlss->logs[dlss->logNow]->picture = 0;
        dlss->logBeforeValid = 1;
    }
    else
    {
        dlss->logBeforeValid = 0;        /* DLSS has gone on, with nothing remembered of this frame */
    }
    dlss->jitterPhase++;
    dlss->resultTicks = began.QuadPart;
    LARGE_INTEGER ended;
    QueryPerformanceCounter(&ended);
    dlss->statTicks += (u64)(ended.QuadPart - began.QuadPart);
    ld_dlss_log_statistics();
    if (!upscaled && dlss->reconstructs)
    {
        dlss->reconstructRefused = 1;    /* DLSS's own upscaling takes over with the next present */
        snprintf(dlss->reconstructStatus, sizeof(dlss->reconstructStatus), "Stopped: it failed while the game was running");
        return 0;
    }
    if (!upscaled)
    {
        dlss->failed = 1;                /* from the next frame on as without it */
        snprintf(dlss->status, sizeof(dlss->status), "Stopped: it failed while the game was running");
        return 0;
    }
    dlss->resultPicture = g.dlss_picture;
    dlss->resultSurface = source;
    dlss->resultGeneration = scene->last_write_generation;
    return 1;
}

/* ---------------------------------------------------------------------------
 * Ray Reconstruction
 * -----------------------------------------------------------------------*/

/* Puts Ray Reconstruction in DLSS's place, or its own upscaling back. When the
 * first cannot be made the other stays. Waits for the GPU. */
static void ld_dlss_change(int reconstruct)
{
    ld_dlss_state* dlss = &g_ld_dlss;
    const int highRange = ld_float_targets_active();
    ld_flush(LD_FLUSH_PRESENT);
    if (!g.ready)
    {
        return;
    }
    ID3D12PipelineState* pipeline =
        !reconstruct || ld_dlss_make_guides() ? ld_dlss_compute_pipeline(k_ld_dlss_prepare_hlsl, dlss->shadeSource, reconstruct)
                                              : NULL;
    int made = pipeline && rsx_dlss_create(g.list, dlss->mode, g.dlss_w, g.dlss_h, dlss->outputWidth, dlss->outputHeight,
                                           highRange, reconstruct);
    if (made)
    {
        ld_dlss_release(dlss->preparePipeline);
        dlss->preparePipeline = pipeline;
        dlss->reconstructs = reconstruct;
    }
    else
    {
        ld_dlss_release(pipeline);
        if (reconstruct)
        {
            dlss->reconstructRefused = 1;
            snprintf(dlss->reconstructStatus, sizeof(dlss->reconstructStatus),
                     "Not available: it could not be set up for %ux%u", dlss->outputWidth, dlss->outputHeight);
            made = rsx_dlss_create(g.list, dlss->mode, g.dlss_w, g.dlss_h, dlss->outputWidth, dlss->outputHeight, highRange, 0);
        }
    }
    if (!dlss->reconstructs)
    {
        ld_dlss_release_guides();
    }
    if (!made)
    {
        dlss->failed = 1;
        snprintf(dlss->status, sizeof(dlss->status), "Stopped: it could not be set up again");
    }
    dlss->startsOver = 1;
}

/* What is asked for now (rsx_live_draw_set_reconstruction). */
static int ld_dlss_reconstruct_asked(void)
{
    static int forced = -2;
    if (forced == -2)
    {
        const char* text = getenv("LD_RR");         /* 0 or 1, in place of the setting */
        forced = text && *text ? atoi(text) : -1;
    }
    return (forced >= 0 ? forced : (int)InterlockedCompareExchange(&g_ld_requested_reconstruction, 0, 0)) != 0;
}

/* Once a present, before anything is drawn for it: whether it is to be Ray
 * Reconstruction, as the settings ask and the card allows. */
static void ld_dlss_turn(void)
{
    ld_dlss_state* dlss = &g_ld_dlss;
    const int asked = ld_dlss_reconstruct_asked();
    const int running = g.dlss_w && !dlss->failed;
    const int light = ld_rt_on() && ld_rt_level();
    char* status = dlss->reconstructStatus;
    const size_t room = sizeof(dlss->reconstructStatus);
    if (!asked)
    {
        dlss->reconstructRefused = 0;
        snprintf(status, room, "Off");
    }
    else if (!dlss->reconstructRefused && !running)
    {
        snprintf(status, room, dlss->mode == RSX_DLSS_OFF
                                   ? "Needs DLSS: choose Quality or another of its modes, then start the game again"
                                   : "Needs DLSS, which is not running");
    }
    else if (!dlss->reconstructRefused && !light)
    {
        snprintf(status, room, "Needs ray traced light");
    }
    else if (!dlss->reconstructRefused)
    {
        char reason[160] = "";
        dlss->reconstructRefused = !dlss->reconstructs && !rsx_dlss_reconstruct_available(reason, sizeof(reason));
        snprintf(status, room, "%s%s", dlss->reconstructRefused ? "Not available: " : "On", reason);
    }
    const int wanted = asked && running && light && !dlss->reconstructRefused;
    if (running && wanted != dlss->reconstructs)
    {
        ld_dlss_change(wanted);
    }
    static char logged[sizeof(dlss->reconstructStatus)] = "Off";
    if (strcmp(logged, status) != 0)
    {
        snprintf(logged, sizeof(logged), "%s", status);
        fprintf(stderr, "[dlss] Ray Reconstruction: %s\n", logged);
    }
}
