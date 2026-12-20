/*
 * rsx_live_draw_framegen.h -- NVIDIA DLSS frame generation for the live D3D12
 * renderer. A part of rsx_live_draw.c, which includes it once and whose static
 * state it uses; the SDK itself is behind rsx_dlss.h.
 *
 * Before every frame of the game the display gets one that DLSS makes from it
 * and the one before, so that 60 frames a second are seen as 120. What that
 * takes is there already for DLSS super resolution (rsx_live_draw_dlss.h):
 * the depth, every pixel's motion and the camera's. Three things are added.
 *
 * The UI. Text that stands still over a moving scene would be smeared, so the
 * picture is made from the scene as it is right before the game's first UI
 * draw (ld_fg_make), and every UI draw after that is made twice, once into
 * the game's own picture and once into the made one (ld_fg_draw_again). Both
 * then go through the same last steps.
 *
 * The order. The made picture is seen before the frame it was made from, so
 * finished frames are kept in textures (ld_fg_slot) and a thread of its own
 * (ld_fg_show_thread) copies them to the screen, on a queue of its own, while
 * the renderer goes on. Each picture stays a whole number of refreshes: the
 * display spaces them, not a timer. With G-SYNC it is the other way round: the
 * display shows each when it comes, so a timer spaces them, and not quite as
 * close as the display could take them (ld_fg_show_free, rsx_free_pace).
 *
 * The delay. All that queueing makes what is seen older. NVIDIA Reflex
 * (rsx_reflex.h) is the frame limiter that goes with this: it holds the game
 * back before it reads the controller instead of letting finished frames wait
 * for the screen, and rsx_frame_pace.h keeps it in step with the display.
 *
 * A frame that cannot have one (a menu, a comic page, a movie, the first after
 * a cut) is shown alone, for as long as the two would have been; a movie's come
 * at their own pace instead (ld_fg_hold_of). Where two pictures a frame do not
 * fit the display at all, everything is as without frame generation
 * (ld_fg_update).
 *
 * Reflex can also be chosen as the limiter without frame generation
 * (rsx_live_draw_set_frame_limiter). The same thread then shows the game's
 * frames alone, one picture for each, and all of the above about pace and delay
 * holds for them as well.
 */

/* Finished frames: one being shown, one waiting, one being drawn. */
#define LD_FG_SLOTS 3u
/* One on the screen, two in its queue, one being copied into. */
#define LD_FG_BACK_BUFFERS 4u
#define LD_FG_QUEUED 2u
/* The showing thread's command allocators: more than it can have under way. */
#define LD_FG_LISTS 8u

/* Why a frame is shown alone, for the [framegen] log line. */
typedef enum {
    LD_FG_NO_SCENE,               /* no 3D scene that DLSS made: a menu, a message, loading */
    LD_FG_PAGE,                   /* its 3D is put together on a page */
    LD_FG_OWN_PACE,               /* a movie, or no pace for two pictures */
    LD_FG_NO_DEPTH,               /* DLSS did not get the scene's depth */
    LD_FG_CUT,                    /* it does not follow the last one: a cut, a pause, a camera not found */
    LD_FG_UNFINISHED,             /* draws left out, their pipelines are still being built */
    LD_FG_UI_DEPTH,               /* its UI uses the depth or stencil buffer */
    LD_FG_OVERWRITTEN,            /* something was cleared or copied over the picture */
    LD_FG_REASONS
} ld_fg_reason;
static const char* const k_ld_fg_reasons[LD_FG_REASONS] = {
    "no 3D", "page", "own pace", "no depth", "cut", "unfinished", "UI with depth", "overwritten"};

typedef struct {
    ID3D12Resource* pictures[2];  /* as the display takes them: the game's own, and the made one that goes
                                   * before it; COMMON between uses */
    int made;                     /* there is one */
    LONG hold;                    /* refreshes of the display each picture stays, 0: shown as it comes */
    LONG apart;                   /* with G-SYNC: nanoseconds each picture stays */
    int steady;                   /* ... and the limiter has frames come just so */
    u32 frame;                    /* the game's number for it (its flip) */
    u64 finished;                 /* g.fence when both are drawn */
    u64 taken;                    /* the showing queue's fence when both are copied */
} ld_fg_slot;

typedef struct {
    /* The renderer's side. */
    int running;                  /* the thread below shows the frames */
    u32 pictures;                 /* ... with so many for each: 2 with frame generation, 1 without */
    int refused;                  /* frame generation could not be started: not tried again until it is turned off and on */
    int limiterRefused;           /* ... nor could Reflex without it */
    char status[240];             /* of frame generation, */
    char limiterStatus[200];      /* ... of Reflex without it */
    const char* trouble;          /* what went wrong when `feature` was cleared while it ran */
    ID3D12PipelineState* encodePipeline;
    ID3D12PipelineState* decodePipeline;
    ID3D12PipelineState* overlayPipeline;
    ID3D12Resource* input;        /* the scene as a display takes it; rests in NON_PIXEL_SHADER_RESOURCE */
    ID3D12Resource* output;       /* what DLSS made, the same way; rests in UNORDERED_ACCESS */
    ID3D12Resource* made;         /* ... as the game's surfaces hold it, with the UI; rests in RENDER_TARGET */
    u32 width, height;
    DXGI_FORMAT format;           /* of the game's screen buffers, and of `made` */
    int feature;                  /* DLSS has room for it and has not failed */
    u32 triedFrame;               /* the last frame (g_ld_frames) it was asked to make one for */
    u32 madeFrame;                /* ... and the last it made a usable one for */
    u32 madeTarget;               /* the surface that frame's UI goes into */
    ld_fg_reason alone;           /* why this frame has none, as far as is known */
    u32 lastRun;                  /* the DLSS run it was last given */
    u64 lastTime;                 /* ... when */
    int lastHdr;                  /* ... and whether as an HDR picture */
    int overlayReady;             /* this frame's engine overlay is in its layer */
    int drawing;                  /* this frame's first draw has been marked */
    u32 filling;                  /* the slot of the frame being drawn */
    u32 settleIn;                 /* frames until the display is looked at again */
    u32 settledFor;               /* ... for what was asked for then */
    ld_fg_slot slots[LD_FG_SLOTS];
    u32 slotWidth, slotHeight;
    DXGI_FORMAT slotFormat;

    /* Between the two. */
    HANDLE handed;                /* a semaphore: slots given to the thread */
    HANDLE returned;              /* an event: it is done with one */
    volatile LONG waiting;        /* slots it has not given back */
    volatile LONG stop;
    volatile LONG failure;        /* what Present failed with */
    volatile LONG hold;           /* refreshes of the display each picture stays */
    volatile LONG holdElsewhere;  /* ... outside the loops the game limits (ld_fg_hold_of) */
    volatile LONG apart;          /* the same two with G-SYNC, in nanoseconds */
    volatile LONG apartElsewhere;
    volatile LONG follows;        /* the display follows the pictures now: G-SYNC is at work */
    volatile LONG refreshRate;    /* of the display, in thousandths of a Hz */

    /* The showing thread's side. */
    HANDLE thread;
    ID3D12CommandQueue* queue;
    ID3D12GraphicsCommandList* list;
    ID3D12CommandAllocator* allocators[LD_FG_LISTS];
    u64 allocatorFence[LD_FG_LISTS];
    ID3D12Fence* fence;
    u64 fenceValue;
    HANDLE fenceEvent;
    HANDLE latency;               /* the swap chain's: there is room in the display's queue */
    u32 showing;
    u32 presents;
    rsx_frame_pace pace;
    LONG paceHold;                /* -1: to start over */
    LONG paceRate;
    int paceFree;                 /* the last frame came at its own pace */
    HANDLE timer;
    rsx_free_pace free;           /* in place of `pace` while the display follows the pictures */
    LONG freeApart;               /* 0: to start over */
    double lookAt;                /* when to ask next whether it does */
    u32 looksOther;               /* times in a row the answer was another than `follows` */
    rsx_reflex_display display;

    /* For the [framegen] log lines. */
    volatile LONG statMade;
    volatile LONG statAlone;
    volatile LONG statReasons[LD_FG_REASONS];
    volatile LONG statShownRate;  /* pictures a second, in tenths */
    u32 statPictures;
    u64 statSince;
    UINT statSeen;                /* with G-SYNC: the last refresh of the display that is known, */
    double statSeenAt;            /* ... when it was, */
    u32 statGaps;                 /* ... of how many the time since the one before is known, */
    u32 statUneven;               /* ... how many of those were more than 1 ms off, */
    double statGapSum;            /* ... and their sum and the longest */
    double statLongest;
} ld_fg_state;

static ld_fg_state g_ld_fg;

/* The game limits the frame rate in some of its loops only, those it is played
 * in. The title, the menus and the loading screens run at a frame a vblank, 60
 * a second, whatever the setting. How often its limiter was asked, and whether
 * it was for each of the last flips (by their low 5 bits). */
static volatile LONG g_ld_limiter_calls = 0;
static volatile LONG g_ld_flip_limited[32];

/* Whether two pictures of every frame are shown. */
static int ld_fg_making(void)
{
    return g_ld_fg.running && g_ld_fg.pictures == 2u;
}

/* Whether finished scenes are wanted, before the UI goes over them (ld_fg_make). */
static int ld_fg_takes_scenes(void)
{
    return ld_fg_making() || ld_warp_wanted();
}

static int ld_fg_flip_limited(u32 flip)
{
    return InterlockedCompareExchange(&g_ld_flip_limited[flip & 31u], 0, 0) != 0;
}

/* How many refreshes of the display each picture of a frame stays, for a loop
 * with that limiter or without it. 0: the frame has no made picture and is
 * shown as it comes. That is so for movies, which set the pace themselves, and
 * for 60 frames a second where two pictures of each do not fit the display.
 * Any thread. */
static LONG ld_fg_hold_of(int limited)
{
    return cellVdec_open_count() != 0
               ? 0
               : InterlockedCompareExchange(limited ? &g_ld_fg.hold : &g_ld_fg.holdElsewhere, 0, 0);
}

/* ---------------------------------------------------------------------------
 * Making the picture
 * -----------------------------------------------------------------------*/

/* DLSS wants a picture as a display takes it, 0-1: gamma encoded or, with HDR,
 * BT.2020 and PQ (it does not take scRGB). The game's surfaces hold gamma 2.2
 * with 1.0 at paper white. */
static const char k_ld_fg_declarations_hlsl[] =
    "Texture2D<float4> scene : register(t0);     /* as the game's surface holds it, before the UI */\n"
    "Texture2D<float4> sent : register(t1);      /* ... as DLSS was given it */\n"
    "Texture2D<float4> between : register(t2);   /* what it made */\n"
    "RWTexture2D<float4> result : register(u0);\n"
    "cbuffer FramegenConstants : register(b0)\n"
    "{\n"
    "    float2 size;\n"
    "    float paperWhite;   /* nits; 0 for an SDR picture */\n"
    "};\n"
    "static const float3x3 kToBt2020 = {{0.6274039, 0.3292830, 0.0433131},\n"
    "                                   {0.0690973, 0.9195404, 0.0113623},\n"
    "                                   {0.0163914, 0.0880133, 0.8955953}};\n"
    "static const float3x3 kFromBt2020 = {{1.6604910, -0.5876411, -0.0728499},\n"
    "                                     {-0.1245505, 1.1328999, -0.0083494},\n"
    "                                     {-0.0181508, -0.1005789, 1.1187297}};\n"
    "float3 toDisplay(float3 colour)\n"
    "{\n"
    "    if (paperWhite <= 0.0)\n"
    "    {\n"
    "        return saturate(colour);\n"
    "    }\n"
    "    const float3 nits = mul(kToBt2020, pow(max(colour, 0.0), 2.2)) * paperWhite;\n"
    "    const float3 root = pow(saturate(nits / 10000.0), 0.1593017578125);\n"
    "    return pow((0.8359375 + 18.8515625 * root) / (1.0 + 18.6875 * root), 78.84375);\n"
    "}\n"
    "float3 fromDisplay(float3 value)\n"
    "{\n"
    "    if (paperWhite <= 0.0)\n"
    "    {\n"
    "        return value;\n"
    "    }\n"
    "    const float3 root = pow(saturate(value), 1.0 / 78.84375);\n"
    "    const float3 nits = 10000.0 * pow(max(root - 0.8359375, 0.0) / (18.8515625 - 18.6875 * root), 1.0 / 0.1593017578125);\n"
    "    return pow(max(mul(kFromBt2020, nits), 0.0) / paperWhite, 1.0 / 2.2);\n"
    "}\n";

static const char k_ld_fg_encode_hlsl[] =
    "[numthreads(8, 8, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "    if (all(id.xy < (uint2)size))\n"
    "    {\n"
    "        result[id.xy] = float4(toDisplay(scene[id.xy].rgb), 1.0);\n"
    "    }\n"
    "}\n";

/* The scene plus what DLSS changed in it: where nothing moved that is the
 * scene itself, to the last bit, though the picture went through 10 bits.
 * A float scene shown without HDR holds values above white, which DLSS got
 * as white: what is above goes as soon as something darker is there. */
static const char k_ld_fg_decode_hlsl[] =
    "[numthreads(8, 8, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "    if (all(id.xy < (uint2)size))\n"
    "    {\n"
    "        const float4 now = scene[id.xy];\n"
    "        const float3 change = fromDisplay(between[id.xy].rgb) - fromDisplay(sent[id.xy].rgb);\n"
    "        float3 from = now.rgb;\n"
    "        if (paperWhite <= 0.0)\n"
    "        {\n"
    "            from = min(from, 1.0) + max(from - 1.0, 0.0) * saturate(1.0 + 16.0 * change);\n"
    "        }\n"
    "        result[id.xy] = float4(max(from + change, 0.0), now.a);\n"
    "    }\n"
    "}\n";

/* Without HDR the engine overlay, drawn once into a layer of its own, goes
 * over both pictures here. */
static const char k_ld_fg_overlay_hlsl[] =
    "Texture2D<float4> overlay : register(t0);\n"
    "float4 overlayVs(uint vertexId : SV_VertexID) : SV_Position\n"
    "{\n"
    "    const float2 corner = float2((vertexId << 1) & 2, vertexId & 2);\n"
    "    return float4(corner * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
    "}\n"
    "float4 overlayPs(float4 position : SV_Position) : SV_Target\n"
    "{\n"
    "    return overlay.Load(int3(position.xy, 0));\n"
    "}\n";

static ID3D12PipelineState* ld_fg_compute_pipeline(const char* pass)
{
    const size_t length = sizeof(k_ld_fg_declarations_hlsl) + strlen(pass);
    char* source = (char*)malloc(length);
    if (!source)
    {
        return NULL;
    }
    snprintf(source, length, "%s%s", k_ld_fg_declarations_hlsl, pass);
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

static ID3D12PipelineState* ld_fg_overlay_pipeline(void)
{
    ID3DBlob* vertexShader = ld_dlss_compile(k_ld_fg_overlay_hlsl, "overlayVs", "vs_5_0", 'V');
    ID3DBlob* pixelShader = ld_dlss_compile(k_ld_fg_overlay_hlsl, "overlayPs", "ps_5_0", 'P');
    ID3D12PipelineState* pipeline = NULL;
    if (vertexShader && pixelShader)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC description;
        memset(&description, 0, sizeof(description));
        description.pRootSignature = g.present_rootsig;
        description.VS.pShaderBytecode = vertexShader->lpVtbl->GetBufferPointer(vertexShader);
        description.VS.BytecodeLength = vertexShader->lpVtbl->GetBufferSize(vertexShader);
        description.PS.pShaderBytecode = pixelShader->lpVtbl->GetBufferPointer(pixelShader);
        description.PS.BytecodeLength = pixelShader->lpVtbl->GetBufferSize(pixelShader);
        D3D12_RENDER_TARGET_BLEND_DESC* blend = &description.BlendState.RenderTarget[0];
        blend->BlendEnable = TRUE;                /* the layer's colour has its alpha in it */
        blend->SrcBlend = D3D12_BLEND_ONE;
        blend->DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        blend->BlendOp = D3D12_BLEND_OP_ADD;
        blend->SrcBlendAlpha = D3D12_BLEND_ONE;
        blend->DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        blend->BlendOpAlpha = D3D12_BLEND_OP_ADD;
        blend->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        description.SampleMask = 0xFFFFFFFFu;
        description.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        description.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        description.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        description.NumRenderTargets = 1;
        description.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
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

/* Whether a picture should be made now: the draw about to go into `target` is
 * the first of the game's UI over a finished scene. A flat one that reads no
 * render target: the resolve and the glow read some, and the dust in the air
 * after them is not flat. */
static int ld_fg_ui_begins(u32 target, u32 sourceCount)
{
    const ld_fg_state* fg = &g_ld_fg;
    const surface_t* surface = &g.surfaces[target];
    return ld_fg_takes_scenes() && fg->triedFrame != g_ld_frames && sourceCount == 0u && surface->w == g.width &&
           surface->h == g.height && surface->hdr_frame == g_ld_frames && surface->hdr_stage != LD_HDR_STAGE_PLAIN &&
           ld_dlss_flat_draw();
}

/* It cannot go on: turned off at the next present (ld_fg_update). */
static void ld_fg_trouble(const char* what)
{
    g_ld_fg.feature = 0;
    g_ld_fg.trouble = what;
}

/* The scene in surface `target` is complete, as the display will show it: the
 * picture half way between the last frame's scene and this one goes into
 * fg->made, for the UI to be drawn over. */
static void ld_fg_make_between(u32 target)
{
    ld_fg_state* fg = &g_ld_fg;
    const ld_dlss_state* dlss = &g_ld_dlss;
    const surface_t* surface = &g.surfaces[target];
    const int whole = dlss->flow.resolved && !dlss->flow.restarts && !dlss->flow.blended && !dlss->flow.mixed;
    const int hdrStretched = g_ld_hdr_frame_active && !ld_float_targets_active();
    const int complete = InterlockedCompareExchange(&g_ld_pso_draws_skipped, 0, 0) == g_ld_skipped_at_present;
    fg->alone = !ld_fg_hold_of(ld_fg_flip_limited(cellGcm_last_flip())) ? LD_FG_OWN_PACE
                : !whole || g.dlss_plain                                ? LD_FG_PAGE
                : dlss->resultPicture != g.dlss_picture                 ? LD_FG_NO_DEPTH
                : !complete                                             ? LD_FG_UNFINISHED
                                                                        : LD_FG_CUT;
    if (!fg->feature || !ld_fg_hold_of(ld_fg_flip_limited(cellGcm_last_flip())) || !whole || !complete || g.dlss_plain ||
        dlss->resultPicture != g.dlss_picture || !dlss->resultDepth || surface->fmt != fg->format ||
        ld_surface_x(surface, surface->w) != fg->width || ld_surface_scaled(surface, surface->h) != fg->height)
    {
        return;
    }
    if (hdrStretched)
    {
        return;                           /* see rsx_live_draw_present */
    }
    const zdepth_t* depth = &g.zdepths[dlss->resultDepth - 1u];
    if (!depth->snapshot || !depth->snapshot_valid || depth->snapshot_state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
    {
        return;
    }
    /* It remembers the last picture it was given; the motion must be from
     * exactly that one to this, and both encoded the same way. After a pause
     * it says nothing either. */
    const u64 now = gcm_perf_now_ns();
    const int hdr = g_ld_hdr_frame_active;
    const int follows = dlss->cameraKnown && dlss->runs == fg->lastRun + 1u && now - fg->lastTime < 100000000ull &&
                        hdr == fg->lastHdr;
    fg->lastRun = dlss->runs;
    fg->lastTime = now;
    fg->lastHdr = hdr;

    u32 slots[SRV_TABLE_SIZE];
    for (u32 slotIndex = 0; slotIndex < SRV_TABLE_SIZE; slotIndex++)
    {
        slots[slotIndex] = slotIndex < LD_DLSS_UAV_IN_TABLE ? SRV_WHITE : UAV_FG_INPUT;
    }
    slots[0] = SRV_SURFACE_BASE + target;
    float constants[LD_DLSS_COMPUTE_CONSTANTS];
    memset(constants, 0, sizeof(constants));
    constants[0] = (float)fg->width;
    constants[1] = (float)fg->height;
    constants[2] = hdr ? (float)ld_hdr_paper_white_in_use() : 0.0f;

    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const D3D12_RESOURCE_STATES drawn = D3D12_RESOURCE_STATE_RENDER_TARGET;
    D3D12_RESOURCE_BARRIER barriers[4];
    ld_dlss_barrier(&barriers[0], surface->tex, drawn, read);
    ld_dlss_barrier(&barriers[1], fg->input, read, write);
    g.list->lpVtbl->ResourceBarrier(g.list, 2, barriers);
    ld_dlss_dispatch(fg->encodePipeline, slots, constants, fg->width, fg->height);
    ld_dlss_barrier(&barriers[0], fg->input, write, read);
    ld_dlss_barrier(&barriers[1], dlss->motion, write, read);
    ld_dlss_barrier(&barriers[2], depth->snapshot, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, read);
    g.list->lpVtbl->ResourceBarrier(g.list, 3, barriers);

    rsx_dlss_between_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.picture = fg->input;
    frame.depth = depth->snapshot;
    frame.motion = dlss->motion;
    frame.output = fg->output;
    frame.hdr = hdr;
    frame.reset = !follows;
    ld_dlss_matrix back;
    const int known = dlss->cameraKnown && ld_dlss_invert((const ld_dlss_matrix*)dlss->camera, &back);
    for (u32 row = 0; row < 4; row++)
    {
        for (u32 column = 0; column < 4; column++)
        {
            /* Ours take a point as a column. */
            const float same = row == column ? 1.0f : 0.0f;
            frame.clipToBefore[row][column] = known ? (float)dlss->camera[column][row] : same;
            frame.beforeToClip[row][column] = known ? (float)back.m[column][row] : same;
        }
    }
    const int made = rsx_dlss_between_evaluate(g.list, &frame);

    ld_dlss_barrier(&barriers[0], dlss->motion, read, write);
    ld_dlss_barrier(&barriers[1], depth->snapshot, read, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (made && follows && known)
    {
        ld_dlss_barrier(&barriers[2], fg->output, write, read);
        ld_dlss_barrier(&barriers[3], fg->made, drawn, write);
        g.list->lpVtbl->ResourceBarrier(g.list, 4, barriers);
        slots[1] = SRV_FG_INPUT;
        slots[2] = SRV_FG_OUTPUT;
        slots[LD_DLSS_UAV_IN_TABLE] = UAV_FG_MADE;
        ld_dlss_dispatch(fg->decodePipeline, slots, constants, fg->width, fg->height);
        ld_dlss_barrier(&barriers[0], fg->output, read, write);
        ld_dlss_barrier(&barriers[1], fg->made, write, drawn);
        ld_dlss_barrier(&barriers[2], surface->tex, read, drawn);
        g.list->lpVtbl->ResourceBarrier(g.list, 3, barriers);
        fg->madeFrame = g_ld_frames;
        fg->madeTarget = target;
    }
    else
    {
        ld_dlss_barrier(&barriers[2], surface->tex, read, drawn);
        g.list->lpVtbl->ResourceBarrier(g.list, 3, barriers);
    }
    if (!made)
    {
        ld_fg_trouble("DLSS failed while the game was running");
    }
}

/* Frame `flip`'s scene is complete in surface `target`: the picture before it
 * is made, and both are turned to the camera of when they will be seen
 * (rsx_live_draw_warp.h). Needs LD_FG_TABLES free descriptor tables and the
 * surface in RENDER_TARGET, leaves it there, and changes all other state of the
 * list. */
static void ld_fg_make(u32 target, u32 flip)
{
    ld_fg_state* fg = &g_ld_fg;
    const ld_dlss_state* dlss = &g_ld_dlss;
    const int hdrStretched = g_ld_hdr_frame_active && !ld_float_targets_active();   /* told from the UI by a copy of the scene */
    fg->triedFrame = g_ld_frames;
    if (ld_fg_making())
    {
        ld_fg_make_between(target);
    }
    if (ld_warp_wanted() && !hdrStretched && dlss->flow.resolved && !dlss->flow.restarts && !dlss->flow.blended && !dlss->flow.mixed &&
        !g.dlss_plain && dlss->resultPicture == g.dlss_picture && dlss->resultDepth &&
        InterlockedCompareExchange(&g_ld_pso_draws_skipped, 0, 0) == g_ld_skipped_at_present)
    {
        const int made = ld_fg_making() && fg->madeFrame == g_ld_frames && fg->madeTarget == target;
        ld_warp_scene(target, flip, made ? fg->made : NULL, SRV_FG_MADE);
    }
}

/* At the end of a frame: the same, if its scene in surface `target` never had
 * any UI drawn over it. */
static void ld_fg_take_scene(u32 target)
{
    const surface_t* surface = &g.surfaces[target];
    if (!ld_fg_takes_scenes() || g_ld_fg.triedFrame == g_ld_frames || surface->hdr_frame != g_ld_frames ||
        surface->hdr_stage == LD_HDR_STAGE_PLAIN || g_ld_dlss.resultPicture != g.dlss_picture)
    {
        return;
    }
    if (g.srv_ring_used + LD_FG_TABLES + 1u > ld_srv_end())
    {
        ld_flush(LD_FLUSH_DESCRIPTOR_RING);
        if (!g.ready)
        {
            return;
        }
        g.srv_ring_used = ld_srv_base();
        g_ld_ring_epoch++;
    }
    if (surface->hdr_stage == LD_HDR_STAGE_SCENE && ld_hdr_tone_maps())
    {
        ld_hdr_tone_map_scene(target);
    }
    ld_fg_make(target, cellGcm_last_flip());
}

/* This frame's made picture is of no use after all. */
static void ld_fg_give_up(const char* why)
{
    g_ld_fg.madeFrame = UINT32_MAX;
    g_ld_fg.alone = LD_FG_UI_DEPTH;
    static u32 logged = 0;
    if (logged++ < 8u)
    {
        fprintf(stderr, "[framegen] frame %u: shown alone, %s\n", g_ld_frames, why);
    }
}

/* Whether a draw into surface `target` now is UI that also goes into the made
 * picture. */
static int ld_fg_draws_twice(u32 target)
{
    const ld_fg_state* fg = &g_ld_fg;
    return ld_fg_making() && fg->madeFrame == g_ld_frames && fg->madeTarget == target;
}

/* Whether the current draw leaves something in the depth or stencil buffer. */
static int ld_fg_leaves_depth(void)
{
    return ((rsx_dsp_reg(&g.rsx, M_DEPTH_TEST_ENABLE) & 1u) && (rsx_dsp_reg(&g.rsx, M_DEPTH_WRITE) & 1u)) ||
           (rsx_dsp_reg(&g.rsx, M_STENCIL_TEST_ENABLE) & 1u);
}

/* Right before a draw into surface `target`, with depth buffer `depthSlot` as
 * the draw will find it. UI that leaves something in there would meet it when
 * it is drawn the second time, so the made picture has a depth buffer of its
 * own for that: a copy from before the first such draw. From then on the two
 * stay the same by themselves, because what the UI leaves there has nothing to
 * do with the colours it goes over. Whatever else changes the game's one clears
 * again_same, and then the next such draw starts with a new copy. */
static void ld_fg_before_draw(u32 target, u32 targetCount, u32 depthSlot)
{
    if (!depthSlot || !ld_fg_leaves_depth())
    {
        return;
    }
    zdepth_t* depth = &g.zdepths[depthSlot - 1u];
    if (!ld_fg_draws_twice(target) || targetCount != 1u)
    {
        depth->again_same = 0;
        return;
    }
    if (depth->again_same)
    {
        return;
    }
    if (!depth->again)
    {
        D3D12_HEAP_PROPERTIES heap;
        memset(&heap, 0, sizeof(heap));
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC description;
        depth->tex->lpVtbl->GetDesc(depth->tex, &description);
        D3D12_CLEAR_VALUE clear;
        memset(&clear, 0, sizeof(clear));
        clear.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        clear.DepthStencil.Depth = 1.0f;
        if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &heap, D3D12_HEAP_FLAG_NONE, &description,
                                                          D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear, &IID_ID3D12Resource,
                                                          (void**)&depth->again)))
        {
            depth->again = NULL;
            return;
        }
        depth->again->lpVtbl->SetName(depth->again, L"framegen depth for the UI");
        D3D12_DEPTH_STENCIL_VIEW_DESC view;
        memset(&view, 0, sizeof(view));
        view.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        g.dev->lpVtbl->CreateDepthStencilView(g.dev, depth->again, &view, dsv_handle(DSV_AGAIN_BASE + depthSlot - 1u));
    }
    D3D12_RESOURCE_BARRIER barriers[2];
    ld_dlss_barrier(&barriers[0], depth->tex, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    ld_dlss_barrier(&barriers[1], depth->again, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_DEST);
    g.list->lpVtbl->ResourceBarrier(g.list, 2, barriers);
    g.list->lpVtbl->CopyResource(g.list, depth->again, depth->tex);
    ld_dlss_barrier(&barriers[0], depth->tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    ld_dlss_barrier(&barriers[1], depth->again, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    g.list->lpVtbl->ResourceBarrier(g.list, 2, barriers);
    depth->again_same = 1;
}

/* Right after a draw into surface `target`, with all of its state still set:
 * when it is the game's UI, the same into the made picture. */
static void ld_fg_draw_again(u32 target, u32 targetCount, u32 depthSlot, const D3D12_CPU_DESCRIPTOR_HANDLE* depthStencil,
                             int indexed, u32 vertexCount)
{
    if (!ld_fg_draws_twice(target))
    {
        return;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE second;
    if (depthStencil && ld_fg_leaves_depth())
    {
        if (!depthSlot || !g.zdepths[depthSlot - 1u].again_same)
        {
            ld_fg_give_up("there is no second depth buffer for its UI");
            return;
        }
        second = dsv_handle(DSV_AGAIN_BASE + depthSlot - 1u);
        depthStencil = &second;
    }
    if (targetCount != 1u)
    {
        ld_fg_give_up("its UI is drawn into several buffers at once");
        return;
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE made = rtv_handle(RTV_FG_MADE);
    g.list->lpVtbl->OMSetRenderTargets(g.list, 1, &made, FALSE, depthStencil);
    if (indexed)
    {
        g.list->lpVtbl->DrawIndexedInstanced(g.list, vertexCount, 1, 0, 0, 0);
    }
    else
    {
        g.list->lpVtbl->DrawInstanced(g.list, vertexCount, 1, 0, 0);
    }
}

/* Something other than a draw wrote into surface `target`, a clear or a copy
 * from another surface: the made picture does not have that. */
static void ld_fg_overwritten(u32 target)
{
    if (ld_fg_making() && g_ld_fg.madeFrame == g_ld_frames && g_ld_fg.madeTarget == target)
    {
        g_ld_fg.madeFrame = UINT32_MAX;
        g_ld_fg.alone = LD_FG_OVERWRITTEN;
    }
}

/* ---------------------------------------------------------------------------
 * Showing the pictures: the thread
 * -----------------------------------------------------------------------*/
static double ld_fg_seconds(LONGLONG ticks)
{
    static double perTick = 0.0;
    if (perTick == 0.0)
    {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        perTick = 1.0 / (double)frequency.QuadPart;
    }
    return (double)ticks * perTick;
}

static double ld_fg_now(void)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return ld_fg_seconds(now.QuadPart);
}

static void ld_fg_wait_fence(ID3D12Fence* fence, u64 value)
{
    if (value && fence->lpVtbl->GetCompletedValue(fence) < value &&
        SUCCEEDED(fence->lpVtbl->SetEventOnCompletion(fence, value, g_ld_fg.fenceEvent)))
    {
        WaitForSingleObject(g_ld_fg.fenceEvent, 5000);
    }
}

/* Until `time` (ld_fg_now). A timer wakes up to half a millisecond late, so the
 * last bit is spent awake. */
static void ld_fg_wait_until(double time)
{
    const double asleep = time - ld_fg_now() - 0.0008;
    if (asleep > 0.0002 && g_ld_fg.timer)
    {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(asleep * 1.0e7);
        if (SetWaitableTimer(g_ld_fg.timer, &due, 0, NULL, NULL, FALSE))
        {
            WaitForSingleObject(g_ld_fg.timer, 200);
        }
    }
    while (ld_fg_now() < time)
    {
        YieldProcessor();
    }
}

/* Tells Reflex how far apart frames may start: no limit for the ones that come
 * at their own pace. They do not wait for it at their start, and it would hold
 * them in Present instead. */
static void ld_fg_set_limit(void)
{
    const ld_fg_state* fg = &g_ld_fg;
    const double apart = fg->follows ? rsx_free_interval(&fg->free) : rsx_pace_interval(&fg->pace);
    rsx_reflex_set(1, fg->paceFree ? 0u : (u32)(apart * 1.0e6 + 0.5));
}

/* Copies one picture to the screen. `interval`: how many refreshes after the
 * one before, 0 for as soon as possible; `time`: exactly then instead, if it is
 * not 0; `first`: it is the first of a frame of the game; `flip` and `ahead`,
 * for the [delay] line: that frame's number, and how many seconds before the
 * frame itself this one goes up (after it: less than 0). */
static void ld_fg_show(ID3D12Resource* picture, u32 interval, double time, int first, u32 flip, double ahead)
{
    ld_fg_state* fg = &g_ld_fg;
    WaitForSingleObject(fg->latency, 1000);
    const u32 bufferIndex = g.swap->lpVtbl->GetCurrentBackBufferIndex(g.swap);
    ID3D12Resource* backBuffer = g.backbuf[bufferIndex];
    const u32 listIndex = fg->presents++ % LD_FG_LISTS;
    ld_fg_wait_fence(fg->fence, fg->allocatorFence[listIndex]);
    fg->allocators[listIndex]->lpVtbl->Reset(fg->allocators[listIndex]);
    fg->list->lpVtbl->Reset(fg->list, fg->allocators[listIndex], NULL);
    D3D12_RESOURCE_BARRIER barrier;
    ld_dlss_barrier(&barrier, backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
    fg->list->lpVtbl->ResourceBarrier(fg->list, 1, &barrier);
    fg->list->lpVtbl->CopyResource(fg->list, backBuffer, picture);   /* from COMMON: a read needs no barrier */
    ld_dlss_barrier(&barrier, backBuffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    fg->list->lpVtbl->ResourceBarrier(fg->list, 1, &barrier);
    HRESULT result = fg->list->lpVtbl->Close(fg->list);
    if (SUCCEEDED(result))
    {
        ID3D12CommandList* lists[] = {(ID3D12CommandList*)fg->list};
        fg->queue->lpVtbl->ExecuteCommandLists(fg->queue, 1, lists);
        fg->allocatorFence[listIndex] = ++fg->fenceValue;
        fg->queue->lpVtbl->Signal(fg->queue, fg->fence, fg->fenceValue);
        if (time > 0.0)
        {
            /* The copy first: it may have to wait for what the renderer draws. */
            ld_fg_wait_fence(fg->fence, fg->fenceValue);
            ld_fg_wait_until(time);
        }
        const double presentedAt = ld_fg_now();
        result = g.swap->lpVtbl->Present(g.swap, interval ? interval : 1u, 0);
        UINT number = 0;
        if (!interval)
        {
            rsx_pace_pause(&fg->pace);
        }
        else if (SUCCEEDED(result) && SUCCEEDED(g.swap->lpVtbl->GetLastPresentCount(g.swap, &number)))
        {
            rsx_pace_presented(&fg->pace, number, interval, first, presentedAt);
        }
    }
    if (FAILED(result))
    {
        InterlockedExchange(&fg->failure, (LONG)result);
        return;
    }
    fg->statPictures += first || fg->pictures == 2u;
    ld_note_delay(flip, ahead, fg->follows || time > 0.0 ? 0.0 : fg->pace.refresh);
    DXGI_FRAME_STATISTICS statistics;
    if (FAILED(g.swap->lpVtbl->GetFrameStatistics(g.swap, &statistics)))
    {
        return;
    }
    const double wentUp = ld_fg_seconds(statistics.SyncQPCTime.QuadPart);
    if (time <= 0.0)
    {
        if (rsx_pace_seen(&fg->pace, statistics.PresentCount, statistics.PresentRefreshCount, statistics.SyncRefreshCount,
                          wentUp) &&
            !fg->paceFree)
        {
            ld_fg_set_limit();
        }
        fg->statSeen = 0;
    }
    else if (statistics.SyncRefreshCount != fg->statSeen)
    {
        /* The refreshes themselves: which picture went up with which of them
         * is not to be relied on with G-SYNC (ld_note_delay). There is one for
         * every picture. */
        if (fg->statSeen && statistics.SyncRefreshCount == fg->statSeen + 1u)
        {
            const double gap = wentUp - fg->statSeenAt;
            const double even = fg->free.step / (double)fg->pictures;
            fg->statGaps++;
            fg->statGapSum += gap;
            fg->statUneven += gap > even + 0.001 || gap < even - 0.001;
            fg->statLongest = gap > fg->statLongest ? gap : fg->statLongest;
        }
        fg->statSeen = statistics.SyncRefreshCount;
        fg->statSeenAt = wentUp;
    }
}

/* A few times a second: whether the display follows the pictures now. It does
 * with G-SYNC on, for a window that is in front and goes straight to the
 * screen, so that comes and goes. Two answers in a row count. */
static void ld_fg_look_at_display(void)
{
    ld_fg_state* fg = &g_ld_fg;
    const double now = ld_fg_now();
    if (now < fg->lookAt)
    {
        return;
    }
    fg->lookAt = now + 0.2;
    static int forced = -2;
    if (forced == -2)
    {
        const char* text = getenv("LD_FRAMEGEN_VRR");    /* a test: 1 or 0, whatever the driver says */
        forced = text && *text ? atoi(text) : -1;
    }
    rsx_reflex_look(&fg->display);
    const LONG follows = forced >= 0 ? forced != 0 : fg->display.variableRefresh != 0;
    if (follows == fg->follows)
    {
        fg->looksOther = 0;
    }
    else if (++fg->looksOther >= 2u)
    {
        InterlockedExchange(&fg->follows, follows);
        fg->looksOther = 0;
        fg->freeApart = 0;                /* both ways of timing start over */
        fg->paceHold = -1;
    }
}

/* Shows a frame, finished by now, while the display follows the pictures. */
static void ld_fg_show_free(const ld_fg_slot* slot)
{
    ld_fg_state* fg = &g_ld_fg;
    if (slot->apart != fg->freeApart)
    {
        const LONG rate = InterlockedCompareExchange(&fg->refreshRate, 0, 0);
        rsx_free_begin(&fg->free, 1000.0 / (double)rate, 1.0e-9 * (double)slot->apart, fg->pictures);
        fg->freeApart = slot->apart;
        fg->paceFree = -1;                /* the limit is another one */
    }
    if (fg->paceFree != !slot->steady)
    {
        fg->paceFree = !slot->steady;
        ld_fg_set_limit();
    }
    const ld_fg_slot* next = &fg->slots[(fg->showing + 1u) % LD_FG_SLOTS];
    const int behind = InterlockedCompareExchange(&fg->waiting, 0, 0) > 1 &&
                       g.fence->lpVtbl->GetCompletedValue(g.fence) >= next->finished;
    double madeAt = 0.0;
    const double ownAt = rsx_free_next(&fg->free, ld_fg_now(), slot->made, behind, &madeAt);
    if (madeAt > 0.0)
    {
        ld_fg_show(slot->pictures[1], 1u, madeAt, 1, slot->frame, ownAt - madeAt);
    }
    ld_fg_show(slot->pictures[0], 1u, ownAt, madeAt <= 0.0, slot->frame, 0.0);
}

static void ld_fg_log(void)
{
    ld_fg_state* fg = &g_ld_fg;
    const u64 now = gcm_perf_now_ns();
    const double seconds = (double)(now - fg->statSince) / 1.0e9;
    if (seconds < 1.0)
    {
        return;
    }
    InterlockedExchange(&fg->statShownRate, (LONG)(10.0 * (double)fg->statPictures / seconds + 0.5));
    static u32 looks = 0;
    if (seconds < 100.0 && ++looks % 10u == 0u)
    {
        rsx_reflex_report report;
        const int measured = rsx_reflex_measure(&report);
        char evenness[200];
        if (fg->follows)
        {
            snprintf(evenness, sizeof(evenness),
                     "G-SYNC, refreshes %.2f ms apart (%.2f at most), %u of %u more than 1 ms off",
                     fg->statGaps ? 1000.0 * fg->statGapSum / (double)fg->statGaps : 0.0, 1000.0 * fg->statLongest,
                     fg->statUneven, fg->statGaps);
        }
        else
        {
            snprintf(evenness, sizeof(evenness),
                     "%u of %u refreshes repeated a picture; they wait %.1f ms for the screen (%.1f was too late), display "
                     "%.3f Hz",
                     fg->pace.repeated, fg->pace.shown, 1000.0 * fg->pace.waited, 1000.0 * fg->pace.tooLate,
                     fg->pace.refresh > 0.0 ? 1.0 / fg->pace.refresh : 0.0);
        }
        fg->statGaps = 0;
        fg->statUneven = 0;
        fg->statGapSum = 0.0;
        fg->statLongest = 0.0;
        char reasons[160] = "";
        int length = 0;
        for (u32 reason = 0; reason < LD_FG_REASONS; reason++)
        {
            const LONG count = InterlockedExchange(&fg->statReasons[reason], 0);
            if (count)
            {
                length += snprintf(reasons + length, sizeof(reasons) - (size_t)length, "%s%s %ld", length ? ", " : " (",
                                   k_ld_fg_reasons[reason], (long)count);
            }
        }
        const long made = (long)InterlockedExchange(&fg->statMade, 0);
        const long alone = (long)InterlockedExchange(&fg->statAlone, 0);
        char shown[240];
        if (fg->pictures == 2u)
        {
            snprintf(shown, sizeof(shown), "[framegen] %.1f pictures a second; %ld frames with a made one, %ld alone%s%s",
                     (double)fg->statPictures / seconds, made, alone, reasons, length ? ")" : "");
        }
        else
        {
            snprintf(shown, sizeof(shown), "[limiter] %.1f frames a second", (double)fg->statPictures / seconds);
        }
        fprintf(stderr, "%s; %s; Reflex %s%s%s", shown, evenness, fg->display.on ? "on" : "off",
                fg->display.directFlip ? ", direct flip" : "", fg->display.variableRefresh ? ", variable refresh" : "");
        if (measured)
        {
            fprintf(stderr, "; from a frame's start to its picture %.1f ms, card busy %.1f ms",
                    (double)report.startToFinished, (double)report.cardBusy);
        }
        fputc('\n', stderr);
        fg->pace.repeated = 0;
        fg->pace.shown = 0;
    }
    fg->statPictures = 0;
    fg->statSince = now;
}

static DWORD WINAPI ld_fg_show_thread(LPVOID unused)
{
    (void)unused;
    ld_fg_state* fg = &g_ld_fg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    for (;;)
    {
        WaitForSingleObject(fg->handed, INFINITE);
        if (InterlockedCompareExchange(&fg->stop, 0, 0))
        {
            return 0;
        }
        const LONG rate = InterlockedCompareExchange(&fg->refreshRate, 0, 0);
        ld_fg_slot* slot = &fg->slots[fg->showing];
        const LONG hold = slot->hold;
        ld_fg_look_at_display();
        const int free = fg->follows && hold && slot->apart;
        const int again = !free && hold && (hold != fg->paceHold || rate != fg->paceRate);
        if (again)
        {
            /* How early pictures have to come is the display's affair: with
             * only the hold changed that is still right. */
            const double tooLate = fg->paceHold > 0 && rate == fg->paceRate ? fg->pace.tooLate : 0.0;
            const double tooLateAt = fg->pace.tooLateAt;
            rsx_pace_begin(&fg->pace, 1000.0 / (double)rate, (u32)hold, fg->pictures);
            fg->pace.tooLate = tooLate;
            fg->pace.tooLateAt = tooLateAt;
            fg->paceHold = hold;
            fg->paceRate = rate;
        }
        if (!free && (again || fg->paceFree != !slot->steady))
        {
            fg->paceFree = !slot->steady;
            ld_fg_set_limit();
        }
        ld_fg_wait_fence(g.fence, slot->finished);
        /* One that is shown as it comes is left out when the next is here
         * already: a display that takes no more of them than the game makes
         * would never work off what has piled up. */
        const int passed = !hold && InterlockedCompareExchange(&fg->waiting, 0, 0) > 1;
        if (!passed && !InterlockedCompareExchange(&fg->failure, 0, 0))
        {
            if (free)
            {
                ld_fg_show_free(slot);
            }
            else if (slot->made && hold)
            {
                ld_fg_show(slot->pictures[1], (u32)hold, 0.0, 1, slot->frame, (double)hold * fg->pace.refresh);
                ld_fg_show(slot->pictures[0], (u32)hold, 0.0, 0, slot->frame, 0.0);
            }
            else
            {
                /* An interval is 4 refreshes at most: one that stays longer is
                 * presented again for the rest. */
                u32 rest = slot->steady ? fg->pictures * (u32)hold : 0u;
                u32 gone = 0;
                u32 parts = rest > 4u ? (rest + 3u) / 4u : 1u;
                int first = 1;
                do
                {
                    const u32 part = (rest + parts - 1u) / parts;
                    ld_fg_show(slot->pictures[0], part, 0.0, first, slot->frame, -(double)gone * fg->pace.refresh);
                    gone += first ? 0u : part;
                    first = 0;
                    rest -= part;
                } while (--parts);
            }
        }
        slot->taken = fg->fenceValue;
        fg->showing = (fg->showing + 1u) % LD_FG_SLOTS;
        ld_fg_log();
        InterlockedDecrement(&fg->waiting);
        SetEvent(fg->returned);
    }
}

/* ---------------------------------------------------------------------------
 * Handing frames over
 * -----------------------------------------------------------------------*/

/* Waits until at most `count` slots are still with the thread. This is the
 * window's thread, and DXGI may send the window a message while the other one
 * is in Present: those are answered meanwhile, or both would wait for ever. */
static void ld_fg_wait_waiting(LONG count)
{
    ld_fg_state* fg = &g_ld_fg;
    while (InterlockedCompareExchange(&fg->waiting, 0, 0) > count && !InterlockedCompareExchange(&fg->stop, 0, 0))
    {
        /* Looked for every time: a message that comes together with the event
         * is not reported again. */
        MsgWaitForMultipleObjectsEx(1, &fg->returned, 100, QS_SENDMESSAGE, 0);
        MSG message;
        PeekMessageW(&message, NULL, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
    }
}

static void ld_fg_end_thread(DWORD milliseconds);

/* Everything handed over has been shown and its queue is empty: the swap
 * chain and the slots may be changed. The pace starts over after that, as
 * Windows may show the window in another way, and is settled anew. */
static void ld_fg_idle(void)
{
    ld_fg_state* fg = &g_ld_fg;
    if (!fg->running)
    {
        return;
    }
    ld_fg_wait_waiting(0);
    fg->paceHold = -1;
    fg->freeApart = 0;
    fg->settleIn = 0;
    if (InterlockedCompareExchange(&fg->stop, 0, 0))
    {
        ld_fg_end_thread(5000);           /* told to end by another one, and maybe still in the middle of a frame */
    }
    fg->fenceValue++;
    fg->queue->lpVtbl->Signal(fg->queue, fg->fence, fg->fenceValue);
    ld_fg_wait_fence(fg->fence, fg->fenceValue);
}

static void ld_fg_release_slots(void)
{
    ld_fg_state* fg = &g_ld_fg;
    for (u32 slotIndex = 0; slotIndex < LD_FG_SLOTS; slotIndex++)
    {
        for (u32 which = 0; which < 2; which++)
        {
            ld_dlss_release(fg->slots[slotIndex].pictures[which]);
            fg->slots[slotIndex].pictures[which] = NULL;
        }
        fg->slots[slotIndex].taken = 0;
    }
    fg->slotWidth = 0;
}

static int ld_fg_make_slots(void)
{
    ld_fg_state* fg = &g_ld_fg;
    for (u32 slotIndex = 0; slotIndex < LD_FG_SLOTS; slotIndex++)
    {
        for (u32 which = 0; which < fg->pictures; which++)
        {
            ID3D12Resource* picture =
                ld_dlss_texture(g.bb_w, g.bb_h, g.bb_fmt, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                D3D12_RESOURCE_STATE_COMMON, which ? L"framegen made, finished" : L"framegen frame, finished");
            fg->slots[slotIndex].pictures[which] = picture;
            if (!picture)
            {
                ld_fg_release_slots();
                return 0;
            }
            g.dev->lpVtbl->CreateRenderTargetView(g.dev, picture, NULL, rtv_handle(RTV_FG_SLOTS + slotIndex * 2u + which));
        }
    }
    fg->slotWidth = g.bb_w;
    fg->slotHeight = g.bb_h;
    fg->slotFormat = g.bb_fmt;
    return 1;
}

static void ld_fg_stop(void);

/* It cannot be started, or go on: not tried again until it is turned off and on.
 * Frame generation for two pictures a frame, Reflex alone for one. `text` is
 * for the menu and may name the picture's width and height. */
static void ld_fg_refuse(u32 pictures, const char* text, u32 width, u32 height)
{
    ld_fg_state* fg = &g_ld_fg;
    if (pictures == 2u)
    {
        fg->refused = 1;
        snprintf(fg->status, sizeof(fg->status), text, width, height);
    }
    else
    {
        fg->limiterRefused = 1;
        snprintf(fg->limiterStatus, sizeof(fg->limiterStatus), text, width, height);
    }
}

/* Where this frame's finished picture goes: one of the slots, or the back
 * buffer when the renderer presents its frames itself. In PRESENT (which is COMMON), to be left
 * there. Returns its render target view's number, with the picture NULL when
 * the renderer has stopped. */
static u32 ld_frame_destination(ID3D12Resource** picture)
{
    ld_fg_state* fg = &g_ld_fg;
    if (fg->running && (fg->slotWidth != g.bb_w || fg->slotHeight != g.bb_h || fg->slotFormat != g.bb_fmt))
    {
        ld_fg_idle();
        ld_flush(LD_FLUSH_PRESENT);
        ld_fg_release_slots();
        if (g.ready && !ld_fg_make_slots())
        {
            ld_fg_stop();
            ld_fg_refuse(fg->pictures, "Stopped: no room on the card for %ux%u", g.bb_w, g.bb_h);
        }
    }
    if (!g.ready)
    {
        *picture = NULL;
        return 0;
    }
    if (!fg->running)
    {
        const u32 bufferIndex = g.swap->lpVtbl->GetCurrentBackBufferIndex(g.swap);
        *picture = g.backbuf[bufferIndex];
        return bufferIndex;
    }
    const u64 waitBegin = gcm_perf_now_ns();
    ld_fg_wait_waiting((LONG)LD_FG_SLOTS - 1);
    g_gcm_perf_swap_ns += gcm_perf_now_ns() - waitBegin;
    const ld_fg_slot* slot = &fg->slots[fg->filling];
    if (slot->taken && fg->fence->lpVtbl->GetCompletedValue(fg->fence) < slot->taken)
    {
        g.queue->lpVtbl->Wait(g.queue, fg->fence, slot->taken);
    }
    *picture = slot->pictures[0];
    return RTV_FG_SLOTS + fg->filling * 2u;
}

/* The frame in the open slot is submitted: to the screen with it. */
static void ld_fg_hand_over(int made)
{
    ld_fg_state* fg = &g_ld_fg;
    const u32 frame = cellGcm_last_flip();
    ld_fg_slot* slot = &fg->slots[fg->filling];
    slot->made = made;
    const int limited = ld_fg_flip_limited(frame);
    slot->hold = ld_fg_hold_of(limited);
    slot->apart = InterlockedCompareExchange(limited ? &fg->apart : &fg->apartElsewhere, 0, 0);
    slot->steady = slot->hold != 0 && rsx_live_draw_frame_paced();
    slot->frame = frame;
    slot->finished = g.fence_value;
    InterlockedIncrement(made ? &fg->statMade : &fg->statAlone);
    if (!made)
    {
        InterlockedIncrement(&fg->statReasons[fg->alone]);
    }
    fg->alone = LD_FG_NO_SCENE;
    rsx_reflex_mark(frame, RSX_REFLEX_DRAW_END);
    rsx_reflex_mark(frame, RSX_REFLEX_PRESENT_START);
    fg->filling = (fg->filling + 1u) % LD_FG_SLOTS;
    InterlockedIncrement(&fg->waiting);
    ReleaseSemaphore(fg->handed, 1, NULL);
    rsx_reflex_mark(frame, RSX_REFLEX_PRESENT_END);
}

/* Reflex wants to know when a frame's first Direct3D call is made. */
static void ld_fg_note_drawing(void)
{
    if (g_ld_fg.running && !g_ld_fg.drawing)
    {
        g_ld_fg.drawing = 1;
        rsx_reflex_mark(cellGcm_last_flip() + 1u, RSX_REFLEX_DRAW_START);
    }
}

/* ---------------------------------------------------------------------------
 * Starting and stopping
 * -----------------------------------------------------------------------*/

/* What Windows says of the display named `deviceName`, in Hz, or 0. */
static double ld_fg_exact_rate(const WCHAR* deviceName)
{
    UINT32 pathCount = 0;
    UINT32 modeCount = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS || !pathCount)
    {
        return 0.0;
    }
    DISPLAYCONFIG_PATH_INFO* paths = (DISPLAYCONFIG_PATH_INFO*)calloc(pathCount, sizeof(*paths));
    DISPLAYCONFIG_MODE_INFO* modes = (DISPLAYCONFIG_MODE_INFO*)calloc(modeCount ? modeCount : 1u, sizeof(*modes));
    double rate = 0.0;
    if (paths && modes &&
        QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths, &modeCount, modes, NULL) == ERROR_SUCCESS)
    {
        for (UINT32 pathIndex = 0; pathIndex < pathCount && rate == 0.0; pathIndex++)
        {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME source;
            memset(&source, 0, sizeof(source));
            source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            source.header.size = sizeof(source);
            source.header.adapterId = paths[pathIndex].sourceInfo.adapterId;
            source.header.id = paths[pathIndex].sourceInfo.id;
            const DISPLAYCONFIG_RATIONAL refresh = paths[pathIndex].targetInfo.refreshRate;
            if (DisplayConfigGetDeviceInfo(&source.header) == ERROR_SUCCESS &&
                wcscmp(source.viewGdiDeviceName, deviceName) == 0 && refresh.Denominator)
            {
                rate = (double)refresh.Numerator / (double)refresh.Denominator;
            }
        }
    }
    free(paths);
    free(modes);
    return rate;
}

/* The display the window is on, in thousandths of a Hz. Its mode has a whole
 * number only (119 for 119.88), so when that changes the exact one is asked
 * for. */
static LONG ld_fg_display_rate(void)
{
    static LONG pretended = -1;
    static WCHAR device[CCHDEVICENAME] = L"";
    static DWORD whole = 0;
    static LONG rate = 60000;
    if (pretended < 0)
    {
        const char* text = getenv("LD_FRAMEGEN_HZ");       /* a test: as if it were this many */
        pretended = text && *text ? (LONG)(1000.0 * atof(text) + 0.5) : 0;
    }
    if (pretended > 0)
    {
        return pretended;
    }
    MONITORINFOEXW monitor;
    memset(&monitor, 0, sizeof(monitor));
    monitor.cbSize = sizeof(monitor);
    DEVMODEW mode;
    memset(&mode, 0, sizeof(mode));
    mode.dmSize = sizeof(mode);
    if (GetMonitorInfoW(MonitorFromWindow(g.window, MONITOR_DEFAULTTONEAREST), (MONITORINFO*)&monitor) &&
        EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1u &&
        (mode.dmDisplayFrequency != whole || wcscmp(monitor.szDevice, device) != 0))
    {
        whole = mode.dmDisplayFrequency;
        wcscpy(device, monitor.szDevice);
        const double exact = ld_fg_exact_rate(device);
        rate = exact > (double)whole - 1.0 && exact < (double)whole + 1.0 ? (LONG)(1000.0 * exact + 0.5)
                                                                          : (LONG)whole * 1000;
    }
    return rate;
}

/* How many refreshes of a display with `rate` of them a second each picture
 * stays, with `pictures` of them for every frame, for the frame rate asked for
 * (0: as fast as it goes, which with two is taken to be 91-99, as in Doolin's
 * streets on a fast PC). 60 frames, two pictures and 120 Hz: one. The game then
 * runs at the rate over them all, which is not always just what was asked for.
 * Somewhat faster will do (165 Hz: 82 frames for 60, with two), though hardly
 * where the original's 30 was asked for or a frame has one picture, and if there
 * is no such pace somewhat slower (200 Hz: 50). Otherwise 0: so many pictures a
 * frame do not fit there. */
#define LD_FG_LONGEST_HOLD 24             /* refreshes, for a frame's only picture: 30 a second at 720 Hz */
static LONG ld_fg_hold_for(double rate, LONG wanted, u32 pictures)
{
    if (wanted <= 0 && pictures == 1u)
    {
        return 1;
    }
    const double asked = wanted > 0 ? (double)wanted : 100.0;
    const double most = wanted <= 0 ? 100.5 : asked * (wanted <= 30 || pictures == 1u ? 1.26 : 1.51);
    const double least = wanted <= 0 ? 45.0 : asked * (wanted <= 30 ? 0.9 : 0.74);
    LONG slower = 0;
    /* From the slowest pace. */
    for (LONG hold = pictures == 1u ? LD_FG_LONGEST_HOLD : 4; hold >= 1; hold--)
    {
        const double frames = rate / (double)((LONG)pictures * hold);
        if (frames > most)
        {
            break;
        }
        if (frames >= 0.95 * asked)
        {
            return hold;
        }
        if (frames >= least)
        {
            slower = hold;
        }
    }
    return slower;
}

/* Settles the pace from the display and the settings, for the thread and the
 * status line. Returns 0 when frames cannot be shown as so many pictures now. */
static LONG ld_fg_settle_pace(u32 pictures)
{
    ld_fg_state* fg = &g_ld_fg;
    const LONG wanted = InterlockedCompareExchange(&g_ld_wanted_rate, 0, 0);
    const LONG thousandths = ld_fg_display_rate();
    const double rate = (double)thousandths / 1000.0;
    if (pictures == 2u && g_ld_hdr_frame_active && !ld_float_targets_active())
    {
        /* The 8-bit picture stretched to HDR: see rsx_live_draw_present. */
        snprintf(fg->status, sizeof(fg->status), "Waiting: HDR was turned on while the game runs. Start it again for both");
        return 0;
    }
    const LONG hold = ld_fg_hold_for(rate, wanted, pictures);
    if (!hold)
    {
        if (pictures == 1u)
        {
            snprintf(fg->limiterStatus, sizeof(fg->limiterStatus),
                     "Waiting: %ld frames a second do not go evenly into this display's %.0f Hz", (long)wanted, rate);
        }
        else if (wanted > 0)
        {
            snprintf(fg->status, sizeof(fg->status),
                     "Waiting: two pictures from each of %ld frames a second do not fit this display's %.0f Hz", (long)wanted,
                     rate);
        }
        else
        {
            snprintf(fg->status, sizeof(fg->status),
                     "Waiting: this display shows %.0f pictures a second, too few for two from each frame", rate);
        }
        return 0;
    }
    InterlockedExchange(&fg->refreshRate, thousandths);
    InterlockedExchange(&fg->hold, hold);
    const int follows = fg->running && InterlockedCompareExchange(&fg->follows, 0, 0) != 0;
    LONG elsewhere = wanted > 0 && wanted < 60 ? ld_fg_hold_for(rate, 60, pictures) : hold;
    if (pictures == 1u && wanted > 0 && !follows && elsewhere && fabs(rate / (double)elsewhere - 60.0) > 1.0)
    {
        elsewhere = 0;                    /* those loops count on 60: they keep the pace they have by themselves */
    }
    InterlockedExchange(&fg->holdElsewhere, elsewhere);
    const double apart = rsx_free_apart(1.0 / rate, (int32_t)wanted, pictures);
    InterlockedExchange(&fg->apart, (LONG)(1.0e9 * apart + 0.5));
    InterlockedExchange(
        &fg->apartElsewhere,
        (LONG)(1.0e9 * (wanted > 0 && wanted < 60 ? rsx_free_apart(1.0 / rate, 60, pictures) : apart) + 0.5));
    const double shown = follows ? 1.0 / apart : rate / (double)hold;
    if (pictures == 2u)
    {
        snprintf(fg->status, sizeof(fg->status), "%.0f frames a second shown as %.0f%s", 0.5 * shown, shown,
                 follows ? " (G-SYNC)" : "");
    }
    else
    {
        snprintf(fg->limiterStatus, sizeof(fg->limiterStatus), "%s%.0f frames a second%s", wanted > 0 ? "" : "Up to ", shown,
                 follows ? " (G-SYNC)" : "");
    }
    return hold;
}

static void ld_fg_release_pictures(void)
{
    ld_fg_state* fg = &g_ld_fg;
    rsx_dlss_between_release();
    fg->feature = 0;
    void** const objects[6] = {(void**)&fg->input, (void**)&fg->output, (void**)&fg->made,
                               (void**)&fg->encodePipeline, (void**)&fg->decodePipeline, (void**)&fg->overlayPipeline};
    for (u32 index = 0; index < 6; index++)
    {
        ld_dlss_release(*objects[index]);
        *objects[index] = NULL;
    }
    for (u32 depthIndex = 0; depthIndex < g.n_zdepths; depthIndex++)
    {
        zdepth_t* depth = &g.zdepths[depthIndex];
        ld_dlss_release(depth->again);
        depth->again = NULL;
        depth->again_same = 0;
    }
}

static int ld_fg_make_pictures(void)
{
    ld_fg_state* fg = &g_ld_fg;
    const D3D12_RESOURCE_FLAGS writable = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    fg->width = g_ld_dlss.outputWidth;
    fg->height = g_ld_dlss.outputHeight;
    fg->format = ld_float_targets_active() ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    fg->encodePipeline = ld_fg_compute_pipeline(k_ld_fg_encode_hlsl);
    fg->decodePipeline = ld_fg_compute_pipeline(k_ld_fg_decode_hlsl);
    fg->overlayPipeline = ld_fg_overlay_pipeline();
    fg->input = ld_dlss_texture(fg->width, fg->height, DXGI_FORMAT_R10G10B10A2_UNORM, writable,
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"framegen in");
    fg->output = ld_dlss_texture(fg->width, fg->height, DXGI_FORMAT_R10G10B10A2_UNORM, writable,
                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"framegen out");
    fg->made = ld_dlss_texture(fg->width, fg->height, fg->format, writable | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                               D3D12_RESOURCE_STATE_RENDER_TARGET, L"framegen made");
    if (!fg->encodePipeline || !fg->decodePipeline || !fg->overlayPipeline || !fg->input || !fg->output || !fg->made ||
        !rsx_dlss_between_create(g.list, fg->width, fg->height, g.dlss_w, g.dlss_h, (u32)DXGI_FORMAT_R10G10B10A2_UNORM))
    {
        return 0;
    }
    srv_write(SRV_FG_INPUT, fg->input);
    srv_write(SRV_FG_OUTPUT, fg->output);
    srv_write(SRV_FG_MADE, fg->made);
    ld_dlss_uav_write(UAV_FG_INPUT, fg->input);
    ld_dlss_uav_write(UAV_FG_MADE, fg->made);
    g.dev->lpVtbl->CreateRenderTargetView(g.dev, fg->made, NULL, rtv_handle(RTV_FG_MADE));
    fg->feature = 1;
    fg->trouble = NULL;
    fg->triedFrame = g_ld_frames;         /* this frame's UI is drawn already */
    fg->madeFrame = UINT32_MAX;
    fg->lastRun = 0;
    return 1;
}

static int ld_fg_make_queue(void)
{
    ld_fg_state* fg = &g_ld_fg;
    D3D12_COMMAND_QUEUE_DESC description;
    memset(&description, 0, sizeof(description));
    description.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    int made = SUCCEEDED(g.dev->lpVtbl->CreateCommandQueue(g.dev, &description, &IID_ID3D12CommandQueue,
                                                           (void**)&fg->queue)) &&
               SUCCEEDED(g.dev->lpVtbl->CreateFence(g.dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence,
                                                    (void**)&fg->fence));
    for (u32 listIndex = 0; made && listIndex < LD_FG_LISTS; listIndex++)
    {
        made = SUCCEEDED(g.dev->lpVtbl->CreateCommandAllocator(g.dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                               &IID_ID3D12CommandAllocator,
                                                               (void**)&fg->allocators[listIndex]));
    }
    made = made && SUCCEEDED(g.dev->lpVtbl->CreateCommandList(g.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, fg->allocators[0],
                                                              NULL, &IID_ID3D12GraphicsCommandList, (void**)&fg->list));
    if (made)
    {
        fg->list->lpVtbl->Close(fg->list);
        fg->queue->lpVtbl->SetName(fg->queue, L"framegen display queue");
        fg->list->lpVtbl->SetName(fg->list, L"framegen display list");
    }
    fg->fenceEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
    fg->returned = CreateEventW(NULL, FALSE, FALSE, NULL);
    /* One that is a millisecond late at times is better than none (before Windows 10 1803). */
    fg->timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    fg->timer = fg->timer ? fg->timer : CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
    fg->handed = CreateSemaphoreW(NULL, 0, LD_FG_SLOTS + 1, NULL);
    return made && fg->fenceEvent && fg->returned && fg->handed;
}

static void ld_fg_release_queue(void)
{
    ld_fg_state* fg = &g_ld_fg;
    ld_dlss_release(fg->list);
    fg->list = NULL;
    for (u32 listIndex = 0; listIndex < LD_FG_LISTS; listIndex++)
    {
        ld_dlss_release(fg->allocators[listIndex]);
        fg->allocators[listIndex] = NULL;
        fg->allocatorFence[listIndex] = 0;
    }
    ld_dlss_release(fg->fence);
    ld_dlss_release(fg->queue);
    fg->fence = NULL;
    fg->queue = NULL;
    fg->fenceValue = 0;
    HANDLE* const handles[6] = {&fg->fenceEvent, &fg->returned, &fg->handed, &fg->latency, &fg->thread, &fg->timer};
    for (u32 index = 0; index < 6; index++)
    {
        if (*handles[index])
        {
            CloseHandle(*handles[index]);
            *handles[index] = NULL;
        }
    }
}

/* Ends the thread; what it was handed is not shown any more. */
static void ld_fg_end_thread(DWORD milliseconds)
{
    ld_fg_state* fg = &g_ld_fg;
    if (!fg->thread)
    {
        return;
    }
    if (!InterlockedExchange(&fg->stop, 1))
    {
        ReleaseSemaphore(fg->handed, 1, NULL);
    }
    const ULONGLONG until = GetTickCount64() + milliseconds;
    while (fg->thread && GetTickCount64() < until)
    {
        if (MsgWaitForMultipleObjectsEx(1, &fg->thread, 50, QS_SENDMESSAGE, 0) == WAIT_OBJECT_0)
        {
            return;
        }
        MSG message;
        PeekMessageW(&message, NULL, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
    }
}

static int ld_swap_chain_make(ID3D12CommandQueue* queue, u32 buffers, u32 flags);

/* Back to the renderer presenting its own frames. */
static void ld_fg_stop(void)
{
    ld_fg_state* fg = &g_ld_fg;
    if (!fg->running)
    {
        return;
    }
    ld_fg_idle();
    ld_flush(LD_FLUSH_PRESENT);
    ld_fg_end_thread(5000);
    fg->running = 0;
    InterlockedExchange(&g_ld_frames_paced, 0);
    rsx_reflex_stop();
    ld_fg_release_slots();
    if (fg->pictures == 2u)
    {
        ld_fg_release_pictures();
    }
    if (g.ready && !ld_swap_chain_make(g.queue, LD_OWN_BACK_BUFFERS, 0))
    {
        fprintf(stderr, "[framegen] the window's own swap chain could not be made again\n");
        g.ready = 0;
    }
    ld_fg_release_queue();
}

/* Whether DLSS can make pictures here. If not, `reason` says why. */
static int ld_fg_available(char* reason, size_t size)
{
    /* Without the game's own file the driver may offer another version of it,
     * which starts and then fails at the first picture. */
    wchar_t library[MAX_PATH] = L"";
    const DWORD length = GetModuleFileNameW(NULL, library, MAX_PATH);
    wchar_t* name = length && length < MAX_PATH ? wcsrchr(library, L'\\') : NULL;
    const int there = name && (size_t)(name - library) + 18u < MAX_PATH && wcscpy(name + 1, L"nvngx_dlssg.dll") &&
                      GetFileAttributesW(library) != INVALID_FILE_ATTRIBUTES;
    if (!there)
    {
        snprintf(reason, size, "nvngx_dlssg.dll is not beside the game");
    }
    else if (!g.hwnd)
    {
        snprintf(reason, size, "the display pass is missing");
    }
    return there && g.hwnd && rsx_dlss_between_available(reason, size);
}

/* The pace has been settled for that many pictures a frame. */
static void ld_fg_start(u32 pictures)
{
    ld_fg_state* fg = &g_ld_fg;
    char reason[160] = "";
    fg->pictures = pictures;
    fg->feature = 0;
    fg->trouble = NULL;
    fg->triedFrame = g_ld_frames;
    fg->madeFrame = UINT32_MAX;
    if (pictures == 2u && !ld_fg_available(reason, sizeof(reason)))
    {
        fg->refused = 1;
        snprintf(fg->status, sizeof(fg->status), "Not available: %s", reason);
        return;
    }
    const int limiter = rsx_reflex_start(g.dev);
    if (pictures == 1u && !limiter)
    {
        ld_fg_refuse(1u, "Not available: this PC's graphics driver does not have it", 0, 0);
        return;
    }
    const int ready = pictures == 1u || ld_fg_make_pictures();
    /* Runs what NGX recorded, and nothing may still use the swap chain. */
    ld_flush(LD_FLUSH_PRESENT);
    if (!g.ready)
    {
        return;
    }
    int made = ready && ld_fg_make_queue() && ld_fg_make_slots();
    int replaced = 0;
    if (made)
    {
        replaced = 1;
        made = ld_swap_chain_make(fg->queue, LD_FG_BACK_BUFFERS, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) &&
               SUCCEEDED(g.swap->lpVtbl->SetMaximumFrameLatency(g.swap, LD_FG_QUEUED));
        fg->latency = made ? g.swap->lpVtbl->GetFrameLatencyWaitableObject(g.swap) : NULL;
        made = made && fg->latency;
    }
    if (made)
    {
        InterlockedExchange(&fg->waiting, 0);
        InterlockedExchange(&fg->stop, 0);
        InterlockedExchange(&fg->failure, 0);
        fg->filling = 0;
        fg->showing = 0;
        fg->presents = 0;
        fg->paceHold = -1;
        fg->paceFree = 0;
        fg->freeApart = 0;
        fg->follows = 0;
        fg->lookAt = 0.0;
        fg->looksOther = 0;
        fg->statSeen = 0;
        fg->statPictures = 0;
        fg->statMade = 0;
        fg->statAlone = 0;
        memset((void*)fg->statReasons, 0, sizeof(fg->statReasons));
        fg->statSince = gcm_perf_now_ns();
        g_ld_delays = 0;
        InterlockedExchange(&g_ld_shown_after, 0);
        fg->drawing = 1;                  /* this frame's first draw is past */
        fg->thread = CreateThread(NULL, 0, ld_fg_show_thread, NULL, 0, NULL);
        made = fg->thread != NULL;
        if (made)
        {
            static int atExit = 0;
            if (!atExit)
            {
                atExit = 1;               /* the game can end itself, too */
                atexit(rsx_live_draw_stop_display);
            }
            fg->running = 1;
            InterlockedExchange(&g_ld_frames_paced, limiter);
            if (pictures == 2u)
            {
                fprintf(stderr, "[framegen] on: %ux%u, motion at %ux%u; %s\n", fg->width, fg->height, g.dlss_w, g.dlss_h,
                        limiter ? "NVIDIA Reflex limits the frame rate" : "without Reflex");
            }
            else
            {
                fprintf(stderr, "[limiter] on: NVIDIA Reflex limits the frame rate\n");
            }
            return;
        }
    }
    rsx_reflex_stop();
    ld_fg_refuse(pictures, "Not available: it could not be set up for %ux%u", g.bb_w, g.bb_h);
    ld_fg_release_slots();
    if (pictures == 2u)
    {
        ld_fg_release_pictures();
    }
    if (replaced && !ld_swap_chain_make(g.queue, LD_OWN_BACK_BUFFERS, 0))
    {
        g.ready = 0;
    }
    ld_fg_release_queue();
}

/* On or off, with two pictures a frame or one, as the settings ask and the
 * display allows. Also whether the screen has taken what it was given. */
static void ld_fg_turn(void)
{
    ld_fg_state* fg = &g_ld_fg;
    static LONG forced = -2;
    if (forced == -2)
    {
        const char* text = getenv("LD_FRAMEGEN");   /* 0 or 1, whatever the setting */
        forced = text && *text ? atoi(text) : -1;
    }
    LONG wanted = forced >= 0 ? forced : InterlockedCompareExchange(&g_ld_requested_framegen, 0, 0);
    static u32 toggle = UINT32_MAX;
    if (toggle == UINT32_MAX)
    {
        const char* text = getenv("LD_FRAMEGEN_TOGGLE");   /* a test: on and off every so many frames */
        toggle = text && *text ? (u32)atoi(text) : 0u;
    }
    if (toggle && (g_ld_frames / toggle) % 2u)
    {
        wanted = 0;
    }
    if (fg->running)
    {
        const HRESULT failure = (HRESULT)InterlockedCompareExchange(&fg->failure, 0, 0);
        if (FAILED(failure))
        {
            fprintf(stderr, "[d3d-fail] Present hr=0x%08lX frame=%u (display thread)\n", (unsigned long)failure, g_ld_frames);
            ld_dump_dred("Present", failure);
            g.ready = 0;
            return;
        }
    }
    int making = 0;
    if (!wanted)
    {
        fg->refused = 0;
        snprintf(fg->status, sizeof(fg->status), "Off");
    }
    else if (ld_fg_making() && (!fg->feature || g_ld_dlss.failed))
    {
        fg->refused = 1;
        snprintf(fg->status, sizeof(fg->status), "Stopped: %s",
                 fg->trouble ? fg->trouble : "DLSS failed while the game was running");
    }
    else if (!fg->refused && (!g.dlss_w || g_ld_dlss.failed))
    {
        /* Nothing the game can do about it until it is started again. */
        if (g_ld_dlss.mode != RSX_DLSS_OFF)   /* it was asked for, and says what is wrong */
        {
            snprintf(fg->status, sizeof(fg->status), "Needs DLSS, which is not running. %s", g_ld_dlss.status);
        }
        else
        {
            snprintf(fg->status, sizeof(fg->status),
                     "Needs DLSS: choose DLAA or another of its modes, then start the game again");
        }
    }
    else
    {
        making = !fg->refused;
    }
    /* Where no pictures can be made the limiter that was chosen is still good. */
    int limits = InterlockedCompareExchange(&g_ld_requested_limiter, 0, 0) != RSX_LIMITER_BUILT_IN;
    if (!limits)
    {
        fg->limiterRefused = 0;
    }
    if (limits && !fg->limiterRefused && !g.hwnd)
    {
        ld_fg_refuse(1u, "Not available: the display pass is missing", 0, 0);
    }
    limits = limits && !fg->limiterRefused;
    const u32 asked = (making ? 1u : 0u) | (limits ? 2u : 0u);
    if (fg->settleIn && asked == fg->settledFor)
    {
        fg->settleIn--;
        return;
    }
    fg->settleIn = 60u;
    fg->settledFor = asked;
    const u32 pictures = making && ld_fg_settle_pace(2u) ? 2u : limits && ld_fg_settle_pace(1u) ? 1u : 0u;
    if (fg->running && fg->pictures != pictures)
    {
        ld_fg_stop();
        fg->settleIn = 60u;
    }
    if (pictures && !fg->running && g.ready)
    {
        ld_fg_start(pictures);
    }
}

/* Once a present, before anything is drawn for it. The log gets the menu's
 * status lines whenever they change. */
static void ld_fg_update(void)
{
    static char logged[2][sizeof(g_ld_fg.status)] = {"Off", ""};
    ld_fg_turn();
    ld_warp_update();
    if (strcmp(logged[0], g_ld_fg.status) != 0)
    {
        snprintf(logged[0], sizeof(logged[0]), "%s", g_ld_fg.status);
        fprintf(stderr, "[framegen] %s\n", logged[0]);
    }
    const int reflexAlone = InterlockedCompareExchange(&g_ld_requested_limiter, 0, 0) != RSX_LIMITER_BUILT_IN && !ld_fg_making();
    if (reflexAlone && strcmp(logged[1], g_ld_fg.limiterStatus) != 0)
    {
        snprintf(logged[1], sizeof(logged[1]), "%s", g_ld_fg.limiterStatus);
        fprintf(stderr, "[limiter] NVIDIA Reflex: %s\n", logged[1]);
    }
}

/* ---------------------------------------------------------------------------
 * A frame's last steps, with frame generation: the same for both pictures
 * -----------------------------------------------------------------------*/

/* The engine overlay once, into the HDR passes' layer for it. */
static void ld_fg_draw_overlay(void)
{
    D3D12_RESOURCE_BARRIER barrier;
    ld_dlss_barrier(&barrier, g.hdr_images[1], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
    const float nothing[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    g.list->lpVtbl->ClearRenderTargetView(g.list, rtv_handle(RTV_HDR_BASE + 1), nothing, 0, NULL);
    ld_overlay_then_present_state(g.hdr_images[1], RTV_HDR_BASE + 1, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g_ld_fg.overlayReady = 1;
}

/* From a picture of the game in SRV `source` (width x height, in
 * PIXEL_SHADER_RESOURCE) to what the display takes, in `destination` (COMMON
 * before and after). `toned`: its scene has been through the tone map.
 * Returns 0 when nothing could be drawn. */
static int ld_fg_finish(u32 source, u32 width, u32 height, int toned, ID3D12Resource* destination, u32 view)
{
    ld_fg_state* fg = &g_ld_fg;
    if (!ld_hdr_images_ensure())
    {
        ld_fg_trouble("there was no room on the card for the finished pictures");
        return 0;
    }
    if (!g.ready)
    {
        return 0;
    }
    if (!fg->overlayReady)
    {
        ld_fg_draw_overlay();
    }
    if (g_ld_hdr_frame_active)
    {
        const int drawn = ld_present_pass(source, width, height, g.hdr_images[0], RTV_HDR_BASE, 1);
        if (g.ready)
        {
            g.hdr_picture_toned = toned;
            ld_hdr_compose(destination, view, drawn, source, width, height, 0, 1);
        }
        return g.ready;
    }
    const int drawn = ld_present_pass(source, width, height, destination, view, 1);
    if (!g.ready || !drawn)
    {
        return 0;
    }
    if (g.srv_ring_used >= ld_srv_end())
    {
        ld_flush(LD_FLUSH_DESCRIPTOR_RING);
        if (!g.ready)
        {
            return 0;
        }
        g.srv_ring_used = ld_srv_base();
        g_ld_ring_epoch++;
    }
    u32 slots[SRV_TABLE_SIZE];
    for (u32 slotIndex = 0; slotIndex < SRV_TABLE_SIZE; slotIndex++)
    {
        slots[slotIndex] = SRV_WHITE;
    }
    slots[0] = SRV_HDR_BEFORE_OVERLAY;
    const D3D12_GPU_DESCRIPTOR_HANDLE table = srv_table(slots);
    D3D12_RESOURCE_BARRIER barriers[2];
    if (table.ptr)
    {
        ld_dlss_barrier(&barriers[0], g.hdr_images[1], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        g.list->lpVtbl->ResourceBarrier(g.list, 1, barriers);
        const D3D12_CPU_DESCRIPTOR_HANDLE target = rtv_handle(view);
        const D3D12_VIEWPORT viewport = {0.0f, 0.0f, (float)g.bb_w, (float)g.bb_h, 0.0f, 1.0f};
        const D3D12_RECT scissor = {0, 0, (LONG)g.bb_w, (LONG)g.bb_h};
        ID3D12DescriptorHeap* heaps[] = {g.srv_heap, g.smp_heap};
        g.list->lpVtbl->OMSetRenderTargets(g.list, 1, &target, FALSE, NULL);
        g.list->lpVtbl->RSSetViewports(g.list, 1, &viewport);
        g.list->lpVtbl->RSSetScissorRects(g.list, 1, &scissor);
        g.list->lpVtbl->SetDescriptorHeaps(g.list, 2, heaps);
        g.list->lpVtbl->SetGraphicsRootSignature(g.list, g.present_rootsig);
        g.list->lpVtbl->SetPipelineState(g.list, fg->overlayPipeline);
        g.list->lpVtbl->SetGraphicsRootDescriptorTable(g.list, 1, table);
        g.list->lpVtbl->IASetPrimitiveTopology(g.list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g.list->lpVtbl->DrawInstanced(g.list, 3, 1, 0, 0);
    }
    ld_hdr_dump_finished(destination);
    if (!g.ready)
    {
        return 0;
    }
    u32 count = 0;
    ld_dlss_barrier(&barriers[count++], destination, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    if (table.ptr)
    {
        ld_dlss_barrier(&barriers[count++], g.hdr_images[1], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    }
    g.list->lpVtbl->ResourceBarrier(g.list, count, barriers);
    return 1;
}

/* Diagnostics, LD_FRAMEGEN_DUMP=<dir>: when <dir>\\go appears, the pictures of
 * the next frames (as many as the number in it, 8 by default, 24 at most) are
 * kept at full speed, with the motion DLSS was given, and then written into
 * <dir> as r<number>.{real,made,motion}.raw ("RAW1", width, height, bytes per
 * texel, the rows). Any other way of looking slows the game down, and then
 * things do not move as they do in play. */
#define LD_FG_KEPT 24u
static void ld_fg_record(const ld_fg_slot* slot, int made)
{
    static const char* folder = (const char*)-1;
    static const char* const names[3] = {"real", "made", "motion"};
    static ID3D12Resource* kept[LD_FG_KEPT][3];
    static D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[3];
    static u32 wanted = 0;
    static u32 at = 0;
    if (folder == (const char*)-1)
    {
        folder = getenv("LD_FRAMEGEN_DUMP");
    }
    if (!folder || !*folder)
    {
        return;
    }
    char path[MAX_PATH * 2];
    ID3D12Resource* const sources[3] = {slot->pictures[0], slot->pictures[1], g_ld_dlss.motion};
    int begin = 0;
    if (!wanted)
    {
        snprintf(path, sizeof(path), "%s\\go", folder);
        FILE* gate = fopen(path, "rb");
        if (!gate)
        {
            return;
        }
        char text[16] = "";
        text[fread(text, 1, sizeof(text) - 1u, gate)] = 0;
        fclose(gate);
        remove(path);
        wanted = atoi(text) > 0 ? (u32)atoi(text) : 8u;
        wanted = wanted > LD_FG_KEPT ? LD_FG_KEPT : wanted;
        begin = 1;
    }
    D3D12_RESOURCE_DESC descriptions[3];
    for (u32 which = 0; which < 3; which++)
    {
        sources[which]->lpVtbl->GetDesc(sources[which], &descriptions[which]);
        const D3D12_SUBRESOURCE_FOOTPRINT* shape = &footprints[which].Footprint;
        begin |= descriptions[which].Format != shape->Format || descriptions[which].Width != shape->Width ||
                 descriptions[which].Height != shape->Height;
    }
    if (begin)                            /* also when HDR was switched or the window resized on the way */
    {
        ld_flush(LD_FLUSH_READBACK);
        at = 0;
        for (u32 index = 0; index < wanted * 3u && g.ready; index++)
        {
            UINT64 bytes = 0;
            g.dev->lpVtbl->GetCopyableFootprints(g.dev, &descriptions[index % 3u], 0, 1, 0, &footprints[index % 3u], NULL, NULL,
                                                 &bytes);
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
            ld_dlss_release(kept[index / 3u][index % 3u]);
            kept[index / 3u][index % 3u] = NULL;
            g.dev->lpVtbl->CreateCommittedResource(g.dev, &heap, D3D12_HEAP_FLAG_NONE, &buffer,
                                                   D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource,
                                                   (void**)&kept[index / 3u][index % 3u]);
        }
        return;                           /* the memory took a while: from a later frame on */
    }
    const u32 settle = 30u;
    if (at >= settle)
    {
        for (u32 which = 0; which < 3; which++)
        {
            ID3D12Resource* destination = kept[at - settle][which];
            if (!destination || (which == 1u && !made))
            {
                continue;
            }
            const D3D12_RESOURCE_STATES rest = which == 2u ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COMMON;
            D3D12_RESOURCE_BARRIER barrier;
            ld_dlss_barrier(&barrier, sources[which], rest, D3D12_RESOURCE_STATE_COPY_SOURCE);
            g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
            D3D12_TEXTURE_COPY_LOCATION from;
            D3D12_TEXTURE_COPY_LOCATION to;
            memset(&from, 0, sizeof(from));
            memset(&to, 0, sizeof(to));
            from.pResource = sources[which];
            from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.pResource = destination;
            to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint = footprints[which];
            g.list->lpVtbl->CopyTextureRegion(g.list, &to, 0, 0, 0, &from, NULL);
            ld_dlss_barrier(&barrier, sources[which], D3D12_RESOURCE_STATE_COPY_SOURCE, rest);
            g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
        }
    }
    if (++at < settle + wanted)
    {
        return;
    }
    ld_flush(LD_FLUSH_READBACK);
    for (u32 index = 0; index < wanted * 3u && g.ready; index++)
    {
        ID3D12Resource* buffer = kept[index / 3u][index % 3u];
        const D3D12_SUBRESOURCE_FOOTPRINT* shape = &footprints[index % 3u].Footprint;
        u8* mapped = NULL;
        snprintf(path, sizeof(path), "%s\\r%02u.%s.raw", folder, index / 3u, names[index % 3u]);
        FILE* file = buffer ? fopen(path, "wb") : NULL;
        if (file && SUCCEEDED(buffer->lpVtbl->Map(buffer, 0, NULL, (void**)&mapped)))   /* NULL: all of it is read */
        {
            const u32 texel = shape->Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : 4u;
            const u32 header[3] = {shape->Width, shape->Height, texel};
            fwrite("RAW1", 1, 4, file);
            fwrite(header, 1, sizeof(header), file);
            for (u32 row = 0; row < shape->Height; row++)
            {
                fwrite(mapped + (size_t)row * shape->RowPitch, texel, shape->Width, file);
            }
            buffer->lpVtbl->Unmap(buffer, 0, NULL);
        }
        if (file)
        {
            fclose(file);
        }
        ld_dlss_release(buffer);
        kept[index / 3u][index % 3u] = NULL;
    }
    snprintf(path, sizeof(path), "%s\\done", folder);
    FILE* done = fopen(path, "wb");
    if (done)
    {
        fclose(done);
    }
    fprintf(stderr, "[framegen] %u frames recorded into %s\n", wanted, folder);
    wanted = 0;
}

/* Both pictures of the frame in surface `target` into the open slot. `held`:
 * the frame is not complete and will not be shown. 1 when there is a made
 * one, -1 when there is not even the frame's own. `dumpPath`: where
 * LD_FRAME_DUMP wants the made one, or NULL. */
static int ld_fg_finish_frame(u32 target, int held, const char* dumpPath)
{
    ld_fg_state* fg = &g_ld_fg;
    surface_t* surface = &g.surfaces[target];
    const ld_fg_slot* slot = &fg->slots[fg->filling];
    const u32 view = RTV_FG_SLOTS + fg->filling * 2u;
    const u32 width = ld_surface_x(surface, surface->w);
    const u32 height = ld_surface_scaled(surface, surface->h);
    if (!held)
    {
        ld_fg_take_scene(target);
        if (!g.ready)
        {
            return 0;
        }
    }
    if (held)
    {
        fg->madeFrame = UINT32_MAX;
        fg->lastRun = 0;                  /* not a frame to make the next one from */
    }
    int made = fg->madeFrame == g_ld_frames && fg->madeTarget == target;
    const int toned = surface->hdr_stage == LD_HDR_STAGE_TONED;
    fg->overlayReady = 0;
    D3D12_RESOURCE_BARRIER barrier;
    ld_dlss_barrier(&barrier, surface->tex, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
    const int finished = ld_fg_finish(SRV_SURFACE_BASE + target, width, height, toned, slot->pictures[0], view);
    made = made && finished;
    if (g.ready)
    {
        ld_dlss_barrier(&barrier, surface->tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
    }
    if (made && g.ready)
    {
        if (dumpPath)
        {
            snprintf(g_ld_hdr_dump_path, sizeof(g_ld_hdr_dump_path), "%s", dumpPath);
        }
        ld_dlss_barrier(&barrier, fg->made, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
        made = ld_fg_finish(SRV_FG_MADE, width, height, toned, slot->pictures[1], view + 1u);
        if (g.ready)
        {
            ld_dlss_barrier(&barrier, fg->made, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
        }
    }
    if (g.ready && !held && finished)
    {
        ld_fg_record(slot, made);
    }
    return finished ? made && g.ready : -1;
}
