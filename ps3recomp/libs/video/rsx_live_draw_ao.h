/*
 * rsx_live_draw_ao.h -- XeGTAO, Intel's ambient occlusion, for the live D3D12
 * renderer. A part of rsx_live_draw.c, which includes it once and whose static
 * state it uses; Intel's shader itself is in rsx_xegtao_data.h.
 *
 * Ambient occlusion darkens a scene where surfaces meet or stand close
 * together, worked out from its depth buffer. Where in the frame it is applied
 * matters as much as how. Folklore starts every scene with a clear of its
 * buffers and then draws everything that has a depth: the place itself, then
 * grass and leaves, then people and furniture. Only after that come the tint of
 * the shadows and the smoke and glows, which write no depth and lie over
 * everything. So the occlusion goes in between, at the first draw that is flat,
 * writes no depth or reads the scene as a texture (ld_ao_before_draw), or later
 * where that leaves out a good part of the scene (ld_scene_unfinished). That is
 * once a scene, and the next one starts with the next clear of the same depth
 * buffer -- a comic page has several in one frame.
 *
 * Grass and leaves are flat cards that their texture's alpha cuts a shape out
 * of. Taken for solid, they turn into dark boards. So the occlusion is worked
 * out as if they were not there, from a depth of its own without them
 * (LD_AO_DEPTH, see ld_ao_state.cards), and where a card is what one sees, the
 * picture stays as it is.
 *
 * XeGTAO works with distances, so the projection is taken from the vertex
 * constants the scene is drawn with, as most of its draws have it
 * (ld_ao_follow_draw). With DLSS its noise changes every frame and is smoothed
 * out along with everything else; without DLSS it stands still and is blurred
 * once more.
 *
 * The last pass turns the occlusion into what each pixel is multiplied by.
 * Light that bounces between surfaces fills up part of the dark again, more
 * between bright ones: that is GTAO's own formula, with the picture's colour
 * standing in for the surface's. What shines brighter than white (with HDR) is
 * a light rather than lit by one and keeps its brightness; so does what one can
 * see through (a window pane, water).
 *
 * By rays (rsx_live_draw_set_rtao) only its first half is another: rays through
 * the scene's triangles (rsx_rtgi_occlude.hlsl, ld_rt_occlude) take the place of
 * the two passes that look around in the depth. The blur, the haze and the cards
 * that are left alone are the same. They bring the light that bounces along, so
 * there is no formula for it, and what of a pixel is from the sun they leave as
 * it is where the sun's shadows are traced. Where there are no triangles to go
 * through, XeGTAO does it all.
 *
 * Its shaders take a moment to build, and seconds while the game's own for a new
 * place are being built as well, so that happens in the background
 * (ld_ao_build). Until they are ready, scenes go without.
 */
#include "rsx_xegtao_data.h"

static int ld_rt_stands(u32 depthSlot);   /* rsx_live_draw_rt.h */
static void ld_rt_occlude(u32 width, u32 height, u32 squeeze, u32 rays, float beyond, ID3D12Resource* solid, ID3D12Resource* term);
static u32 ld_rt_own_slot(void);
static void ld_rt_own_readable(int readable);
static int ld_rt_noisy_now(u32 depthSlot);

/* Descriptor tables ld_ao_take_step takes. */
#define LD_AO_TABLES 4u
/* In a table: t0-t7, then u0-u7. */
#define LD_AO_UAV_IN_TABLE 8u

enum {
    LD_AO_FETCH,              /* the scene's depth with square pixels */
    LD_AO_ADD,                /* ... put in place of LD_AO_DEPTH where it is nearer than LD_AO_BEFORE */
    LD_AO_PREFILTER,          /* distances, and smaller copies of them */
    LD_AO_MAIN,               /* the occlusion, and where edges are */
    LD_AO_DENOISE,            /* a blur that stops at edges */
    LD_AO_DENOISE_LAST,
    LD_AO_SHADE,              /* what to multiply the scene by */
    LD_AO_OUTLINE,            /* where edges are, when rays do what LD_AO_MAIN does */
    LD_AO_PASSES
};

enum {
    LD_AO_DEPTH,              /* what is solid, as a depth buffer holds it */
    LD_AO_BEFORE,             /* the depth of everything when the last cards had been drawn */
    LD_AO_DISTANCE,           /* LD_AO_DEPTH as distances, five sizes */
    LD_AO_TERM0,              /* the occlusion, from pass to pass */
    LD_AO_TERM1,
    LD_AO_EDGES,
    LD_AO_FACTOR,
    LD_AO_TEXTURES
};
#define LD_AO_MIPS 5u

/* Descriptors of one set of textures, from SRV_AO_BASE + set * LD_AO_SLOTS:
 * the SRVs, the UAVs, and the UAVs of the smaller distances. */
#define LD_AO_UAV_SLOT  LD_AO_TEXTURES
#define LD_AO_MIP_SLOT  (2u * LD_AO_TEXTURES - 1u)   /* + mip, from 1 */

/* Root constants: XeGTAO's own, then ours. */
typedef struct {
    s32 size[2];
    float pixelSize[2];
    float depthUnpack[2];
    float tanHalfFov[2];
    float ndcToViewMul[2];
    float ndcToViewAdd[2];
    float ndcToViewMulPixel[2];
    float radius;
    float falloffRange;
    float radiusMultiplier;
    float padding;
    float finalPower;
    float denoiseBlurBeta;
    float sampleDistributionPower;
    float thinOccluderCompensation;
    float depthMipSamplingOffset;
    s32 noiseIndex;
    float fadeFrom;
    float fadeTo;
    u32 squeeze;
    float most;
} ld_ao_constants;

typedef struct {
    u32 width, height;        /* 0: not made */
    u32 usedAt;               /* ld_ao_state.steps when it was last used */
    ID3D12Resource* textures[LD_AO_TEXTURES];   /* at rest readable by compute shaders, LD_AO_FACTOR by pixel ones */
} ld_ao_images;

/* ld_ao_state.stage */
enum {
    LD_AO_IDLE,               /* not wanted so far */
    LD_AO_BUILDING,
    LD_AO_READY,
    LD_AO_FAILED              /* it could not be set up: not tried again */
};

/* ld_ao_state.kind */
enum {
    LD_AO_OVERLAY,            /* nothing that has a depth of its own */
    LD_AO_SOLID,
    LD_AO_CARD
};

/* ld_ao_state.cards */
enum {
    LD_AO_NO_CARDS,           /* none drawn yet */
    LD_AO_IN_CARDS,           /* LD_AO_DEPTH holds the scene without them */
    LD_AO_AFTER_CARDS         /* ... without what came after them, too, which is what is nearer than LD_AO_BEFORE */
};

/* ld_ao_state.outcome */
enum {
    LD_AO_PENDING,
    LD_AO_APPLIED,
    LD_AO_LEFT_OUT            /* it did not work out for this scene */
};

/* What is to be done before a draw is made. */
enum {
    LD_AO_NOTHING,
    LD_AO_CARDS_BEGIN,
    LD_AO_CARDS_END,
    LD_AO_APPLY
};
/* A scene that changes between cards and the rest more often than this is
 * taken as it then comes: every change costs a copy of the depth buffer. */
#define LD_AO_MOST_CHANGES 8u

typedef struct {
    volatile LONG stage;
    ID3D12RootSignature* signature;
    ID3D12PipelineState* passes[LD_AO_PASSES];
    ID3D12PipelineState* apply[3];    /* into an 8-bit scene, into a float one, into an 8-bit one by rays */
    /* With DLSS a scene buffer has two sizes (surface_t.raised). */
    ld_ao_images images[2];
    /* The scene being drawn. */
    u32 frame;                /* g_ld_frames it belongs to */
    u32 depthSlot;            /* its depth buffer, in g.zdepths, + 1; 0: nothing drawn yet */
    u32 surface;              /* where its colour goes, in g.surfaces, + 1 */
    u32 cards;
    u32 changes;              /* ... of that */
    u32 kind;                 /* what the draw being made is */
    u32 outcome;
    float projection[4];      /* ld_ao_projection: what most draws so far agree on ... */
    u32 votes;                /* ... and by how many */
    u32 steps;                /* counts the ones taken */
    u32 lateDraws;            /* for the [ao] log lines */
} ld_ao_state;

static ld_ao_state g_ld_ao;

/* ---------------------------------------------------------------------------
 * Shaders
 * -----------------------------------------------------------------------*/
static const char k_ld_ao_settings_hlsl[] =
    "#define VA_SATURATE saturate\n"
    "#define XE_GTAO_USE_HALF_FLOAT_PRECISION 0\n"
    "#define XE_GTAO_FP32_DEPTHS\n"
    "#define XE_GTAO_GENERATE_NORMALS_INPLACE\n";

/* After Intel's text. The noise is the one of their sample (a Hilbert curve
 * over the R2 sequence), the bounce from the paper it is all based on
 * (Jimenez et al., "Practical Realtime Strategies for Accurate Indirect
 * Occlusion", 2016). */
static const char k_ld_ao_passes_hlsl[] =
    "SamplerState pointClamp : register(s0);\n"
    "cbuffer AoConstants : register(b0)\n"
    "{\n"
    "    GTAOConstants gtao;\n"
    "    float2 fadeDistances;    /* the occlusion goes out between these two */\n"
    "    uint squeeze;            /* the scene's texels across for each pixel here */\n"
    "    float most;              /* what 1 in the factor stands for. More than 1: the term is light found by rays, */\n"
    "                             /* from none to twice as much as without anything close by */\n"
    "};\n"
    "Texture2D<float4> sceneDepth : register(t0);\n"
    "Texture2D<float4> sceneColour : register(t1);\n"
    "Texture2D<float> solidDepth : register(t2);         /* LD_AO_ADD: LD_AO_BEFORE */\n"
    "Texture2D<lpfloat> distances : register(t3);\n"
    "Texture2D<uint> term : register(t4);\n"
    "Texture2D<lpfloat> edges : register(t5);\n"
    "Texture2D<float4> own : register(t7);               /* y: how much of a pixel's colour is not from the sun */\n"
    "RWTexture2D<lpfloat> distanceOut0 : register(u0);   /* LD_AO_FETCH, LD_AO_ADD: a depth */\n"
    "RWTexture2D<lpfloat> distanceOut1 : register(u1);\n"
    "RWTexture2D<lpfloat> distanceOut2 : register(u2);\n"
    "RWTexture2D<lpfloat> distanceOut3 : register(u3);\n"
    "RWTexture2D<lpfloat> distanceOut4 : register(u4);\n"
    "RWTexture2D<uint> termOut : register(u5);\n"
    "RWTexture2D<unorm float> edgesOut : register(u6);\n"
    "RWTexture2D<unorm float4> factorOut : register(u7);\n"
    "[numthreads(8, 8, 1)]\n"
    "void main(uint2 id : SV_DispatchThreadID, uint2 place : SV_GroupThreadID)\n"
    "{\n"
    "#if LD_AO_PASS == 0\n"
    "    if (all(id < (uint2)gtao.ViewportSize))\n"
    "    {\n"
    "        distanceOut0[id] = sceneDepth[uint2(id.x * squeeze, id.y)].x;\n"
    "    }\n"
    "#elif LD_AO_PASS == 1\n"
    "    const float now = sceneDepth[uint2(id.x * squeeze, id.y)].x;\n"
    "    if (now < solidDepth[id])\n"
    "    {\n"
    "        distanceOut0[id] = now;\n"
    "    }\n"
    "#elif LD_AO_PASS == 2\n"
    "    XeGTAO_PrefilterDepths16x16(id, place, gtao, solidDepth, pointClamp, distanceOut0, distanceOut1, distanceOut2,\n"
    "                                distanceOut3, distanceOut4);\n"
    "#elif LD_AO_PASS == 3\n"
    "    const uint index = HilbertIndex(id.x, id.y) + 288u * (uint)gtao.NoiseIndex;\n"
    "    const float2 noise = frac(0.5 + index * float2(0.75487766624669276005, 0.5698402909980532659114));\n"
    "    XeGTAO_MainPass(id, LD_AO_SLICES, LD_AO_STEPS, noise, 0.0.xxx, gtao, distances, pointClamp, termOut, edgesOut);\n"
    "#elif LD_AO_PASS == 4 || LD_AO_PASS == 5\n"
    "    XeGTAO_Denoise(id * uint2(2, 1), gtao, term, edges, pointClamp, termOut, LD_AO_PASS == 5);\n"
    "#elif LD_AO_PASS == 7\n"
    "    const int2 here = (int2)id;\n"
    "    const int2 last = (int2)gtao.ViewportSize - 1;\n"
    "    const float middle = XeGTAO_ScreenSpaceToViewSpaceDepth(solidDepth[min(here, last)], gtao);\n"
    "    const float left = XeGTAO_ScreenSpaceToViewSpaceDepth(solidDepth[clamp(here - int2(1, 0), 0, last)], gtao);\n"
    "    const float right = XeGTAO_ScreenSpaceToViewSpaceDepth(solidDepth[clamp(here + int2(1, 0), 0, last)], gtao);\n"
    "    const float top = XeGTAO_ScreenSpaceToViewSpaceDepth(solidDepth[clamp(here - int2(0, 1), 0, last)], gtao);\n"
    "    const float bottom = XeGTAO_ScreenSpaceToViewSpaceDepth(solidDepth[clamp(here + int2(0, 1), 0, last)], gtao);\n"
    "    edgesOut[id] = XeGTAO_PackEdges(XeGTAO_CalculateEdges(middle, left, right, top, bottom));\n"
    "#else\n"
    "    if (any(id >= (uint2)gtao.ViewportSize))\n"
    "    {\n"
    "        return;\n"
    "    }\n"
    "    const uint2 texel = uint2(id.x * squeeze, id.y);\n"
    "    if (sceneDepth[texel].x < solidDepth[id])\n"
    "    {\n"
    "        factorOut[id] = 1.0 / most;                     /* a card in front of it */\n"
    "        return;\n"
    "    }\n"
    "    /* The game's surfaces hold display-encoded colour, above 1 with HDR.\n"
    "     * Blending leaves 1 - a * (1 - a) in their alpha, 1 where nothing can\n"
    "     * be seen through. */\n"
    "    float4 colour = sceneColour[texel];\n"
    "    if (squeeze > 1u)\n"
    "    {\n"
    "        colour = 0.5 * (colour + sceneColour[texel + uint2(1, 0)]);\n"
    "    }\n"
    "    const float away = XeGTAO_ScreenSpaceToViewSpaceDepth(solidDepth[id], gtao);\n"
    "    const float strength = saturate((fadeDistances.y - away) / (fadeDistances.y - fadeDistances.x)) *\n"
    "                           saturate(10.0 * colour.a - 8.0);\n"
    "    const float shines = saturate(2.0 * (max(colour.r, max(colour.g, colour.b)) - 1.0));\n"
    "    if (most > 1.0)\n"
    "    {\n"
    "        /* The game adds its lights up as a display shows them, so the part is one of that. */\n"
    "        const float light = lerp(1.0, (float)term[id] / 126.0, strength);\n"
    "        uint2 known;                                    /* one white texel without traced light */\n"
    "        own.GetDimensions(known.x, known.y);\n"
    "        float change = saturate(own[min(texel, known - 1u)].y) * (pow(light, 1.0 / 2.2) - 1.0);\n"
    "        change *= change > 0.0 ? 0.5 : 1.0;             /* a lamp's part gets none of what walls send */\n"
    "        factorOut[id] = float4(saturate((1.0 + (1.0 - shines) * change) / most).xxx, 1.0);\n"
    "        return;\n"
    "    }\n"
    "    const float visible = lerp(1.0, saturate((float)term[id] / 255.0), strength);\n"
    "    const float3 surface = pow(saturate(colour.rgb), 2.2);\n"
    "    const float3 cubic = 2.0404 * surface - 0.3324;\n"
    "    const float3 square = -4.7951 * surface + 0.6417;\n"
    "    const float3 plain = 2.7552 * surface + 0.6903;\n"
    "    const float3 bounced = max(visible, ((visible * cubic + square) * visible + plain) * visible);\n"
    "    factorOut[id] = float4(pow(saturate(lerp(bounced, 1.0, shines)), 1.0 / 2.2), 1.0);\n"
    "#endif\n"
    "}\n";

static const char k_ld_ao_apply_vs_hlsl[] =
    "float4 main(uint vertex : SV_VertexID) : SV_Position\n"
    "{\n"
    "    return float4((float)((vertex << 1) & 2u) * 2.0 - 1.0, 1.0 - (float)(vertex & 2u) * 2.0, 0.0, 1.0);\n"
    "}\n";

static const char k_ld_ao_apply_ps_hlsl[] =
    "Texture2D<float4> factor : register(t6);\n"
    "cbuffer AoConstants : register(b0)\n"
    "{\n"
    "    uint2 size;              /* of the factor: the first of GTAOConstants */\n"
    "    float2 pixelSize;\n"
    "    float4 gtao[5];\n"
    "    float2 fadeDistances;\n"
    "    uint squeeze;\n"
    "    float most;\n"
    "};\n"
    "float4 main(float4 position : SV_Position) : SV_Target\n"
    "{\n"
    "    /* A scene twice as wide as the screen can have an odd column left over. */\n"
    "    return most * factor[uint2(min((uint)position.x / squeeze, size.x - 1u), (uint)position.y)];\n"
    "}\n";

/* ---------------------------------------------------------------------------
 * Set-up
 * -----------------------------------------------------------------------*/

/* A number from the environment, for trying things out. */
static float ld_ao_option(const char* name, float otherwise)
{
    const char* text = getenv(name);
    return text && *text ? (float)atof(text) : otherwise;
}

static ID3D12PipelineState* ld_ao_compute_pipeline(u32 pass)
{
    /* Directions around a pixel, and steps along each: XeGTAO's low, medium,
     * high (its default) and ultra. */
    static const u32 qualities[4][2] = {{1, 2}, {2, 2}, {3, 3}, {9, 3}};
    const u32 quality = (u32)ld_ao_option("LD_AO_QUALITY", 2.0f) & 3u;
    char options[96];
    snprintf(options, sizeof(options), "#define LD_AO_PASS %u\n#define LD_AO_SLICES %u\n#define LD_AO_STEPS %u\n", pass,
             qualities[quality][0], qualities[quality][1]);
    const size_t length = strlen(options) + sizeof(k_ld_ao_settings_hlsl) + sizeof(k_xegtao_hlsl) +
                          sizeof(k_ld_ao_passes_hlsl);
    char* source = (char*)malloc(length);
    if (!source)
    {
        return NULL;
    }
    snprintf(source, length, "%s%s%s%s", options, k_ld_ao_settings_hlsl, k_xegtao_hlsl, k_ld_ao_passes_hlsl);
    ID3DBlob* shader = ld_dlss_compile(source, "main", "cs_5_0", 'C');
    free(source);
    if (!shader)
    {
        return NULL;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC description;
    memset(&description, 0, sizeof(description));
    description.pRootSignature = g_ld_ao.signature;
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

/* The draw that multiplies the scene by LD_AO_FACTOR. `twice`: by twice of what
 * the shader gives, because an 8-bit scene takes no more than 1 from it.
 * LD_AO_VIEW=1 shows the factor itself instead, darkened so that the game's
 * bloom leaves it alone. */
static ID3D12PipelineState* ld_ao_apply_pipeline(DXGI_FORMAT format, int twice)
{
    ID3DBlob* vertexShader = ld_dlss_compile(k_ld_ao_apply_vs_hlsl, "main", "vs_5_0", 'V');
    ID3DBlob* pixelShader = ld_dlss_compile(k_ld_ao_apply_ps_hlsl, "main", "ps_5_0", 'P');
    ID3D12PipelineState* pipeline = NULL;
    if (vertexShader && pixelShader)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC description;
        memset(&description, 0, sizeof(description));
        description.pRootSignature = g_ld_ao.signature;
        description.VS.pShaderBytecode = vertexShader->lpVtbl->GetBufferPointer(vertexShader);
        description.VS.BytecodeLength = vertexShader->lpVtbl->GetBufferSize(vertexShader);
        description.PS.pShaderBytecode = pixelShader->lpVtbl->GetBufferPointer(pixelShader);
        description.PS.BytecodeLength = pixelShader->lpVtbl->GetBufferSize(pixelShader);
        D3D12_RENDER_TARGET_BLEND_DESC* blend = &description.BlendState.RenderTarget[0];
        const int view = ld_ao_option("LD_AO_VIEW", 0.0f) != 0.0f;
        blend->BlendEnable = TRUE;
        blend->SrcBlend = view ? D3D12_BLEND_BLEND_FACTOR : twice ? D3D12_BLEND_DEST_COLOR : D3D12_BLEND_ZERO;
        blend->DestBlend = view ? D3D12_BLEND_ZERO : D3D12_BLEND_SRC_COLOR;
        blend->BlendOp = D3D12_BLEND_OP_ADD;
        blend->SrcBlendAlpha = D3D12_BLEND_ZERO;
        blend->DestBlendAlpha = D3D12_BLEND_ONE;
        blend->BlendOpAlpha = D3D12_BLEND_OP_ADD;
        blend->RenderTargetWriteMask =
            D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
        description.SampleMask = 0xFFFFFFFFu;
        description.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        description.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        description.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        description.NumRenderTargets = 1;
        description.RTVFormats[0] = format;
        description.SampleDesc.Count = 1;
        if (FAILED(g.dev->lpVtbl->CreateGraphicsPipelineState(g.dev, &description, &IID_ID3D12PipelineState,
                                                              (void**)&pipeline)))
        {
            pipeline = NULL;
        }
    }
    ld_dlss_release(vertexShader);
    ld_dlss_release(pixelShader);
    return pipeline;
}

static int ld_ao_make_pipelines(void)
{
    ld_ao_state* ao = &g_ld_ao;
    D3D12_DESCRIPTOR_RANGE ranges[2];
    memset(ranges, 0, sizeof(ranges));
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = LD_AO_UAV_IN_TABLE;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = SRV_TABLE_SIZE - LD_AO_UAV_IN_TABLE;
    ranges[1].OffsetInDescriptorsFromTableStart = LD_AO_UAV_IN_TABLE;
    D3D12_ROOT_PARAMETER parameters[2];
    memset(parameters, 0, sizeof(parameters));
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants.Num32BitValues = sizeof(ld_ao_constants) / 4u;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[1].DescriptorTable.NumDescriptorRanges = 2;
    parameters[1].DescriptorTable.pDescriptorRanges = ranges;
    D3D12_STATIC_SAMPLER_DESC sampler;
    memset(&sampler, 0, sizeof(sampler));
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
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
    ao->signature = ld_dlss_root_signature(&description);
    if (!ao->signature)
    {
        return 0;
    }
    for (u32 pass = 0; pass < LD_AO_PASSES; pass++)
    {
        ao->passes[pass] = ld_ao_compute_pipeline(pass);
        if (!ao->passes[pass])
        {
            return 0;
        }
    }
    ao->apply[0] = ld_ao_apply_pipeline(DXGI_FORMAT_R8G8B8A8_UNORM, 0);
    ao->apply[1] = ld_ao_apply_pipeline(DXGI_FORMAT_R16G16B16A16_FLOAT, 0);
    ao->apply[2] = ld_ao_apply_pipeline(DXGI_FORMAT_R8G8B8A8_UNORM, 1);
    return ao->apply[0] && ao->apply[1] && ao->apply[2];
}

/* Counted with the game's own pipelines while it runs (ld_pso_jobs_wait). */
static VOID CALLBACK ld_ao_build(PTP_CALLBACK_INSTANCE instance, PVOID context)
{
    (void)instance;
    (void)context;
    LARGE_INTEGER began;
    LARGE_INTEGER ended;
    LARGE_INTEGER frequency;
    QueryPerformanceCounter(&began);
    const int made = ld_ao_make_pipelines();
    QueryPerformanceCounter(&ended);
    QueryPerformanceFrequency(&frequency);
    fprintf(stderr, "[ao] XeGTAO: %s after %.0f ms\n", made ? "shaders ready" : "off, its shaders could not be built",
            1000.0 * (double)(ended.QuadPart - began.QuadPart) / (double)frequency.QuadPart);
    InterlockedExchange(&g_ld_ao.stage, made ? LD_AO_READY : LD_AO_FAILED);
    InterlockedDecrement(&g_ld_pso_jobs_pending);
    InterlockedIncrement(&g_ld_pso_jobs_done);
}

/* The textures for a scene this large: made when there are none yet, in place
 * of the ones not used for longest. NULL when the card has no room. */
static ld_ao_images* ld_ao_images_for(u32 width, u32 height)
{
    static const DXGI_FORMAT formats[LD_AO_TEXTURES] = {
        DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R8_UINT,
        DXGI_FORMAT_R8_UINT,   DXGI_FORMAT_R8_UNORM,  DXGI_FORMAT_R10G10B10A2_UNORM,
    };
    ld_ao_state* ao = &g_ld_ao;
    for (u32 set = 0; set < 2; set++)
    {
        if (ao->images[set].width == width && ao->images[set].height == height)
        {
            return &ao->images[set];
        }
    }
    const u32 set = ao->images[0].width && (!ao->images[1].width || ao->images[1].usedAt < ao->images[0].usedAt) ? 1u : 0u;
    ld_ao_images* images = &ao->images[set];
    const u32 slots = SRV_AO_BASE + set * LD_AO_SLOTS;
    images->width = 0;
    images->height = 0;
    for (u32 index = 0; index < LD_AO_TEXTURES; index++)
    {
        if (images->textures[index])
        {
            retire_texture(images->textures[index]);
        }
        const u32 mips = index == LD_AO_DISTANCE ? LD_AO_MIPS : 1u;
        images->textures[index] = ld_dlss_texture_mips(
            width, height, mips, formats[index], D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            index == LD_AO_FACTOR ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
                                  : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            L"ambient occlusion");
        if (!images->textures[index])
        {
            return NULL;
        }
        srv_write(slots + index, images->textures[index]);
        for (u32 mip = 0; mip < mips; mip++)
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC view;
            memset(&view, 0, sizeof(view));
            view.Format = formats[index];
            view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            view.Texture2D.MipSlice = mip;
            g.dev->lpVtbl->CreateUnorderedAccessView(g.dev, images->textures[index], NULL, &view,
                                                     srv_cpu(slots + (mip ? LD_AO_MIP_SLOT + mip : LD_AO_UAV_SLOT + index)));
        }
    }
    images->width = width;
    images->height = height;
    return images;
}

/* At shutdown: the GPU is idle. */
static void ld_ao_stop(void)
{
    ld_ao_state* ao = &g_ld_ao;
    ld_dlss_release(ao->signature);
    for (u32 pass = 0; pass < LD_AO_PASSES; pass++)
    {
        ld_dlss_release(ao->passes[pass]);
    }
    ld_dlss_release(ao->apply[0]);
    ld_dlss_release(ao->apply[1]);
    ld_dlss_release(ao->apply[2]);
    for (u32 set = 0; set < 2; set++)
    {
        for (u32 index = 0; index < LD_AO_TEXTURES; index++)
        {
            ld_dlss_release(ao->images[set].textures[index]);
        }
    }
    memset(ao, 0, sizeof(*ao));
}

/* ---------------------------------------------------------------------------
 * While the scene is drawn
 * -----------------------------------------------------------------------*/

static void ld_ao_new_scene(u32 depthSlot)
{
    ld_ao_state* ao = &g_ld_ao;
    ao->frame = g_ld_frames;
    ao->depthSlot = depthSlot;
    ao->surface = 0;
    ao->cards = LD_AO_NO_CARDS;
    ao->changes = 0;
    ao->outcome = LD_AO_PENDING;
    ao->votes = 0;
}

/* How far the occlusion reaches, in the game's units; 0 when it is off or not
 * ready yet. */
static float ld_ao_radius(void)
{
    static int forced = -1;
    if (forced < 0)
    {
        forced = (int)ld_ao_option("LD_AO", 2.0f);    /* 0 and 1 in place of the setting */
    }
    const float radius = ld_c2f((u32)InterlockedCompareExchange(&g_ld_ao_radius, 0, 0));
    if (!forced || (forced != 1 && radius <= 0.0f))
    {
        return 0.0f;
    }
    if (InterlockedCompareExchange(&g_ld_ao.stage, LD_AO_BUILDING, LD_AO_IDLE) == LD_AO_IDLE)
    {
        InterlockedIncrement(&g_ld_pso_jobs_pending);
        if (!TrySubmitThreadpoolCallback(ld_ao_build, NULL, NULL))
        {
            ld_ao_build(NULL, NULL);     /* no pool: here after all */
        }
    }
    if (InterlockedCompareExchange(&g_ld_ao.stage, 0, 0) != LD_AO_READY)
    {
        return 0.0f;
    }
    static float chosen = -1.0f;
    if (chosen < 0.0f)
    {
        chosen = ld_ao_option("LD_AO_RADIUS", 0.0f);
    }
    return chosen > 0.0f ? chosen : (radius > 0.0f ? radius : 10.0f);
}

/* What the draw about to be made is to the occlusion. The cards are what the
 * game cuts out with alpha to coverage (as in decode_render_state): grass,
 * leaves and fences. An alpha test or blending says nothing: people and
 * furniture have them too, and so has everything on a comic page. */
static u32 ld_ao_draw_kind(void)
{
    if (!(rsx_dsp_reg(&g.rsx, M_DEPTH_TEST_ENABLE) & 1u) || !(rsx_dsp_reg(&g.rsx, M_DEPTH_WRITE) & 1u) ||
        ld_dlss_flat_program())
    {
        return LD_AO_OVERLAY;
    }
    return (rsx_dsp_reg(&g.rsx, M_ANTI_ALIASING_CONTROL) & 0x11u) == 0x11u ? LD_AO_CARD : LD_AO_SOLID;
}

/* Whether more that is solid is to come in a scene. As a rule the place is drawn
 * first, then people, then their shadows, and glows last; but in some halls of
 * the Endless Corridor people come first, then a glow, and then the place, and
 * in Warcadia flames come before the people. The scene of the frame before
 * tells. Nothing is waited for beyond the game's own shadows: they go over a
 * complete place, and what comes after them, such as fur, can be a lot. */
typedef struct {
    u32 solids;                       /* solid draws */
    u32 first;                        /* ... before the first that is not; 0: there was none yet */
    u32 shadows;                      /* the game's own shadows have begun */
    u32 late;                         /* a good part of the solid draws came after `first` */
    u32 mirrorAt;                     /* solid draws before the first thing that mirrors was laid over it, + 1; 0: none */
    u32 shadowsAt;                    /* ... before the game's shadows, + 1 */
} ld_scene_parts;

typedef struct {
    u32 frame;                        /* g_ld_frames */
    u32 index;                        /* which scene of that frame */
    u32 surface;                      /* where it goes, in g.surfaces, + 1; 0: nothing solid yet */
    u32 depthSlot;
    ld_scene_parts scene;             /* so far */
    ld_scene_parts now[4];            /* this frame's scenes */
    ld_scene_parts before[4];         /* ... and the last frame's */
    int reflects;                     /* the draw about to be made mirrors, over the scene */
} ld_scene_order;

static ld_scene_order g_ld_scene_order;

/* Whether `solids` draws are too few of `all`. Where a good part came late in
 * the last frame, more is asked for: creatures that come into the picture or
 * leave it would switch the light and the occlusion on and off otherwise. */
static int ld_scene_lacks(u32 solids, u32 all, u32 late)
{
    return late ? solids * 8u < all * 7u : solids * 3u < all * 2u;
}

static void ld_scene_ends(void)
{
    ld_scene_order* order = &g_ld_scene_order;
    ld_scene_parts* scene = &order->scene;
    if (scene->solids)
    {
        if (order->index < 4u)
        {
            scene->late = scene->first && ld_scene_lacks(scene->first, scene->solids, order->before[order->index].late);
            order->now[order->index] = *scene;
        }
        order->index++;
    }
    memset(scene, 0, sizeof(*scene));
    order->surface = 0;
}

/* Before every draw. */
static void ld_scene_follow(u32 target, u32 depthSlot)
{
    ld_scene_order* order = &g_ld_scene_order;
    order->reflects = 0;
    if (!ld_rt_on() && ld_ao_radius() <= 0.0f)
    {
        return;
    }
    if (order->frame != g_ld_frames)
    {
        ld_scene_ends();
        memcpy(order->before, order->now, sizeof(order->before));
        memset(order->now, 0, sizeof(order->now));
        if (order->frame + 1u != g_ld_frames)
        {
            memset(order->before, 0, sizeof(order->before));
        }
        order->frame = g_ld_frames;
        order->index = 0;
    }
    if (order->surface && (rsx_dsp_reg(&g.rsx, M_STENCIL_TEST_ENABLE) & 1u) && !(rsx_dsp_reg(&g.rsx, M_DEPTH_WRITE) & 1u) &&
        (!rsx_dsp_reg(&g.rsx, M_COLOR_MASK) || !(rsx_dsp_reg(&g.rsx, M_DEPTH_TEST_ENABLE) & 1u)))
    {
        order->scene.shadows = 1;        /* the volumes, or what darkens the picture where they are */
        order->scene.shadowsAt = order->scene.shadowsAt ? order->scene.shadowsAt : order->scene.solids + 1u;
    }
    if (!rsx_dsp_reg(&g.rsx, M_COLOR_MASK) || !ld_surface_is_scene(g.surfaces[target].w, g.surfaces[target].h))
    {
        return;
    }
    if (!depthSlot || ld_ao_draw_kind() == LD_AO_OVERLAY)
    {
        if (!order->scene.first && order->surface == target + 1u)
        {
            order->scene.first = order->scene.solids;
        }
        order->reflects = order->surface == target + 1u && g.psos[g_ld_current_pso.entry].reflects;
        if (order->reflects && !order->scene.mirrorAt)
        {
            order->scene.mirrorAt = order->scene.solids + 1u;
        }
        return;
    }
    if (!order->surface)
    {
        order->surface = target + 1u;
        order->depthSlot = depthSlot;
    }
    order->scene.solids += order->surface == target + 1u;
}

/* A clear of the depth buffer at this guest address: the scene in it ends. */
static void ld_scene_follow_clear(u32 location, u32 offset)
{
    const u32 depthSlot = g_ld_scene_order.surface ? g_ld_scene_order.depthSlot : 0u;
    if (depthSlot && (g.zdepths[depthSlot - 1u].location & ~LD_ZETA_FULL) == location &&
        g.zdepths[depthSlot - 1u].offset == offset)
    {
        ld_scene_ends();
    }
}

/* Whether the scene being drawn lacks a good part of what it had in the last
 * frame. The rays need all of it, people too: they cast shadows and stand on
 * the ground. */
static int ld_scene_unfinished(void)
{
    const ld_scene_order* order = &g_ld_scene_order;
    if (order->index >= 4u || order->scene.shadows)
    {
        return 0;
    }
    const ld_scene_parts* before = &order->before[order->index];
    /* Water that mirrors does not wait for the game's shadows if nothing solid came between them in the last
     * frame: rays need the scene's structure, and what is drawn over the water next has to lie over its reflection. */
    if (order->reflects && before->mirrorAt && before->mirrorAt == before->shadowsAt)
    {
        return 0;
    }
    return (before->shadows && ld_rt_on() && ld_rt_captures()) ||
           ld_scene_lacks(order->scene.solids, before->solids, before->late);
}

/* Before a draw into surface `target`, with depth buffer `depthSlot`, that
 * reads `sources`: what ld_ao_take_step has to do first. Draws without colour
 * (the depth before it, the shadow volumes) do not count. */
static u32 ld_ao_before_draw(u32 target, u32 depthSlot, const u32* sources, u32 sourceCount)
{
    ld_ao_state* ao = &g_ld_ao;
    ao->kind = LD_AO_OVERLAY;
    if (!rsx_dsp_reg(&g.rsx, M_COLOR_MASK))
    {
        return LD_AO_NOTHING;
    }
    const int pending = ao->surface && ao->outcome == LD_AO_PENDING;
    for (u32 sourceIndex = 0; sourceIndex < sourceCount && pending; sourceIndex++)
    {
        if (sources[sourceIndex] == ao->surface - 1u)
        {
            return ld_ao_radius() > 0.0f ? LD_AO_APPLY : LD_AO_NOTHING;
        }
    }
    surface_t* surface = &g.surfaces[target];
    if (!ld_surface_is_scene(surface->w, surface->h))
    {
        return LD_AO_NOTHING;
    }
    const u32 kind = depthSlot ? ld_ao_draw_kind() : LD_AO_OVERLAY;
    if (kind == LD_AO_OVERLAY)
    {
        return pending && ao->surface == target + 1u && ld_ao_radius() > 0.0f && !ld_scene_unfinished() ? LD_AO_APPLY
                                                                                                       : LD_AO_NOTHING;
    }
    /* A new scene has no occlusion yet, whatever the buffer held before: the
     * game clears only the depth in between. */
    if (ld_ao_radius() <= 0.0f)
    {
        surface->occluded = 0;
        return LD_AO_NOTHING;
    }
    ao->kind = kind;
    if (ao->depthSlot != depthSlot || ao->frame != g_ld_frames)
    {
        ld_ao_new_scene(depthSlot);
        surface->occluded = 0;
    }
    if (ao->outcome != LD_AO_PENDING)
    {
        if (ao->outcome == LD_AO_APPLIED && ao->surface == target + 1u && ao->lateDraws++ < 8u)
        {
            fprintf(stderr, "[ao] frame %u: something %s is drawn into 0x%X after the occlusion\n", g_ld_frames,
                    kind == LD_AO_CARD ? "cut out" : "solid", surface->offset);
        }
        return LD_AO_NOTHING;
    }
    ao->surface = target + 1u;
    if ((kind == LD_AO_CARD) == (ao->cards == LD_AO_IN_CARDS) || ao->changes >= LD_AO_MOST_CHANGES)
    {
        return LD_AO_NOTHING;
    }
    return kind == LD_AO_CARD ? LD_AO_CARDS_BEGIN : LD_AO_CARDS_END;
}

/* From the rows a vertex is multiplied by last, with the draw's viewport
 * transform: the tangents of half the field of view across and down, and the
 * two numbers that give the depth buffer's value at a distance as
 * result[2] + result[3] / distance. Holds for objects that are turned, moved
 * and scaled as well. 0 when the draw does not say. */
static int ld_ao_projection(const float transform[8], float result[4])
{
    const rsx_vp_position_analysis* analysis = ld_vp_position_get();
    if (!analysis || analysis->matrix < 0 || analysis->matrix + 4 > RSX_DSP_NUM_CONSTANTS)
    {
        return 0;
    }
    float rows[4][4];
    memcpy(rows, g.rsx.constants[analysis->matrix], sizeof(rows));
    const float* away = rows[3];
    const float square = away[0] * away[0] + away[1] * away[1] + away[2] * away[2];
    if (!(square > 1.0e-12f))
    {
        return 0;
    }
    float along[3];
    float across[3];
    for (u32 row = 0; row < 3; row++)
    {
        for (u32 column = 0; column < 4; column++)
        {
            rows[row][column] = rows[row][column] * transform[row] + away[column] * transform[4u + row];
        }
        along[row] = (rows[row][0] * away[0] + rows[row][1] * away[1] + rows[row][2] * away[2]) / square;
        across[row] = 0.0f;
        for (u32 column = 0; column < 3; column++)
        {
            const float part = rows[row][column] - along[row] * away[column];
            across[row] += part * part;
        }
    }
    if (!(across[0] > 0.0f) || !(across[1] > 0.0f))
    {
        return 0;
    }
    result[0] = sqrtf(square / across[0]);
    result[1] = sqrtf(square / across[1]);
    result[2] = along[2];
    result[3] = rows[2][3] - along[2] * away[3];
    return result[0] > 0.01f && result[0] < 20.0f && result[1] > 0.01f && result[1] < 20.0f && result[2] > 0.0f &&
           result[3] < 0.0f;
}

/* After ld_ao_before_draw and the step it asked for, once the draw's state is
 * known: `transform` is its viewport transform, without DLSS's jitter. */
static void ld_ao_follow_draw(u32 target, const float transform[8], const u32* sources, u32 sourceCount)
{
    ld_ao_state* ao = &g_ld_ao;
    surface_t* surface = &g.surfaces[target];
    if (!ld_surface_is_scene(surface->w, surface->h))
    {
        return;
    }
    /* A scene that is copied on stays occluded. */
    int copies = 0;
    u32 occluded = 0;
    for (u32 sourceIndex = 0; sourceIndex < sourceCount; sourceIndex++)
    {
        const surface_t* source = &g.surfaces[sources[sourceIndex]];
        if (ld_surface_is_scene(source->w, source->h))
        {
            copies = 1;
            occluded |= source->occluded;
        }
    }
    if (copies)
    {
        surface->occluded = occluded | ((rsx_dsp_reg(&g.rsx, M_BLEND_ENABLE) & 1u) ? surface->occluded : 0u);
    }
    float projection[4];
    if (ao->kind == LD_AO_OVERLAY || ao->outcome != LD_AO_PENDING || !ld_ao_projection(transform, projection))
    {
        return;
    }
    /* The one more than half of the draws have, if there is one. */
    int same = ao->votes != 0u;
    for (u32 index = 0; index < 4; index++)
    {
        same = same && fabsf(projection[index] - ao->projection[index]) <= 0.001f * fabsf(projection[index]);
    }
    if (same)
    {
        ao->votes++;
    }
    else if (ao->votes)
    {
        ao->votes--;
    }
    else
    {
        memcpy(ao->projection, projection, sizeof(projection));
        ao->votes = 1u;
    }
}

/* A clear of the depth buffer at this guest address: another scene begins. */
static void ld_ao_follow_clear(u32 location, u32 offset)
{
    const u32 depthSlot = g_ld_ao.depthSlot;
    if (depthSlot && (g.zdepths[depthSlot - 1u].location & ~LD_ZETA_FULL) == location &&
        g.zdepths[depthSlot - 1u].offset == offset)
    {
        ld_ao_new_scene(0);
    }
}

/* What a replacement of the title's resolve is told: whether the scene it
 * reads has this occlusion already (LD_SCENE_OCCLUDED), so that it adds none
 * of its own. */
static void ld_ao_scene_options(u32 pixelConstants, const u32* sources, u32 sourceCount)
{
    if (!g.psos[g_ld_current_pso.entry].scene_reader || !g.ps_cb_mapped || !ld_fp_constants_buffered())
    {
        return;
    }
    float occluded = 0.0f;
    for (u32 sourceIndex = 0; sourceIndex < sourceCount; sourceIndex++)
    {
        occluded = g.surfaces[sources[sourceIndex]].occluded ? 1.0f : occluded;
    }
    u8* options = g.ps_cb_mapped + pixelConstants + (size_t)(g.fp_constants.count ? g.fp_constants.count : 1u) * 16u;
    memcpy(options + 8, &occluded, sizeof(occluded));
}

/* ---------------------------------------------------------------------------
 * The occlusion
 * -----------------------------------------------------------------------*/
static void ld_ao_dispatch(u32 pass, D3D12_GPU_DESCRIPTOR_HANDLE table, u32 groupsAcross, u32 groupsDown)
{
    g.list->lpVtbl->SetPipelineState(g.list, g_ld_ao.passes[pass]);
    g.list->lpVtbl->SetComputeRootDescriptorTable(g.list, 1, table);
    g.list->lpVtbl->Dispatch(g.list, groupsAcross, groupsDown, 1);
}

/* The scene's depth into one of the textures (LD_AO_FETCH), or added to
 * LD_AO_DEPTH (LD_AO_ADD). Its snapshot is readable by compute shaders, and so
 * are the textures, before and after. */
static int ld_ao_copy_depth(const ld_ao_images* images, u32 pass, u32 into)
{
    const u32 base = SRV_AO_BASE + (u32)(images - g_ld_ao.images) * LD_AO_SLOTS;
    u32 slots[SRV_TABLE_SIZE];
    for (u32 slotIndex = 0; slotIndex < SRV_TABLE_SIZE; slotIndex++)
    {
        slots[slotIndex] = slotIndex < LD_AO_UAV_IN_TABLE ? SRV_WHITE : base + LD_AO_UAV_SLOT + into;
    }
    slots[0] = SRV_ZDEPTH_BASE + g_ld_ao.depthSlot - 1u;
    slots[2] = base + LD_AO_BEFORE;
    const D3D12_GPU_DESCRIPTOR_HANDLE table = srv_table(slots);
    if (!table.ptr)
    {
        return 0;
    }
    D3D12_RESOURCE_BARRIER barrier;
    ld_dlss_barrier(&barrier, images->textures[into], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
    ld_ao_dispatch(pass, table, (images->width + 7u) / 8u, (images->height + 7u) / 8u);
    ld_dlss_barrier(&barrier, images->textures[into], D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
    return 1;
}

/* What ld_ao_before_draw asked for. Needs LD_AO_TABLES free descriptor tables;
 * changes all of the list's state. The scene is left in RENDER_TARGET. */
static void ld_ao_take_step(u32 step)
{
    ld_ao_state* ao = &g_ld_ao;
    const u32 surfaceIndex = ao->surface - 1u;
    surface_t* scene = &g.surfaces[surfaceIndex];
    zdepth_t* depth = &g.zdepths[ao->depthSlot - 1u];
    const u32 sceneWidth = ld_surface_x(scene, scene->w);
    const u32 height = ld_surface_scaled(scene, scene->h);
    const u32 squeeze = scene->halved ? 1u : 2u;
    const u32 width = sceneWidth / squeeze;
    if (step == LD_AO_APPLY && ld_rt_noisy_now(ao->depthSlot))
    {
        scene->occluded = 1;             /* its light came with it */
        ao->outcome = LD_AO_APPLIED;
        return;
    }
    const int lost = step == LD_AO_APPLY && !ao->votes;
    if (!depth->had_write && !depth->snapshot_valid)
    {
        depth->had_write = 1;            /* a card comes first: the cleared depth buffer is what there is */
    }
    if (lost || !zdepth_snapshot(ao->depthSlot) || depth->scale_x != scene->scale_x || depth->scale != scene->scale ||
        ld_scale_pixels(depth->snapshot_w, depth->scale_x) < sceneWidth ||
        ld_scale_pixels(depth->snapshot_h, depth->scale) < height)
    {
        static u32 logged = 0;
        if (logged++ < 8u)
        {
            fprintf(stderr, "[ao] frame %u: scene 0x%X %ux%u with depth 0x%X (%ux%u known) left as it is: %s "
                            "(drawn at %.2f x %.2f, depth at %.2f x %.2f)\n",
                    g_ld_frames, scene->offset, scene->w, scene->h, depth->offset, depth->snapshot_w, depth->snapshot_h,
                    lost ? "its projection is not known" : "its depth does not fit", (double)scene->scale_x,
                    (double)scene->scale, (double)depth->scale_x, (double)depth->scale);
        }
        ao->outcome = LD_AO_LEFT_OUT;
        return;
    }
    ld_ao_images* images = ld_ao_images_for(width, height);
    if (!images)
    {
        fprintf(stderr, "[ao] XeGTAO: off, no room on the graphics card for its textures at %ux%u\n", width, height);
        InterlockedExchange(&ao->stage, LD_AO_FAILED);
        ao->outcome = LD_AO_LEFT_OUT;
        return;
    }
    images->usedAt = ++ao->steps;

    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const D3D12_RESOURCE_STATES drawn = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    ID3D12Resource** textures = images->textures;
    D3D12_RESOURCE_BARRIER barriers[4];
    const int temporal = ld_surface_dlss_sized(scene);       /* DLSS will smooth its noise out */
    static int denoisePasses = -1;
    if (denoisePasses < 0)
    {
        denoisePasses = (int)ld_ao_option("LD_AO_DENOISE", 0.0f);
    }
    const int rays = step == LD_AO_APPLY && ld_ao_rays() && ld_rt_stands(ao->depthSlot);
    const u32 denoises = denoisePasses > 0 ? (u32)denoisePasses : (temporal ? 1u : 2u) + (rays ? 1u : 0u);
    ld_ao_constants constants;
    memset(&constants, 0, sizeof(constants));
    constants.size[0] = (s32)width;
    constants.size[1] = (s32)height;
    constants.pixelSize[0] = 1.0f / (float)width;
    constants.pixelSize[1] = 1.0f / (float)height;
    constants.depthUnpack[0] = -ao->projection[3];
    constants.depthUnpack[1] = ao->projection[2];
    constants.tanHalfFov[0] = ao->projection[0];
    constants.tanHalfFov[1] = ao->projection[1];
    constants.ndcToViewMul[0] = 2.0f * ao->projection[0];
    constants.ndcToViewMul[1] = -2.0f * ao->projection[1];
    constants.ndcToViewAdd[0] = -ao->projection[0];
    constants.ndcToViewAdd[1] = ao->projection[1];
    constants.ndcToViewMulPixel[0] = constants.ndcToViewMul[0] * constants.pixelSize[0];
    constants.ndcToViewMulPixel[1] = constants.ndcToViewMul[1] * constants.pixelSize[1];
    constants.radius = ld_ao_radius();
    constants.falloffRange = 0.615f;             /* from here on XeGTAO's defaults */
    constants.radiusMultiplier = 1.457f;
    constants.finalPower = ld_ao_option("LD_AO_POWER", 2.2f);
    constants.denoiseBlurBeta = 1.2f;
    constants.sampleDistributionPower = 2.0f;
    constants.depthMipSamplingOffset = 3.3f;
    constants.noiseIndex = temporal ? (s32)(g_ld_dlss.jitterPhase % 64u) : 0;
    constants.fadeFrom = ld_c2f((u32)InterlockedCompareExchange(&g_ld_ao_fade_from, 0, 0));
    constants.fadeTo = ld_c2f((u32)InterlockedCompareExchange(&g_ld_ao_fade_to, 0, 0));
    if (!(constants.fadeTo > constants.fadeFrom))
    {
        constants.fadeFrom = 1.0e9f;
        constants.fadeTo = 2.0e9f;
    }
    constants.squeeze = squeeze;
    constants.most = rays ? 1023.0f / 818.0f : 1.0f;     /* 1 / it is a whole step of LD_AO_FACTOR */

    ID3D12DescriptorHeap* heaps[] = {g.srv_heap, g.smp_heap};
    g.list->lpVtbl->SetDescriptorHeaps(g.list, 2, heaps);
    g.list->lpVtbl->SetComputeRootSignature(g.list, ao->signature);
    g.list->lpVtbl->SetComputeRoot32BitConstants(g.list, 0, sizeof(constants) / 4u, &constants, 0);
    ld_dlss_barrier(&barriers[0], depth->snapshot, drawn, read);
    g.list->lpVtbl->ResourceBarrier(g.list, 1, barriers);
    int copied = 1;
    if (step == LD_AO_CARDS_END)
    {
        copied = ld_ao_copy_depth(images, LD_AO_FETCH, LD_AO_BEFORE);
    }
    else if (ao->cards != LD_AO_IN_CARDS)
    {
        copied = ld_ao_copy_depth(images, ao->cards == LD_AO_NO_CARDS ? LD_AO_FETCH : LD_AO_ADD, LD_AO_DEPTH);
    }
    if (step != LD_AO_APPLY || !copied)
    {
        ld_dlss_barrier(&barriers[0], depth->snapshot, read, drawn);
        g.list->lpVtbl->ResourceBarrier(g.list, 1, barriers);
        ao->cards = step == LD_AO_CARDS_BEGIN ? LD_AO_IN_CARDS : LD_AO_AFTER_CARDS;
        ao->changes++;
        ao->outcome = copied ? LD_AO_PENDING : LD_AO_LEFT_OUT;
        return;
    }

    /* Two tables, so that the occlusion can go back and forth between its two
     * textures: each reads the one the other writes. */
    const u32 base = SRV_AO_BASE + (u32)(images - ao->images) * LD_AO_SLOTS;
    u32 slots[SRV_TABLE_SIZE];
    for (u32 slotIndex = 0; slotIndex < SRV_TABLE_SIZE; slotIndex++)
    {
        slots[slotIndex] = slotIndex < LD_AO_UAV_IN_TABLE ? SRV_WHITE : base + LD_AO_UAV_SLOT + LD_AO_FACTOR;
    }
    slots[0] = SRV_ZDEPTH_BASE + ao->depthSlot - 1u;
    slots[1] = SRV_SURFACE_BASE + surfaceIndex;
    slots[2] = base + LD_AO_DEPTH;
    slots[3] = base + LD_AO_DISTANCE;
    slots[5] = base + LD_AO_EDGES;
    slots[6] = base + LD_AO_FACTOR;
    slots[7] = rays ? ld_rt_own_slot() : SRV_WHITE;
    slots[LD_AO_UAV_IN_TABLE] = base + LD_AO_UAV_SLOT + LD_AO_DISTANCE;
    for (u32 mip = 1; mip < LD_AO_MIPS; mip++)
    {
        slots[LD_AO_UAV_IN_TABLE + mip] = base + LD_AO_MIP_SLOT + mip;
    }
    slots[LD_AO_UAV_IN_TABLE + 6u] = base + LD_AO_UAV_SLOT + LD_AO_EDGES;
    D3D12_GPU_DESCRIPTOR_HANDLE tables[2];       /* by which one is written */
    for (u32 written = 0; written < 2; written++)
    {
        slots[4] = base + LD_AO_TERM0 + (written ^ 1u);
        slots[LD_AO_UAV_IN_TABLE + 5u] = base + LD_AO_UAV_SLOT + LD_AO_TERM0 + written;
        tables[written] = srv_table(slots);
    }
    if (!tables[0].ptr || !tables[1].ptr)
    {
        ld_dlss_barrier(&barriers[0], depth->snapshot, read, drawn);
        g.list->lpVtbl->ResourceBarrier(g.list, 1, barriers);
        ao->outcome = LD_AO_LEFT_OUT;
        return;
    }
    const u32 groupsAcross = (width + 7u) / 8u;
    const u32 groupsDown = (height + 7u) / 8u;
    u32 written = 0;
    ld_dlss_barrier(&barriers[0], textures[LD_AO_EDGES], read, write);
    ld_dlss_barrier(&barriers[1], textures[LD_AO_TERM0 + written], read, write);
    g.list->lpVtbl->ResourceBarrier(g.list, 2, barriers);
    if (rays)
    {
        ld_rt_own_readable(1);
        ld_ao_dispatch(LD_AO_OUTLINE, tables[written], groupsAcross, groupsDown);
        ld_rt_occlude(width, height, squeeze, temporal ? 2u : 4u, constants.fadeTo, textures[LD_AO_DEPTH],
                      textures[LD_AO_TERM0 + written]);
        g.list->lpVtbl->SetDescriptorHeaps(g.list, 2, heaps);
        g.list->lpVtbl->SetComputeRootSignature(g.list, ao->signature);
        g.list->lpVtbl->SetComputeRoot32BitConstants(g.list, 0, sizeof(constants) / 4u, &constants, 0);
    }
    else
    {
        ld_dlss_barrier(&barriers[0], textures[LD_AO_DISTANCE], read, write);
        g.list->lpVtbl->ResourceBarrier(g.list, 1, barriers);
        ld_ao_dispatch(LD_AO_PREFILTER, tables[0], (width + 15u) / 16u, (height + 15u) / 16u);
        ld_dlss_barrier(&barriers[0], textures[LD_AO_DISTANCE], write, read);
        g.list->lpVtbl->ResourceBarrier(g.list, 1, barriers);
        ld_ao_dispatch(LD_AO_MAIN, tables[written], groupsAcross, groupsDown);
    }

    ld_dlss_barrier(&barriers[0], textures[LD_AO_EDGES], write, read);
    g.list->lpVtbl->ResourceBarrier(g.list, 1, barriers);
    for (u32 turn = 1; turn <= denoises; turn++)
    {
        ld_dlss_barrier(&barriers[0], textures[LD_AO_TERM0 + written], write, read);
        written ^= 1u;
        ld_dlss_barrier(&barriers[1], textures[LD_AO_TERM0 + written], read, write);
        g.list->lpVtbl->ResourceBarrier(g.list, 2, barriers);
        ld_ao_dispatch(turn == denoises ? LD_AO_DENOISE_LAST : LD_AO_DENOISE, tables[written], (width + 15u) / 16u,
                       groupsDown);
    }

    ld_dlss_barrier(&barriers[0], textures[LD_AO_TERM0 + written], write, read);
    ld_dlss_barrier(&barriers[1], scene->tex, D3D12_RESOURCE_STATE_RENDER_TARGET, read);
    ld_dlss_barrier(&barriers[2], textures[LD_AO_FACTOR], drawn, write);
    g.list->lpVtbl->ResourceBarrier(g.list, 3, barriers);
    ld_ao_dispatch(LD_AO_SHADE, tables[written ^ 1u], groupsAcross, groupsDown);
    if (rays)
    {
        ld_rt_own_readable(0);
    }

    ld_dlss_barrier(&barriers[0], textures[LD_AO_FACTOR], write, drawn);
    ld_dlss_barrier(&barriers[1], scene->tex, read, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ld_dlss_barrier(&barriers[2], depth->snapshot, read, drawn);
    g.list->lpVtbl->ResourceBarrier(g.list, 3, barriers);
    const D3D12_CPU_DESCRIPTOR_HANDLE renderTarget = rtv_handle(LD_SWAP_BUFFERS + surfaceIndex);
    const D3D12_VIEWPORT viewport = {0.0f, 0.0f, (float)sceneWidth, (float)height, 0.0f, 1.0f};
    const D3D12_RECT scissor = {0, 0, (LONG)sceneWidth, (LONG)height};
    g.list->lpVtbl->OMSetRenderTargets(g.list, 1, &renderTarget, FALSE, NULL);
    g.list->lpVtbl->RSSetViewports(g.list, 1, &viewport);
    g.list->lpVtbl->RSSetScissorRects(g.list, 1, &scissor);
    g.list->lpVtbl->SetGraphicsRootSignature(g.list, ao->signature);
    const int twice = rays && scene->fmt != DXGI_FORMAT_R16G16B16A16_FLOAT;
    constants.most *= twice ? 0.5f : 1.0f;
    g.list->lpVtbl->SetPipelineState(g.list, ao->apply[twice ? 2 : scene->fmt == DXGI_FORMAT_R16G16B16A16_FLOAT]);
    g.list->lpVtbl->SetGraphicsRoot32BitConstants(g.list, 0, sizeof(constants) / 4u, &constants, 0);
    g.list->lpVtbl->SetGraphicsRootDescriptorTable(g.list, 1, tables[0]);
    const float grey = twice ? 0.8f : 0.4f;
    const float viewBrightness[4] = {grey, grey, grey, 1.0f};
    g.list->lpVtbl->OMSetBlendFactor(g.list, viewBrightness);
    g.list->lpVtbl->IASetPrimitiveTopology(g.list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->lpVtbl->DrawInstanced(g.list, 3, 1, 0, 0);
    ld_surface_note_write(surfaceIndex, LD_SURFACE_WRITE_DRAW);
    scene->occluded = 1;
    ao->outcome = LD_AO_APPLIED;
    static u32 loggedWidth[4];
    static u32 loggedSizes = 0;
    int known = loggedSizes >= 4u;
    for (u32 index = 0; index < loggedSizes && !known; index++)
    {
        known = loggedWidth[index] == sceneWidth;
    }
    if (!known)
    {
        loggedWidth[loggedSizes++] = sceneWidth;
        fprintf(stderr, "[ao] XeGTAO at %ux%u: radius %.1f, field of view %.2f x %.2f degrees, near plane %.3f%s\n", width,
                height, (double)constants.radius, 2.0 * atan((double)ao->projection[0]) * 57.29577951,
                2.0 * atan((double)ao->projection[1]) * 57.29577951, (double)-ao->projection[3],
                temporal ? ", smoothed by DLSS" : "");
    }
}
