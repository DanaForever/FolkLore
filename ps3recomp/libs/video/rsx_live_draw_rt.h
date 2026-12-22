/*
 * rsx_live_draw_rt.h -- ray traced global illumination for the live D3D12
 * renderer. A part of rsx_live_draw.c, which includes it twice (see
 * LD_RT_DRAWING) and whose static state it uses; the rays themselves are
 * behind rsx_rtgi.h.
 *
 * The game lights its places with one ambient colour, the same everywhere. Here
 * that colour is replaced by the light that really gets to a place: from the sky
 * where the sky can be seen, and off the surfaces around it. Three things are
 * needed for that, and the game's own shaders give all of them:
 *
 *   - The triangles, as they stand in the world. Every draw of something solid
 *     is made once more with a geometry shader behind the game's vertex shader
 *     (k_ld_rt_gs_hlsl) that writes the corners of each triangle to a buffer.
 *   - What light leaves them. The same draw paints every triangle into a small
 *     cell of its own in a picture, with the game's pixel shader: with its
 *     lamps, its light maps, its glowing windows. A ray that hits the triangle
 *     reads it there.
 *   - How a visible surface answers to light. One more lamp is put into the
 *     game's shader, where it adds up its lights (ld_rt_read_shader), and what it
 *     would change (ld_rt_finish_shader) goes into a picture beside the scene,
 *     the response. Two more take what of the scene's colour is the sun's and the
 *     normals.
 *
 * What stands still keeps its triangles from frame to frame, also when the
 * camera looks away and the game stops drawing it; otherwise the light in front
 * of the camera would change with what is behind it.
 *
 * When everything solid has been drawn -- the same moment the ambient occlusion
 * waits for, and just before it -- the rays are sent and the scene gets its
 * light (ld_rt_take_step), and at the second level shadows from the sun or the
 * moon, which people's own shadows in the game then make room for.
 *
 * Left as they are: rooms whose light is painted on (light maps), pictures with
 * people only and frames with several cameras (comic pages), and what is far
 * away. The log says so ([rt] lines).
 */
#ifndef LD_RT_DRAWING

#include "rsx_rtgi.h"

/* Descriptor tables ld_rt_take_step takes (zdepth_snapshot's). */
#define LD_RT_TABLES 1u
/* ... and ld_rt_calm. */
#define LD_RT_CALM_TABLES 1u
/* rootsig_x's parameters for the geometry shader. */
#define LD_RT_ROOT_CONSTANTS 5u
#define LD_RT_ROOT_CORNERS 6u

/* One set for each size a scene buffer has (surface_t.raised). */
typedef struct {
    u32 width, height;                /* 0: not made */
    u32 usedAt;
    DXGI_FORMAT format;               /* the scene's */
    ID3D12Resource* response;         /* RENDER_TARGET at rest */
    ID3D12Resource* sun;              /* ... */
    ID3D12Resource* normals;          /* ... */
    ID3D12Resource* lit;              /* the scene with its light, then what ld_rt_calm makes; UNORDERED_ACCESS at rest */
    ID3D12Resource* own;              /* what rsx_rtgi_frame.own says; UNORDERED_ACCESS at rest */
    ID3D12Resource* noise;            /* rsx_rtgi_frame.noise, made when it is needed first; UNORDERED_ACCESS at rest */
    ID3D12Resource* mirror[3];        /* what draws that mirror say for the rays: rsx_rtgi_reflection's share, records and
                                       * taken; made when there is one first; RENDER_TARGET at rest */
    int mirrorFailed;
    int noiseFailed;
    u32 noisePicture;                 /* ... of which g.dlss_picture, 0: none */
    int calm;                         /* `lit` is ld_rt_calm's and in PIXEL_SHADER_RESOURCE: of surface calmOf as it was ... */
    u32 calmOf;
    u32 calmGeneration;               /* ... with this write count */
} ld_rt_images;

enum {
    LD_RT_FREE,
    LD_RT_SEEN,                       /* has stood there for fewer than LD_RT_STILL scenes, or moves */
    LD_RT_KEPT                        /* has cells */
};

/* Something solid the game draws: geometry, program and pipeline in one place
 * of the world. */
typedef struct {
    u64 key;
    float placement[3][4];            /* object -> world */
    u32 next;                         /* the next with this hash, + 1 */
    u32 state;
    u32 first, count;
    u32 flags;
    u32 drawn;                        /* ld_rt_state.scenes when it was last drawn */
    u64 shape;                        /* its vertices as they were (ld_rt_shape) */
    u32 since;                        /* ld_rt_state.scenes when it was first drawn there, or began to move */
    u32 still;                        /* scenes it has been drawn there again */
    float seenFrom[3];                /* where the camera was when its corners counted last (RtCapture.farthest) */
    u32 keptAt;                       /* ld_rt_state.scenes when it was first kept there */
    u32 coloured;                     /* ... and when its cells were last painted */
    float centre[3];                  /* a ball around it, in the world; radius 0: not known */
    float radius;
    u32 missing;                      /* scenes in a row that should have shown it and did not draw it */
} ld_rt_thing;

/* A ball around a piece of geometry, in its own space. */
typedef struct {
    u64 key;
    float centre[3];
    float radius;
} ld_rt_ball;

#define LD_RT_THINGS 4096u
#define LD_RT_BALLS 4096u
#define LD_RT_CAMERAS 32u
#define LD_RT_AMBIENTS 8u
#define LD_RT_SUNS 8u
#define LD_RT_HASH_SLOTS 4096u
/* So many scenes something has to be drawn again in the same place to be kept. */
#define LD_RT_STILL 10u
/* So much doubt changes the light of a place: 30 scenes in a row with much more
 * of another one than there lately was of this one, or 60 with nothing of it.
 * Three times as many do where it is there, but always with much less. */
#define LD_RT_DOUBTS 60u
/* ... but none is needed in the first scenes of another place or after a cut of the camera. */
#define LD_RT_FIRST_LOOKS 10u
/* The curve the game shades with ends here and not at 0. */
#define LD_RT_DARKEST 0.19f

/* What has been chosen by votes that change from scene to scene (ld_rt_choose). */
typedef struct {
    int valid;                        /* something has been */
    u32 open;                         /* so many scenes with votes may still change it at once */
    int arriving;                     /* ... by any more of another one: the first ones can be incomplete */
    float share;                      /* the votes it had in the last scenes */
    u32 doubts;                       /* what the last scenes in a row had against it */
    u32 outvoted;                     /* so many scenes in a row had much more of another one than of it */
    u32 changes;                      /* for the [rt] log lines */
} ld_rt_choice;

typedef struct {
    int wanted;                       /* 1: pipelines and targets are made for it */
    int asleep;                       /* nobody wants any of it for now */
    char status[128];                 /* why it cannot be used */
    int ready;
    ID3DBlob* geometryShader;
    ID3DBlob* geometryShaderMore;     /* the same for programs that read TEX8 or TEX9 */
    ID3D12PipelineState* calmPipeline;        /* k_ld_rt_calm_hlsl, made when it is needed first */
    int calmFailed;
    ld_rt_images images[2];
    u32 failedWidth, failedHeight;    /* there was no room for pictures of this size */
    u32 failedAt;                     /* ... in this frame of g_ld_frames */
    /* The scene being drawn. */
    u32 frame;                        /* g_ld_frames it belongs to */
    u32 depthSlot;                    /* its depth buffer, in g.zdepths, + 1; 0: nothing drawn yet */
    u32 surface;                      /* where its colour goes, in g.surfaces, + 1 */
    u32 outcome;
    u32 images_at;                    /* which of the images its draws go into */
    u32 kind;                         /* what the draw being made is: LD_AO_OVERLAY ... */
    int writing;                      /* the corners and pictures are in their writable states */
    u32 cornersList;                  /* ld_rt_state.list when the corners were last written */
    u32 list;                         /* counts command lists */
    /* The camera: the matrix most draws share, as its constants are. */
    u32 cameras[LD_RT_CAMERAS][4][4];
    u32 cameraVotes[LD_RT_CAMERAS];
    u32 cameraCount;
    u32 cameraNow;                    /* which of them */
    int cameraValid;                  /* the two below are of that one */
    int painted;                      /* something of this scene has been taken in with it */
    int spoiled;                      /* ... and it was the wrong one */
    float clipToWorld[3][4];
    double back[4][4];                /* the same, in double */
    float transform[8];               /* the viewport transform, with the jitter */
    float depthToDistance[2];         /* rsx_rtgi_frame.depthToDistance of the last run */
    float lastEye[3];
    float lastAhead[3];
    int lastEyeValid;
    u32 lastStep;                     /* g_ld_frames of the scene before */
    u32 quiet;                        /* so many frames without any of this: several pictures in one */
    /* The ambient colours the world is drawn with, and by how many draws (ld_rt_weight). */
    float ambients[LD_RT_AMBIENTS][3];
    float ambientSuns[LD_RT_AMBIENTS][2][3];      /* the lights from far away that came with them, the sun's last */
    u32 ambientVotes[LD_RT_AMBIENTS];
    u32 ambientCount;
    ld_rt_choice ambientChoice;
    float ambient[3];                 /* the one that counts, and the lights that came with it */
    float ambientLights[2][3];
    u32 worldTriangles;
    u32 mappedTriangles;
    u32 solidTriangles;               /* of anything but people */
    int room;                         /* a room whose light is painted on: it is left as it is */
    int roomOpen;                     /* not known yet: the first scene with something to go by decides */
    u32 roomDoubts;                   /* scenes in a row that look otherwise */
    /* Where the main light on this scene's things comes from, and how many
     * triangles each of them shines on (ld_rt_weight). */
    float suns[LD_RT_SUNS][3];
    u32 sunVotes[LD_RT_SUNS];
    u32 sunCount;
    int sunlit;                       /* there is something in this scene that a sun shines on */
    ld_rt_choice sunChoice;
    float sun[3];                     /* the one that casts the shadows */
    int shadows;                      /* the scene has the sun's shadows, people's too */
    int lightRan;                     /* the last scene got its light: what is chosen for it is up to date */
    int noisy;                        /* ... by one ray a pixel, occlusion and all (rsx_rtgi_frame.noisy) */
    u32 built;                        /* ld_rt_state.scenes of the scene the structure is of */
    float ambientNow[3];              /* `ambient` over the last frames, and the lights */
    float sunsNow[2][3];
    int ambientValid;
    /* Everything solid. */
    u32 scenes;                       /* counts them */
    ld_rt_thing things[LD_RT_THINGS];
    u32 thingCount;
    ld_rt_ball balls[LD_RT_BALLS];
    u32 ballCount;
    u32 heads[LD_RT_HASH_SLOTS];
    u32 cellsKept;                    /* in use */
    u32 cellsMoving;
    int keptChanged;
    /* Draws of this scene: of something kept, of something that stands still but
     * is not known for long, and how many of those stand still for the first time. */
    u32 known, fresh, news;
    u32 strangeFrom;                  /* the first scene in a row without anything known; 0: none */
    u32 strange;                      /* how many things were new in those */
    int full;                         /* no room: from the beginning after this scene */
    rsx_rtgi_piece moving[RSX_RTGI_MAX_PIECES];
    u32 movingCount;
    rsx_rtgi_piece kept[RSX_RTGI_MAX_PIECES];
    u32 keptCount;
    u32 keptBefore;                   /* when this scene began */
    u32 coloured;                     /* triangles of kept things painted again in this scene */
    int reset;
    LONGLONG lastTicks;
    /* For the [rt] log lines. */
    u32 logFrame;
    u32 statDraws, statTriangles, statSkipped, statMissing, statFull, statLate;
    u32 statScenes, statLit, statAlone, statQuiet, statSpoiled;
    /* Draws that mirror, whose rays have not been sent yet (ld_rt_reflect). */
    u32 mirrorWaiting;                /* LD_RT_WAITS_*, 0: none */
    u32 mirrorSurface;                /* where they were drawn, in g.surfaces, + 1 */
    u32 mirrorSet;                    /* ... with which of the images */
    u32 mirrorDepth;                  /* ... and depth buffer, as depthSlot */
    u32 statMirrored, statMirrorDraws, statMirrorNone, statMirrorRefused;
} ld_rt_state;

/* render_state_t.reflects. */
#define LD_RT_REFLECTS_SOLID 2u       /* it writes its depth */
#define LD_RT_REFLECTS_OVER 3u
/* ld_rt_state.mirrorWaiting: for the scene's light, or only for the next other draw. */
#define LD_RT_WAITS_SCENE 1u
#define LD_RT_WAITS_LATE 2u
static const DXGI_FORMAT k_ld_rt_mirror_formats[3] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
                                                      DXGI_FORMAT_R16G16B16A16_FLOAT};

static ld_rt_state g_ld_rt;

/* ---------------------------------------------------------------------------
 * Shaders
 * -----------------------------------------------------------------------*/

/* What ld_vs_more_coordinates adds to the vertex shaders of programs that read TEX8 or TEX9. */
static const char k_ld_vs_more_outputs[] = "    float4 t8:TEXCOORD8; float4 t9:TEXCOORD9;\n";

/* A triangle's corners to the buffer, and the triangle as a square of one cell
 * into the pictures: its first corner at the top left, the second to the right,
 * the third below. Its other half goes on past the long side. No fog: that is
 * between the camera and a surface, not between two surfaces. */
static const char k_ld_rt_gs_hlsl[] =
    "struct RtVertex\n"
    "{\n"
    "    float4 pos : SV_Position; float4 col0 : COLOR0; float4 col1 : COLOR1;\n"
    "    float4 fog : FOG;\n"
    "    float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3;\n"
    "    float4 t4 : TEXCOORD4; float4 t5 : TEXCOORD5; float4 t6 : TEXCOORD6; float4 t7 : TEXCOORD7;\n"
    "#ifdef RT_MORE\n"
    "    float4 t8 : TEXCOORD8; float4 t9 : TEXCOORD9;\n"
    "#endif\n"
    "};\n"
    "cbuffer RtCapture : register(b3)\n"
    "{\n"
    "    row_major float3x4 clipToWorld;\n"
    "    uint firstCell;\n"
    "    uint cellsAcross;\n"
    "    float cellsDown;\n"
    "    float farthest;                  /* a triangle further away than this is sky */\n"
    "};\n"
    "RWByteAddressBuffer corners : register(u0);\n"
    "#define RT_AT(field) (a.field + at.x * (b.field - a.field) + at.y * (c.field - a.field))\n"
    "[maxvertexcount(4)]\n"
    "void main(triangle RtVertex input[3], uint primitive : SV_PrimitiveID, inout TriangleStream<RtVertex> square)\n"
    "{\n"
    "    const uint cell = firstCell + primitive;\n"
    "    float3 place[3];\n"
    "    float nearest = 1.0e9;\n"
    "    [unroll] for (uint corner = 0; corner < 3; corner++)\n"
    "    {\n"
    "        place[corner] = mul(clipToWorld, float4(input[corner].pos.xyw, 1.0));\n"
    "        nearest = min(nearest, distance(place[corner], clipToWorld._m03_m13_m23));\n"
    "    }\n"
    "    [unroll] for (uint index = 0; index < 3; index++)\n"
    "    {\n"
    "        if (nearest > farthest)\n"
    "        {\n"
    "            place[index] = place[0];      /* nothing */\n"
    "        }\n"
    "        corners.Store4((cell * 3 + index) * 16, asuint(float4(place[index], 0.0)));\n"
    "    }\n"
    "    const float3 across = cross(place[1] - place[0], place[2] - place[0]);\n"
    "    if (!(dot(across, across) > 1.0e-12))\n"
    "    {\n"
    "        return;\n"
    "    }\n"
    "    const RtVertex a = input[0];\n"
    "    const RtVertex b = input[1];\n"
    "    const RtVertex c = input[2];\n"
    "    const float2 from = float2(cell % cellsAcross, cell / cellsAcross);\n"
    "    const float2 cellSize = 2.0 / float2(cellsAcross, cellsDown);     /* of the whole picture, which is 2 x 2 */\n"
    "    [unroll] for (uint point4 = 0; point4 < 4; point4++)\n"
    "    {\n"
    "        const float2 at = float2(point4 & 1u, point4 >> 1);\n"
    "        RtVertex v;\n"
    "        v.pos = float4((from + at) * cellSize * float2(1.0, -1.0) + float2(-1.0, 1.0), 0.5, 1.0);\n"
    "        v.col0 = RT_AT(col0);\n"
    "        v.col1 = float4(1.0, 1.0, RT_AT(col1.z), RT_AT(col1.w));\n"
    "        v.fog = RT_AT(fog);\n"
    "        v.t0 = RT_AT(t0); v.t1 = RT_AT(t1); v.t2 = RT_AT(t2); v.t3 = RT_AT(t3);\n"
    "        v.t4 = RT_AT(t4); v.t5 = RT_AT(t5); v.t6 = RT_AT(t6); v.t7 = RT_AT(t7);\n"
    "#ifdef RT_MORE\n"
    "        v.t8 = RT_AT(t8); v.t9 = RT_AT(t9);\n"
    "#endif\n"
    "        square.Append(v);\n"
    "    }\n"
    "}\n";

/* The traced light is the third lamp of every shader (below): the shader is run
 * without it and with it, and the difference is how the surface answers; once
 * more with the sun behind the surface, and the difference is the sun's share.
 * Three more targets take the answer (half of it, so that it fits 0-1) with what
 * kind of surface it is, the sun's share, and the normal, which the game's vertex
 * programs hand over in TEXCOORD2 when they have one. RT_CELL: for the pictures
 * of the cells, which can hold more than 1, and where (RT_HOLES) a hole is a low
 * alpha rather than nothing drawn. */
static const char k_ld_rt_before_hlsl[] =
    "static float3 _rt_lamp = 0.0;\n"
    "static float4 _rt_surface = 0.0;\n";
/* The scene without what one ray a pixel has put into it (rsx_rtgi_frame.noise,
 * here in the place of `response`), by what ld_dlss_compute_pipeline declares. */
static const char k_ld_rt_calm_hlsl[] =
    "[numthreads(8, 8, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID)\n"
    "{\n"
    "    if (all(id.xy < (uint2)renderSize.xy))\n"
    "    {\n"
    "        const float4 drawn = sceneColour[id.xy];\n"
    "        linearColour[id.xy] = float4(max(drawn.rgb - 4.0 * (response[id.xy].rgb - 512.0 / 1023.0), 0.0), drawn.a);\n"
    "    }\n"
    "}\n";
/* Where the game leaves pixels out: the first run says which, with the game's
 * own lights, and the others have no say in it. */
static const char k_ld_rt_holes_hlsl[] =
    "#ifndef RT_HOLES\n"
    "static float _rt_hole = 0.0;\n"
    "#define discard _rt_hole = 1.0\n"
    "#endif\n";
static const char k_ld_rt_cell_hlsl[] =
    "#define RT_HOLES 1\n"
    "static float _rt_hole = 0.0;\n"
    "#define discard _rt_hole = 1.0\n";

/* ---------------------------------------------------------------------------
 * The game's pixel shaders
 * -----------------------------------------------------------------------*/

typedef struct {
    u32 kind;                         /* RSX_RTGI_* */
    int ambient;                      /* the inline constant with the ambient colour, or -1 */
    int suns[2];                      /* ... and with those of the two lights from far away, the sun's last */
    int flat;                         /* lit the same whichever way it faces: plants, the sky */
    int answers;
} ld_rt_shader;

/* Puts `text` in at `at`. */
static int ld_rt_insert(char* hlsl, size_t capacity, char* at, const char* text)
{
    const size_t length = strlen(hlsl);
    const size_t added = strlen(text);
    if (length + added + 1u > capacity)
    {
        return 0;
    }
    memmove(at + added, at, length - (size_t)(at - hlsl) + 1u);
    memcpy(at, text, added);
    return 1;
}

/* What a statement of a translated shader (rsx_fp_decompiler.c: one a line) works
 * on: ((h[3]).xyzw), (-((fp_constants[7]).xxxx)), ((saturate(input.col0)).xyzw). */
typedef struct {
    char what;                        /* 'h', 'r': a register; 'K': an inline constant; '0', '1': a vertex colour; '?' */
    u32 index;
    char swizzle[8];
} ld_rt_operand;

typedef struct {
    char form;                        /* '=': a copy; '*': a product; '+': a product and something more; 'm': the larger one; '?' */
    ld_rt_operand in[3];
    int twice;                        /* "* 2.0" */
    char file;                        /* where it goes: 'h', 'r', or 0 */
    u32 index;
    char mask[8];
} ld_rt_statement;

/* Reads an operand at `at`; behind it, or NULL. */
static const char* ld_rt_read_operand(const char* at, ld_rt_operand* operand)
{
    char name[32];
    int length = 0;
    const int minus = strncmp(at, "(-(", 3) == 0;
    at += minus ? 2 : 0;
    if (sscanf(at, "((saturate(%31[a-z0-9.])).%4[xyzw])%n", name, operand->swizzle, &length) != 2 || !length)
    {
        length = 0;
        if (sscanf(at, "((%31[]a-z0-9_.[]).%4[xyzw])%n", name, operand->swizzle, &length) != 2 || !length)
        {
            return NULL;
        }
    }
    operand->what = '?';
    operand->index = 0;
    if ((name[0] == 'h' || name[0] == 'r') && sscanf(name + 1, "[%u]", &operand->index) == 1 && operand->index < 48u)
    {
        operand->what = name[0];
    }
    else if (sscanf(name, "fp_constants[%u]", &operand->index) == 1)
    {
        operand->what = 'K';
    }
    else if (strncmp(name, "input.col", 9) == 0)
    {
        operand->what = name[9];
    }
    return at + length + (minus ? 1 : 0);
}

/* `text` is what comes after "{ float4 _v = (float4)(". */
static void ld_rt_read_statement(const char* text, ld_rt_statement* statement)
{
    memset(statement, 0, sizeof(*statement));
    statement->form = '?';
    const char* at = ld_rt_read_operand(text - 1, &statement->in[0]);
    if (at && *at == ';')
    {
        statement->form = '=';
    }
    else if (strncmp(text, "max(", 4) == 0)
    {
        at = ld_rt_read_operand(text + 4, &statement->in[0]);
        at = at && strncmp(at, ", ", 2) == 0 ? ld_rt_read_operand(at + 2, &statement->in[1]) : NULL;
        statement->form = at ? 'm' : '?';
    }
    else
    {
        at = ld_rt_read_operand(text, &statement->in[0]);
        at = at && strncmp(at, " * ", 3) == 0 ? ld_rt_read_operand(at + 3, &statement->in[1]) : NULL;
        statement->form = !at ? '?' : strncmp(at, " + ", 3) == 0 && ld_rt_read_operand(at + 3, &statement->in[2]) ? '+' : '*';
        statement->twice = at && strncmp(at, ") * 2.0;", 8) == 0;
    }
    at = strchr(text, ';');
    if (!at || sscanf(at + 1, " %1[hr][%u].%4[xyzw] = ", &statement->file, &statement->index, statement->mask) != 3 ||
        statement->index >= 48u)
    {
        statement->file = 0;
    }
}

/* One number for all ("xxxx"), or a colour. */
static int ld_rt_one(const ld_rt_operand* operand)
{
    return operand->swizzle[0] == operand->swizzle[3];
}

static int ld_rt_register(const ld_rt_operand* operand)
{
    return operand->what == 'h' || operand->what == 'r';
}

/* What a register holds, as far as the light is concerned. */
enum {
    LD_RT_ANYTHING,
    LD_RT_PAINT,                      /* the vertex colour, before a texture */
    LD_RT_SURFACE,                    /* the surface's colour */
    LD_RT_SHONE_ON                    /* ... times what one light gets to it */
};

typedef struct {
    u32 what;
    char at[4];                       /* in which three of its places: "xyz" as a rule, "yzw" or "xzw" where it was packed */
} ld_rt_holding;

/* Which three places of a register an operand takes for what `mask` names. */
static void ld_rt_taken(const ld_rt_operand* operand, const char* mask, char taken[4])
{
    static const char places[] = "xyzw";
    for (u32 index = 0; index < 3; index++)
    {
        taken[index] = operand->swizzle[strchr(places, mask[index]) - places];
    }
    taken[3] = '\0';
}

/* What an operand brings into a statement that writes to `mask`. */
static u32 ld_rt_held(const ld_rt_holding holds[2][48], const ld_rt_operand* operand, const char* mask)
{
    if (!ld_rt_register(operand) || strlen(mask) < 3u)
    {
        return LD_RT_ANYTHING;
    }
    const ld_rt_holding* holding = &holds[operand->what == 'r'][operand->index];
    char taken[4];
    ld_rt_taken(operand, mask, taken);
    return strcmp(taken, holding->at) == 0 ? holding->what : LD_RT_ANYTHING;
}

/* Reads a translated pixel shader and gives it the third lamp. It follows the
 * surface's colour from register to register; the lines this is about, as they
 * come out:
 *
 *   the surface's colour    _v = ((saturate(input.col0)).xyzw) * ((h[3]).xyzw)) * 2.0; h[3].xyzw
 *                           or, for a ground of two layers, the vertex colour
 *                           first and times each layer's texture after that:
 *                           _v = ((saturate(input.col0)).xyzw) * ((fp_constants[5]).xxxx)); h[9].xyzw
 *                           _v = ((h[9]).xyzw) * ((h[4]).xyzw)); h[4].xyzw
 *   with a light map        _v = ((h[3]).xyzw) * ((h[7]).xyzw)) * 2.0; h[7].xyz
 *   a light from far away   _v = ((h[3]).xyzw) * ((h[2]).xxxx) + ((h[6]).xxxx)); h[6].xyz
 *                           _v = ((h[6]).xyzw) * ((fp_constants[10]).xyzw) ...
 *   the ambient colour      _v = ((h[3]).xyzw) * ((fp_constants[16]).xyzw) + ((h[1]).xyzw)); h[1].xyz
 *   the two lamps' sum      _v = ((h[4]).zzzz) * ((fp_constants[20]).xyzw) + ((h[5]).xyzw)); h[5].xyz
 *                           (h[4] is saturate(input.col1), the lamps' share at each corner)
 *   the end of the light    _v = max(((h[0]).xyzw), ((fp_constants[29]).xxxx))); h[0].xyz
 *
 * A shader with the lamps' sum gets the lamp added to it. One without gets it
 * added to the ambient colour, in every layer. One with neither (the
 * Netherworld's creatures) gets lamp times colour added where the light is
 * done. What has none of these is left as it is. */
static void ld_rt_read_shader(char* hlsl, size_t capacity, ld_rt_shader* result)
{
    result->kind = RSX_RTGI_NOTHING;
    result->ambient = -1;
    result->suns[0] = -1;
    result->suns[1] = -1;
    result->flat = 0;
    result->answers = 0;
    static const char begin[] = "    { float4 _v = (float4)(";
    ld_rt_holding holds[2][48];
    memset(holds, 0, sizeof(holds));
    u32 suns = 0;
    int lampRegister = -1;            /* 'h' * 256 + index */
    int secondMap = 0;                /* a texture is read where light maps are read */
    int mapped = 0;
    int surfaceAt = -1;               /* the first register with the surface's colour, as lampRegister */
    char* afterSurface = NULL;
    char* endOfLight = NULL;
    ld_rt_operand endOperand = {0};
    char endAt[4] = "xyz";
    size_t ambients[8];               /* where the ambient colour is read */
    u32 ambientCount = 0;
    char* line = strstr(hlsl, " main(PSInput input)");
    for (line = line ? strchr(line, '\n') : NULL; line; line = strchr(line, '\n'))
    {
        line++;
        if (strncmp(line, begin, sizeof(begin) - 1u) != 0)
        {
            /* Not one of those, or the second half of a longer one, which was
             * read with the first, or a register that only changes where a
             * condition holds: what it holds is something else from here on. */
            char file[2];
            char mask[8];
            char condition[2];
            u32 index;
            const char* written = strncmp(line, "    { float4 _v", 15) == 0 ? strchr(line, ';') : NULL;
            if ((written ? sscanf(written + 1, " %1[hr][%u].%4[xyzw] = ", file, &index, mask) == 3
                         : sscanf(line, " %1[hr][%u].%4[xyzw] = (%1[_]", file, &index, mask, condition) == 4) &&
                index < 48u)
            {
                holds[file[0] == 'r'][index].what = LD_RT_ANYTHING;
            }
            continue;
        }
        const char* text = line + sizeof(begin) - 1u;
        const char* end = strchr(text, '\n');
        const char* map = strstr(text, "(input.tc1).xyzw).xy))");
        secondMap |= map && end && map < end;
        u32 unused[2];
        u32 constant;
        /* With a cube map bound, rsx_fp_decompiler.c numbers the textures one by one. */
        if (sscanf(text, "rsx_tex[%u].Sample(rsx_samp[%u], ((fp_constants[%u])", &unused[0], &unused[1], &constant) == 3 ||
            sscanf(text, "rsx_tex%u.Sample(rsx_samp[%u], ((fp_constants[%u])", &unused[0], &unused[1], &constant) == 3)
        {
            result->flat = 1;         /* the shading curve at one place */
        }
        ld_rt_statement statement;
        ld_rt_read_statement(text, &statement);
        if (!statement.file)
        {
            continue;
        }
        const int colour = strncmp(statement.mask, "xyz", 3) == 0;       /* all of it, in its place */
        const int three = strlen(statement.mask) == 3u;
        const int into = (statement.file == 'h' ? 'h' : 'r') * 256 + (int)statement.index;
        const int product = statement.form == '*' || statement.form == '+';
        const ld_rt_operand* one = &statement.in[0];
        const ld_rt_operand* other = &statement.in[1];
        u32 first = ld_rt_held(holds, one, statement.mask);
        u32 second = product ? ld_rt_held(holds, other, statement.mask) : LD_RT_ANYTHING;
        if (product && (second > first || other->what == '0'))
        {
            const ld_rt_operand* swap = one;
            one = other;
            other = swap;
            const u32 was = first;
            first = second;
            second = was;
        }
        u32 now = LD_RT_ANYTHING;
        if (statement.form == '=')
        {
            now = one->what == '0' && colour && strncmp(one->swizzle, "xyz", 3) == 0 ? LD_RT_PAINT : first;
            if (one->what == '1' && strcmp(one->swizzle, "xyzw") == 0 && strchr(statement.mask, 'z'))
            {
                lampRegister = into;
            }
        }
        else if (statement.form == '*' && one->what == '0' && !ld_rt_one(one))
        {
            now = statement.twice && ld_rt_register(other) ? LD_RT_SURFACE
                  : other->what == 'K' && ld_rt_one(other) ? LD_RT_PAINT : LD_RT_ANYTHING;
        }
        else if (statement.form == '*' && first == LD_RT_PAINT && other->what == 'K' && ld_rt_one(other))
        {
            now = LD_RT_PAINT;
        }
        else if (statement.form == '*' && ld_rt_register(other) && !ld_rt_one(other) &&
                 (first == LD_RT_PAINT || (first == LD_RT_SURFACE && statement.twice)))
        {
            now = LD_RT_SURFACE;
            mapped |= first == LD_RT_SURFACE;
        }
        else if (product && first >= LD_RT_SURFACE && ld_rt_register(other) && ld_rt_one(other) && three)
        {
            now = LD_RT_SHONE_ON;
        }
        else if (product && other->what == 'K' && !ld_rt_one(other) && three)
        {
            if (first == LD_RT_SURFACE && statement.form == '+')       /* to what the other lights add up to */
            {
                result->ambient = result->ambient < 0 ? (int)other->index : result->ambient;
                char name[32];
                snprintf(name, sizeof(name), "(fp_constants[%u])", other->index);
                const char* place = strstr(text, name);
                if (place && ambientCount < 8u)
                {
                    ambients[ambientCount++] = (size_t)(place - hlsl) + strlen(name) - 1u;
                }
            }
            else if (first == LD_RT_SHONE_ON && suns < 2u)
            {
                result->suns[suns++] = (int)other->index;
            }
            else if (!result->answers && statement.form == '+' && ld_rt_register(one) &&
                     one->what * 256 + (int)one->index == lampRegister && strcmp(one->swizzle, "zzzz") == 0)
            {
                char added[64];
                snprintf(added, sizeof(added), "\n    %c[%u].%s += _rt_lamp;", statement.file, statement.index, statement.mask);
                /* A longer statement has its end on a line of its own. */
                char* behind = strchr(line, ';');
                behind = behind && strchr(behind, '}') ? strchr(strchr(behind, '}'), '\n') : NULL;
                result->answers = behind && ld_rt_insert(hlsl, capacity, behind, added);
            }
        }
        else if (statement.form == 'm' && surfaceAt >= 0 && !endOfLight && ld_rt_register(one) && !ld_rt_one(one) &&
                 other->what == 'K' && ld_rt_one(other) && three)
        {
            endOfLight = line;
            endOperand = *one;
            ld_rt_taken(one, statement.mask, endAt);
        }
        const ld_rt_operand* more = &statement.in[2];
        if (statement.form == '+' && now == LD_RT_ANYTHING && other->what != 'K' &&
            ld_rt_held(holds, more, statement.mask) == LD_RT_SHONE_ON)
        {
            now = LD_RT_SHONE_ON;     /* and a gloss */
        }
        if (now == LD_RT_SURFACE && colour && surfaceAt < 0)
        {
            surfaceAt = into;
            afterSurface = strchr(line, '\n');
        }
        ld_rt_holding* holding = &holds[statement.file == 'r'][statement.index];
        if (strlen(statement.mask) >= 3u)
        {
            holding->what = now;
            memcpy(holding->at, statement.mask, 3);
        }
        else if (strpbrk(statement.mask, holding->at))
        {
            holding->what = LD_RT_ANYTHING;
        }
    }
    if (!result->answers && ambientCount)
    {
        result->answers = 1;
        for (u32 index = ambientCount; index-- > 0u && result->answers;)
        {
            result->answers = ld_rt_insert(hlsl, capacity, hlsl + ambients[index], " + _rt_lamp.xyzz");
        }
    }
    else if (!result->answers && endOfLight && endOfLight > afterSurface)
    {
        char text[96];
        snprintf(text, sizeof(text), "    %c[%u].%s += _rt_surface.xyz * _rt_lamp;\n", endOperand.what, endOperand.index, endAt);
        if (ld_rt_insert(hlsl, capacity, endOfLight, text))
        {
            snprintf(text, sizeof(text), "\n    _rt_surface = %c[%u];", surfaceAt / 256, (u32)surfaceAt % 256u);
            result->answers = ld_rt_insert(hlsl, capacity, afterSurface, text);
        }
    }
    if (result->answers)
    {
        result->kind = mapped && secondMap ? RSX_RTGI_LIGHT_MAPPED : result->ambient >= 0 ? RSX_RTGI_WORLD : RSX_RTGI_PERSON;
    }
}

/* The shader of a draw into the scene, with the three more targets. After
 * ld_float_output, whose main is the last one in the text. `ends`: the scene
 * cannot hold more than 1. `mirrors`: ld_rt_take_cube has been here; what is
 * mirrored is no light on the surface, and the light leaves it as it is.
 * 0: no room, and the text is of no use any more. */
static int ld_rt_finish_shader(char* hlsl, size_t capacity, const ld_rt_shader* shader, int ends, int mirrors)
{
    static const char name[] = "main(PSInput input)";
    char* last = NULL;
    for (char* found = strstr(hlsl, name); found; found = strstr(found + 1, name))
    {
        last = found;
    }
    if (!last)
    {
        return 0;
    }
    const int several = last - hlsl >= 9 && strncmp(last - 9, "PSOutput ", 9) == 0;
    static const char renamed[] = "_rt_game(PSInput input)";
    if (!ld_rt_insert(hlsl, capacity, last, renamed))
    {
        return 0;
    }
    char* old = last + sizeof(renamed) - 1u;
    memmove(old, old + sizeof(name) - 1u, strlen(old + sizeof(name) - 1u) + 1u);
    const int holes = strstr(hlsl, "discard") != NULL;
    const char* const ground = mirrors ? "ground" : "result.colour.rgb";
    /* What no sun shines on (the sky, a lit window) has its light of its own.
     * People have more lights than the two that were looked for. */
    char lit[160] = "1.0";
    const int plant = shader->flat && holes;
    if (shader->suns[0] >= 0 && shader->kind != RSX_RTGI_PERSON && !plant)
    {
        snprintf(lit, sizeof(lit), "(any(max(fp_constants[%d].rgb, fp_constants[%d].rgb) > 0.0) ? 1.0 : 0.0)", shader->suns[0],
                 shader->suns[1] >= 0 ? shader->suns[1] : shader->suns[0]);
    }
    /* Plants say nothing about which way they face, and some are given less
     * than no ambient light to colour them. They are taken for something that
     * faces up, as the ground they stand on, under the same lights. Others have
     * no light but their own colour; rsx_rtgi_light.hlsl gets that colour and
     * divides it up as the light on the ground is. */
    char flat[1280] = "";
    if (shader->flat && shader->suns[0] >= 0)
    {
        const int sun = shader->suns[1] >= 0 ? shader->suns[1] : shader->suns[0];
        char other[64] = "0.0";
        char ambient[96] = "0.5";
        if (shader->suns[1] >= 0)
        {
            snprintf(other, sizeof(other), "max(fp_constants[%d].rgb, 0.0)", shader->suns[0]);
        }
        if (shader->ambient >= 0)
        {
            snprintf(ambient, sizeof(ambient), "(all(fp_constants[%d].rgb >= 0.0) ? fp_constants[%d].rgb : 0.5)", shader->ambient,
                     shader->ambient);
        }
        snprintf(flat, sizeof(flat),
                 "    {\n"
                 "        const float3 shine = max(fp_constants[%d].rgb, 0.0);\n"
                 "        const float3 other = %s;\n"
                 "        PSInput bare = input;          /* only the haze in front of it */\n"
                 "        bare.col0.rgb = 0.0;\n"
                 "        _rt_lamp = 0.0;\n"
                 "        answer = max(%s - _rt_game(bare)%s.rgb, 0.0);\n"
                 "        if (any(shine + other > 0.0))\n"
                 "        {\n"
                 "            answer /= %s + 1.19 * (shine + other) + 0.001;\n"
                 "            result.sun.rgb = answer * shine;\n"
                 "        }\n"
                 "        else\n"
                 "        {\n"
                 "            known = 2.0 / 3.0;\n"
                 "        }\n"
                 "    }\n",
                 sun, other, ground, several ? ".t0" : "", ambient);
    }
    char leave[320] = "";
    if (holes)
    {
        snprintf(leave, sizeof(leave),
                 "#ifdef RT_HOLES\n"
                 "    if (%d && hole > 0.5)          /* otherwise its alpha says how much of it there is */\n"
                 "    {\n"
                 "        result.colour.a = 0.0;\n"
                 "    }\n"
                 "#else\n"
                 "#undef discard\n"
                 "    if (hole > 0.5)\n"
                 "    {\n"
                 "        discard;\n"
                 "    }\n"
                 "#endif\n",
                 shader->kind != RSX_RTGI_WORLD);
    }
    char without[256] = "";
    if (mirrors)
    {
        snprintf(without, sizeof(without),
                 "#ifndef RT_CELL\n"
                 "    _rx_none = 1.0;\n"
                 "    const float3 ground = _rt_game(input)%s.rgb;\n"
                 "#else\n"
                 "    const float3 ground = result.colour.rgb;\n"
                 "#endif\n", several ? ".t0" : "");
    }
    char suffix[5120];
    snprintf(suffix, sizeof(suffix),
             "\nstruct RtOutput { float4 colour : SV_TARGET0; float4 response : SV_TARGET1; float4 sun : SV_TARGET2;\n"
             "                  float4 normal : SV_TARGET3; };\n"
             "RtOutput main(PSInput input)\n"
             "{\n"
             "    RtOutput result;\n"
             "    _rt_lamp = 0.0;\n"
             "    result.colour = _rt_game(input)%s;\n"
             "%s%s"
             "    float3 answer = 0.0;\n"
             "    float known = 1.0;\n"
             "    result.sun = 0.0;\n"
             "    if (%d)\n"
             "    {\n"
             "        PSInput away = input;          /* the sun behind the surface */\n"
             "        away.tc3.xyz = %s;\n"
             "        result.sun.rgb = max(%s - _rt_game(away)%s.rgb, 0.0);\n"
             "        _rt_lamp = 1.0;\n"
             "        answer = _rt_game(input)%s.rgb - %s;\n"
             "    }\n"
             "%s"
             "    if (%d && known == 1.0)\n"
             "    {\n"
             "        /* Painted brighter than any ground: a lamp, a lit window. It shines by itself. */\n"
             "        const float shade = 1.0 - smoothstep(0.65, 0.85, 2.0 * max(answer.r, max(answer.g, answer.b)));\n"
             "        answer *= shade;\n"
             "        result.sun.rgb *= shade;\n"
             "    }\n"
             "#ifndef RT_CELL\n"
             "    if (%d)\n"
             "    {\n"
             "        result.sun.rgb = saturate(result.colour.rgb) - saturate(result.colour.rgb - result.sun.rgb);\n"
             "    }\n"
             "#endif\n"
             "    result.sun.a = result.colour.a;    /* for ld_rt_apply_targets */\n"
             "    result.response = float4(saturate(0.5 * answer), %s * %u.0 / 3.0);\n"
             "    const float length2 = dot(input.tc2.xyz, input.tc2.xyz);\n"
             "    result.normal = length2 > 0.5 && length2 < 2.0 ? float4(normalize(input.tc2.xyz) * 0.5 + 0.5, 1.0)\n"
             "                                                   : float4(0.5, %s, 0.5, %s);\n"
             "#ifdef RT_CELL\n"
             "    if (known < 1.0)\n"
             "    {\n"
             "        result.response.rgb = 0.0;        /* its light is its own */\n"
             "    }\n"
             "#endif\n"
             "%s"
             "    return result;\n"
             "}\n",
             several ? ".t0" : "", holes ? "    const float hole = _rt_hole;\n" : "", without, shader->answers,
             /* Which way the sun is told in: as the surface's normal, in the world, or
              * as its normal map. With TEXCOORD5 it is the map, and the normal is only
              * there to turn a reflection into the world. */
             strstr(hlsl, "normalize(((input.tc2).xyzw).xyz)") && !strstr(hlsl, "normalize(((input.tc5).xyzw).xyz)")
                 ? "-input.tc2.xyz" : "float3(0.0, 0.0, -1.0)",
             ground, several ? ".t0" : "", several ? ".t0" : "", ground, flat, shader->kind == RSX_RTGI_WORLD, ends, lit, shader->kind,
             flat[0] ? "1.0" : "0.5",
             flat[0] ? "known" : "0.0", leave);
    return ld_rt_insert(hlsl, capacity, hlsl + strlen(hlsl), suffix) &&
           (!holes || ld_rt_insert(hlsl, capacity, hlsl, k_ld_rt_holes_hlsl)) &&
           ld_rt_insert(hlsl, capacity, hlsl, k_ld_rt_before_hlsl);
}

/* Before all else is done to it: _rx_look in place of a shader's one lookup in the
 * cube map in `unitBit`. 0: not that kind of shader, and the text is as it was. */
static int ld_rt_take_cube(char* hlsl, size_t capacity, u32 unitBit)
{
    static const char bank[] = "SamplerState rsx_samp[16] : register(s0);\n";
    static const char look[] = "_rx_look(";
    /* All of these turn the mirrored view into the world the same way: by TEX5, TEX8 and the normal in TEX2. */
    static const char* const frame[4] = {"normalize(((input.tc4).xyzw).xyz)", "normalize(((input.tc5).xyzw).xyz)",
                                         "normalize(((input.tc8).xyzw).xyz)", "normalize(((input.tc2).xyzw).xyz)"};
    u32 unit = 0;
    while (unit < 16u && !((unitBit >> unit) & 1u))
    {
        unit++;
    }
    char lookup[48];
    const size_t length = (size_t)snprintf(lookup, sizeof(lookup), "rsx_tex%u.Sample(rsx_samp[%u], ", unit, unit);
    char* at = strstr(hlsl, lookup);
    if (!at || strstr(at + 1, lookup) || !strstr(hlsl, bank) || strlen(hlsl) + 12288u > capacity)
    {
        return 0;
    }
    for (u32 index = 0; index < 4; index++)
    {
        if (!strstr(hlsl, frame[index]))
        {
            return 0;
        }
    }
    memcpy(at, look, sizeof(look) - 1u);
    memmove(at + sizeof(look) - 1u, at + length, strlen(at + length) + 1u);
    char helper[800];
    snprintf(helper, sizeof(helper),
             "static float _rx_more = 0.0;\n"
             "static float _rx_none = 0.0;       /* 1: as if the cube map were black */\n"
             "static float3 _rx_way = 0.0;\n"
             "static float3 _rx_cube = 0.0;\n"
             "float4 _rx_look(float3 way)\n"
             "{\n"
             "    const float4 found = rsx_tex%u.Sample(rsx_samp[%u], way);\n"
             "    _rx_way = way;\n"
             "    _rx_cube = found.rgb;\n"
             "    return float4(_rx_none > 0.5 ? (float3)0.0 : found.rgb + _rx_more, found.a);\n"
             "}\n", unit, unit);
    return ld_rt_insert(hlsl, capacity, strstr(hlsl, bank) + sizeof(bank) - 1u, helper);
}

/* After all else: three more targets. How much of the cube's colour gets into the
 * scene, where the mirrored ray goes, and what of the cube's colour is in the
 * scene. `receiver`: ld_rt_finish_shader has been here. 0: no room, and the text
 * is of no use any more. */
static int ld_rt_finish_mirror(char* hlsl, size_t capacity, int receiver, int ends)
{
    static const char name[] = "main(PSInput input)";
    static const char renamed[] = "_rx_first(PSInput input)";
    char* last = NULL;
    for (char* found = strstr(hlsl, name); found; found = strstr(found + 1, name))
    {
        last = found;
    }
    if (!last)
    {
        return 0;
    }
    const int several = receiver ? strstr(hlsl, "PSOutput _rt_game(PSInput input)") != NULL
                                 : last - hlsl >= 9 && strncmp(last - 9, "PSOutput ", 9) == 0;
    if (!ld_rt_insert(hlsl, capacity, last, renamed))
    {
        return 0;
    }
    char* old = last + sizeof(renamed) - 1u;
    memmove(old, old + sizeof(name) - 1u, strlen(old + sizeof(name) - 1u) + 1u);
    const char* const part = several ? ".t0" : "";
    const char* const limit = ends ? "1.0" : "1000.0";
    const u32 behind = receiver ? 4u : 1u;
    char first[480];
    if (receiver)
    {
        snprintf(first, sizeof(first),
                 "    const RtOutput lit = _rx_first(input);\n"
                 "    result.colour = lit.colour;\n"
                 "    result.response = lit.response;\n"
                 "    result.sun = lit.sun;\n"
                 "    result.normal = lit.normal;\n"
                 "    _rt_lamp = 0.0;\n"
                 "    _rx_none = 0.0;\n");
    }
    else
    {
        snprintf(first, sizeof(first), "    result.colour = _rx_first(input)%s;\n", part);
    }
    char text[4096];
    const int length = snprintf(text, sizeof(text),
             "\n%s"
             "struct RxOutput\n"
             "{\n"
             "    float4 colour : SV_TARGET0;\n"
             "%s"
             "    float4 share : SV_TARGET%u; float4 record : SV_TARGET%u; float4 taken : SV_TARGET%u;\n"
             "};\n"
             "float2 _rx_fold(float3 v)\n"
             "{\n"
             "    v /= abs(v.x) + abs(v.y) + abs(v.z);\n"
             "    return v.z >= 0.0 ? v.xy : (1.0 - abs(v.yx)) * float2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);\n"
             "}\n"
             "RxOutput main(PSInput input)\n"
             "{\n"
             "    RxOutput result;\n"
             "%s"
             "    float3 way = _rx_way;\n"
             "    const float3 cube = _rx_cube;\n"
             "    _rx_more = 0.25;                   /* how steeply the picture follows the cube's colour, where it is */\n"
             "    const float3 brighter = %s(input)%s.rgb;\n"
             "    const float3 share = 4.0 * max(min(brighter, %s) - min(result.colour.rgb, %s), 0.0);\n"
             "    const float covers = saturate(result.colour.a);      /* they are blended as the colour is */\n"
             "    result.share = float4(share, covers);\n"
             "    result.taken = float4(share * cube, covers);\n"
             "    result.record = 0.0;\n"
             "    if (dot(way, way) > 0.25 && dot(input.tc5.xyz, input.tc5.xyz) > 0.0 && dot(input.tc2.xyz, input.tc2.xyz) > 0.0)\n"
             "    {\n"
             "        /* The game mirrors the view once more along the tangent, which nobody sees in a\n"
             "         * painted panorama. A ray would go to the wrong side. */\n"
             "        const float3 along = normalize(input.tc5.xyz);\n"
             "        way = normalize(way);\n"
             "        way -= 2.0 * dot(way, along) * along;\n"
             "        const uint2 facing = (uint2)round(saturate(_rx_fold(normalize(input.tc2.xyz)) * 0.5 + 0.5) * 4095.0);\n"
             "        result.record = float4(_rx_fold(way), input.position.w, 1.0 + (float)facing.x + 4096.0 * (float)facing.y);\n"
             "    }\n"
             "    return result;\n"
             "}\n"
             "%s",
             receiver ? "#ifdef RT_CELL\nRtOutput main(PSInput input) { return _rx_first(input); }\n#else\n" : "",
             receiver ? "    float4 response : SV_TARGET1; float4 sun : SV_TARGET2; float4 normal : SV_TARGET3;\n" : "",
             behind, behind + 1u, behind + 2u, first, receiver ? "_rt_game" : "_rx_first", part, limit, limit,
             receiver ? "#endif\n" : "");
    return length > 0 && (size_t)length < sizeof(text) && ld_rt_insert(hlsl, capacity, hlsl + strlen(hlsl), text);
}

/* ---------------------------------------------------------------------------
 * Pipelines
 * -----------------------------------------------------------------------*/

/* Decided once: pipelines and the root signature depend on it. */
static int ld_rt_on(void)
{
    return g_ld_rt.wanted;
}

/* What is asked for now (rsx_live_draw_set_rtgi). */
static int ld_rt_level(void)
{
    static int forced = -2;
    if (forced == -2)
    {
        const char* text = getenv("LD_RTGI");     /* in place of the setting */
        forced = text && *text ? atoi(text) : -1;
    }
    return forced >= 0 ? forced : (int)InterlockedCompareExchange(&g_ld_requested_rtgi, 0, 0);
}

/* Whether the ambient occlusion is to be worked out by rays (rsx_live_draw_set_rtao). */
static int ld_ao_rays(void)
{
    static int forced = -2;
    if (forced == -2)
    {
        const char* text = getenv("LD_RTAO");     /* in place of the setting */
        forced = text && *text ? atoi(text) : -1;
    }
    return (forced >= 0 ? forced : (int)InterlockedCompareExchange(&g_ld_requested_rtao, 0, 0)) != 0 &&
           InterlockedCompareExchange(&g_ld_ao_radius, 0, 0) != 0;
}

/* Whether the scene's triangles are taken in: for the light, for that, or both. */
static int ld_rt_captures(void)
{
    return ld_rt_level() || ld_ao_rays();
}

static int ld_rt_status(const char** status)
{
    if (status)
    {
        *status = g_ld_rt.status;
    }
    return g.ready && ld_rt_on();
}

/* Whether a draw's pipeline writes the response, the sun's share and the normals
 * as well. Not for a program that makes its own depth. */
static int ld_rt_receiver_wanted(const render_state_t* state, u32 clipWidth, u32 clipHeight)
{
    return ld_rt_on() && state->depth_test && state->depth_write && state->color_mask && state->rt_count <= 1u &&
           ld_surface_is_scene(clipWidth, clipHeight) && !(rsx_dsp_shader_control(&g.rsx) & 0xEu) &&
           !ld_dlss_flat_program();
}

/* Whether surfaces that mirror a cube map send rays instead (rsx_live_draw_set_reflections). */
static int ld_rt_mirrors(void)
{
    static int forced = -2;
    if (forced == -2)
    {
        const char* text = getenv("LD_RT_MIRROR");     /* in place of the setting */
        forced = text && *text ? atoi(text) : -1;
    }
    return (forced >= 0 ? forced : (int)InterlockedCompareExchange(&g_ld_requested_reflections, 0, 0)) != 0 &&
           ld_rt_captures();
}

/* What kind of mirroring surface a draw is, for which its pipeline writes three
 * more pictures; 0: none. How its colour gets into the scene has to be known. */
static u32 ld_rt_reflector_wanted(const render_state_t* state, u32 clipWidth, u32 clipHeight, u32 cubeMask,
                                  const u8* program, u32 programBytes)
{
    if (!cubeMask || !ld_rt_on() || !ld_rt_mirrors() || !state->depth_test || state->rt_count > 1u ||
        (state->color_mask & 0x00010101u) != 0x00010101u || !ld_surface_is_scene(clipWidth, clipHeight) ||
        (rsx_dsp_shader_control(&g.rsx) & 0xEu) || ld_dlss_flat_program())
    {
        return 0;
    }
    if (state->blend_enable)
    {
        /* What of the cube's colour is in the picture has to be blended by factors the other pictures have too. */
        const u32 factors[2] = {state->sf_rgb, state->df_rgb};
        for (u32 index = 0; index < 2; index++)
        {
            if ((factors[index] & 0xFF00u) == 0x0300u && factors[index] != 0x0302u && factors[index] != 0x0303u)
            {
                return 0;
            }
        }
        if (gcm_blend_op(state->eq_rgb) != D3D12_BLEND_OP_ADD)
        {
            return 0;
        }
    }
    const u32 units = rsx_fp_texture_units(program, programBytes) & cubeMask;
    if (!units || (units & (units - 1u)))
    {
        return 0;
    }
    return state->depth_write ? LD_RT_REFLECTS_SOLID : LD_RT_REFLECTS_OVER;
}

/* apply_render_state for a pipeline with the three behind all others. */
static void ld_rt_apply_mirror(D3D12_GRAPHICS_PIPELINE_STATE_DESC* description)
{
    const u32 first = description->NumRenderTargets;
    description->BlendState.IndependentBlendEnable = TRUE;
    for (u32 index = 0; index < 3; index++)
    {
        D3D12_RENDER_TARGET_BLEND_DESC* blend = &description->BlendState.RenderTarget[first + index];
        memset(blend, 0, sizeof(*blend));
        if (index != 1u)
        {
            /* What the draw lies over keeps its part of these as it does of the scene. */
            *blend = description->BlendState.RenderTarget[0];
            blend->SrcBlendAlpha = D3D12_BLEND_ONE;
            blend->DestBlendAlpha = D3D12_BLEND_ZERO;
            blend->BlendOpAlpha = D3D12_BLEND_OP_ADD;
        }
        blend->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        description->RTVFormats[first + index] = k_ld_rt_mirror_formats[index];
    }
    description->NumRenderTargets = first + 3u;
}

/* apply_render_state for a pipeline with the three more targets. */
static void ld_rt_apply_targets(D3D12_GRAPHICS_PIPELINE_STATE_DESC* description, const render_state_t* state)
{
    static const DXGI_FORMAT formats[3] = {DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                           DXGI_FORMAT_R10G10B10A2_UNORM};
    description->BlendState.IndependentBlendEnable = TRUE;
    for (u32 target = 1; target < 4; target++)
    {
        memset(&description->BlendState.RenderTarget[target], 0, sizeof(description->BlendState.RenderTarget[target]));
        description->BlendState.RenderTarget[target].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        description->RTVFormats[target] = formats[target - 1u];
    }
    if (state->blend_enable && state->sf_rgb == 0x0302u && state->df_rgb == 0x0303u)
    {
        /* The soft edge of a leaf: the sun on what is behind it is still in the picture. */
        D3D12_RENDER_TARGET_BLEND_DESC* sun = &description->BlendState.RenderTarget[2];
        sun->BlendEnable = TRUE;
        sun->SrcBlend = D3D12_BLEND_SRC_ALPHA;
        sun->DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        sun->BlendOp = D3D12_BLEND_OP_ADD;
        sun->SrcBlendAlpha = D3D12_BLEND_ONE;
        sun->DestBlendAlpha = D3D12_BLEND_ZERO;
        sun->BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }
    description->NumRenderTargets = 4;
}

/* The pipeline that takes a draw's triangles in, built right after the game's
 * own one (also on the compile workers). NULL for draws that never need it. */
static ID3D12PipelineState* ld_rt_build_capture_pso(const char* vertexSource, const char* pixelSource,
                                                    const render_state_t* renderState,
                                                    const rsx_vertex_layout_plan* layout, int packedPayload)
{
    ID3DBlob* const geometryShader =
        strstr(vertexSource, k_ld_vs_more_outputs) ? g_ld_rt.geometryShaderMore : g_ld_rt.geometryShader;
    if (!renderState->gi_receiver || !geometryShader)
    {
        return NULL;
    }
    /* Clip space before the viewport transform and its jitter. */
    static const char before[] = "Out.pos = float4(_p.xyz * vp_posscale.xyz + _p.w * vp_posoffset.xyz, _p.w);";
    static const char after[] = "Out.pos = _p;";
    const char* place = strstr(vertexSource, before);
    if (!place || strstr(vertexSource, "rsx_vtex"))
    {
        return NULL;
    }
    char* vertexText = (char*)malloc(strlen(vertexSource) + 1u);
    const int holes = strstr(pixelSource, "discard") != NULL;
    const size_t pixelLength = sizeof(k_ld_rt_cell_hlsl) + 32u + strlen(pixelSource);
    char* pixelText = (char*)malloc(pixelLength);
    ID3DBlob* vertexShader = NULL;
    ID3DBlob* pixelShader = NULL;
    if (vertexText && pixelText)
    {
        memcpy(vertexText, vertexSource, (size_t)(place - vertexSource));
        strcpy(vertexText + (place - vertexSource), after);
        strcat(vertexText + (place - vertexSource), place + sizeof(before) - 1u);
        /* With HDR and without holes it is the scene's own text, which is compiled already. */
        snprintf(pixelText, pixelLength, "%s%s%s", holes || !renderState->rt_fp16 || renderState->reflects ? "#define RT_CELL 1\n" : "",
                 holes ? k_ld_rt_cell_hlsl : "", pixelSource);
        vertexShader = ld_dlss_compile(vertexText, "main", "vs_5_0", 'V');
        pixelShader = vertexShader ? ld_dlss_compile(pixelText, "main", "ps_5_0", 'P') : NULL;
    }
    free(vertexText);
    free(pixelText);
    ID3D12PipelineState* pipeline = NULL;
    if (vertexShader && pixelShader)
    {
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
        description.pRootSignature = g.rootsig_x;
        description.VS.pShaderBytecode = vertexShader->lpVtbl->GetBufferPointer(vertexShader);
        description.VS.BytecodeLength = vertexShader->lpVtbl->GetBufferSize(vertexShader);
        description.GS.pShaderBytecode = geometryShader->lpVtbl->GetBufferPointer(geometryShader);
        description.GS.BytecodeLength = geometryShader->lpVtbl->GetBufferSize(geometryShader);
        description.PS.pShaderBytecode = pixelShader->lpVtbl->GetBufferPointer(pixelShader);
        description.PS.BytecodeLength = pixelShader->lpVtbl->GetBufferSize(pixelShader);
        description.InputLayout.pInputElementDescs = elementCount ? elements : NULL;
        description.InputLayout.NumElements = elementCount;
        for (u32 target = 0; target < 3; target++)
        {
            description.BlendState.RenderTarget[target].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }
        description.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        description.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        description.SampleMask = 0xFFFFFFFFu;
        description.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        description.NumRenderTargets = 3;
        description.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        description.RTVFormats[1] = DXGI_FORMAT_R10G10B10A2_UNORM;
        description.RTVFormats[2] = DXGI_FORMAT_R11G11B10_FLOAT;
        description.DSVFormat = DXGI_FORMAT_UNKNOWN;
        description.SampleDesc.Count = 1;
        const HRESULT result = g.dev->lpVtbl->CreateGraphicsPipelineState(g.dev, &description, &IID_ID3D12PipelineState,
                                                                          (void**)&pipeline);
        if (FAILED(result))
        {
            static u32 logged = 0;
            if (logged++ < 4)
            {
                fprintf(stderr, "[rt] a capture pipeline was not made (0x%08lX)\n", (unsigned long)result);
            }
            pipeline = NULL;
        }
    }
    ld_dlss_release(vertexShader);
    ld_dlss_release(pixelShader);
    return pipeline;
}

/* ---------------------------------------------------------------------------
 * Start and end
 * -----------------------------------------------------------------------*/

/* Before the root signature and the first pipeline are made. */
static void ld_rt_start(void)
{
    ld_rt_state* rt = &g_ld_rt;
    memset(rt, 0, sizeof(*rt));
    if (!ld_rt_captures())
    {
        rsx_rtgi_possible(g.dev, rt->status, sizeof(rt->status));      /* for the menu */
        return;
    }
    if (!rsx_rtgi_start(g.dev, g.list, rt->status, sizeof(rt->status)))
    {
        fprintf(stderr, "[rt] ray traced light: not available, %s\n", rt->status);
        return;
    }
    UINT64 frequency = 0;
    if (SUCCEEDED(g.queue->lpVtbl->GetTimestampFrequency(g.queue, &frequency)))
    {
        rsx_rtgi_clock(frequency);
    }
    rt->geometryShader = ld_dlss_compile(k_ld_rt_gs_hlsl, "main", "gs_5_0", 'V');
    char* more = (char*)malloc(sizeof(k_ld_rt_gs_hlsl) + 32u);
    if (more)
    {
        snprintf(more, sizeof(k_ld_rt_gs_hlsl) + 32u, "#define RT_MORE 1\n%s", k_ld_rt_gs_hlsl);
        rt->geometryShaderMore = ld_dlss_compile(more, "main", "gs_5_0", 'V');
        free(more);
    }
    if (!rt->geometryShader || !rt->geometryShaderMore)
    {
        snprintf(rt->status, sizeof(rt->status), "its geometry shader could not be built");
        fprintf(stderr, "[rt] ray traced light: not available, %s\n", rt->status);
        rsx_rtgi_stop();
        return;
    }
    static const DXGI_FORMAT formats[3] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R10G10B10A2_UNORM,
                                           DXGI_FORMAT_R11G11B10_FLOAT};
    for (u32 index = 0; index < 3; index++)
    {
        D3D12_RENDER_TARGET_VIEW_DESC view;
        memset(&view, 0, sizeof(view));
        view.Format = formats[index];
        view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        g.dev->lpVtbl->CreateRenderTargetView(g.dev, rsx_rtgi_picture(index), &view, rtv_handle(RTV_RT_CELLS + index));
    }
    static const DXGI_FORMAT beside[3] = {DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                          DXGI_FORMAT_R10G10B10A2_UNORM};       /* ld_rt_apply_targets's */
    for (u32 index = 0; index < 6; index++)
    {
        D3D12_RENDER_TARGET_VIEW_DESC view;
        memset(&view, 0, sizeof(view));
        view.Format = index < 3u ? beside[index] : k_ld_rt_mirror_formats[index - 3u];
        view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        g.dev->lpVtbl->CreateRenderTargetView(g.dev, NULL, &view, rtv_handle(RTV_RT_NOTHING + index));
    }
    rt->wanted = 1;
    rt->reset = 1;
    rt->list = 1;
    fprintf(stderr, "[rt] ray traced light: on (NVIDIA RTXGI, %u probes x %u)\n", 24u * 24u * 10u, 3u);
}

/* At shutdown: the GPU is idle. */
static void ld_rt_stop(void)
{
    ld_rt_state* rt = &g_ld_rt;
    for (u32 entryIndex = 0; entryIndex < g.n_psos; entryIndex++)
    {
        ld_dlss_release((void*)g.psos[entryIndex].capture_pso);
        g.psos[entryIndex].capture_pso = NULL;
    }
    ld_dlss_release(rt->geometryShader);
    ld_dlss_release(rt->geometryShaderMore);
    for (u32 set = 0; set < 2; set++)
    {
        ld_dlss_release(rt->images[set].response);
        ld_dlss_release(rt->images[set].sun);
        ld_dlss_release(rt->images[set].normals);
        ld_dlss_release(rt->images[set].lit);
        ld_dlss_release(rt->images[set].own);
        ld_dlss_release(rt->images[set].noise);
        for (u32 index = 0; index < 3; index++)
        {
            ld_dlss_release(rt->images[set].mirror[index]);
        }
    }
    ld_dlss_release(rt->calmPipeline);
    memset(rt, 0, sizeof(*rt));
    rsx_rtgi_stop();
}

/* ------------------------------------------------------------------------ */
#else /* LD_RT_DRAWING: the second time, behind rsx_live_draw_ao.h */

/* A new command list: what a buffer's state was in the last one does not count. */
static void ld_rt_new_list(void)
{
    g_ld_rt.list++;
}

static void ld_rt_release_images(ld_rt_images* images)
{
    ID3D12Resource** textures[9] = {&images->response, &images->sun, &images->normals, &images->lit, &images->own,
                                    &images->noise, &images->mirror[0], &images->mirror[1], &images->mirror[2]};
    if (g_ld_rt.mirrorWaiting && &g_ld_rt.images[g_ld_rt.mirrorSet] == images)
    {
        g_ld_rt.mirrorWaiting = 0;
    }
    for (u32 index = 0; index < 9; index++)
    {
        if (*textures[index])
        {
            retire_texture(*textures[index]);
            *textures[index] = NULL;
        }
    }
    images->width = 0;
    images->noiseFailed = 0;
    images->mirrorFailed = 0;
    images->noisePicture = 0;
    images->calm = 0;
}

/* The pictures beside a scene of this size: made when there are none yet, in
 * place of the ones not used for longest. Their index, or -1. */
static int ld_rt_images_for(u32 width, u32 height, DXGI_FORMAT format)
{
    ld_rt_state* rt = &g_ld_rt;
    for (u32 set = 0; set < 2; set++)
    {
        if (rt->images[set].width == width && rt->images[set].height == height && rt->images[set].format == format)
        {
            rt->images[set].usedAt = rt->scenes;
            return (int)set;
        }
    }
    if (rt->failedWidth == width && rt->failedHeight == height && g_ld_frames - rt->failedAt < 600u)
    {
        return -1;
    }
    const u32 set = rt->images[0].width && (!rt->images[1].width || rt->images[1].usedAt < rt->images[0].usedAt) ? 1u : 0u;
    ld_rt_images* images = &rt->images[set];
    ld_rt_release_images(images);
    const DXGI_FORMAT beside = DXGI_FORMAT_R10G10B10A2_UNORM;
    images->response = ld_dlss_texture(width, height, beside, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                       D3D12_RESOURCE_STATE_RENDER_TARGET, L"rt response");
    images->sun = ld_dlss_texture(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                  D3D12_RESOURCE_STATE_RENDER_TARGET, L"rt sun");
    images->normals = ld_dlss_texture(width, height, beside, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                      D3D12_RESOURCE_STATE_RENDER_TARGET, L"rt normals");
    images->lit = ld_dlss_texture(width, height, format, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"rt lit scene");
    images->own = ld_dlss_texture(width, height, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"rt light's part");
    if (!images->response || !images->sun || !images->normals || !images->lit || !images->own)
    {
        ld_rt_release_images(images);
        rt->failedWidth = width;
        rt->failedHeight = height;
        rt->failedAt = g_ld_frames;
        fprintf(stderr, "[rt] no room for a scene at %ux%u\n", width, height);
        return -1;
    }
    g.dev->lpVtbl->CreateRenderTargetView(g.dev, images->response, NULL, rtv_handle(RTV_RT_SCENE + set * 3u));
    g.dev->lpVtbl->CreateRenderTargetView(g.dev, images->sun, NULL, rtv_handle(RTV_RT_SCENE + set * 3u + 1u));
    srv_write(SRV_RT_OWN + set, images->own);
    srv_write(SRV_RT_RESPONSE + set, images->response);
    srv_write(SRV_RT_NORMALS + set, images->normals);
    srv_write(SRV_RT_CALM + set, images->lit);
    ld_dlss_uav_write(UAV_RT_CALM + set, images->lit);
    g.dev->lpVtbl->CreateRenderTargetView(g.dev, images->normals, NULL, rtv_handle(RTV_RT_SCENE + set * 3u + 2u));
    images->width = width;
    images->height = height;
    images->format = format;
    images->usedAt = rt->scenes;
    fprintf(stderr, "[rt] scene at %ux%u\n", width, height);
    return (int)set;
}

/* Whether noise that goes into these images' scene can be taken out again. */
static int ld_rt_noise_ready(u32 set)
{
    ld_rt_state* rt = &g_ld_rt;
    ld_rt_images* images = &rt->images[set];
    if (!images->noise && !images->noiseFailed)
    {
        images->noise = ld_dlss_texture(images->width, images->height, DXGI_FORMAT_R10G10B10A2_UNORM,
                                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                        L"rt noise");
        images->noiseFailed = !images->noise;
        if (images->noise)
        {
            srv_write(SRV_RT_NOISE + set, images->noise);
        }
    }
    if (!rt->calmPipeline && !rt->calmFailed)
    {
        rt->calmPipeline = ld_dlss_compute_pipeline(k_ld_rt_calm_hlsl, NULL, 0);
        rt->calmFailed = !rt->calmPipeline;
    }
    return images->noise && rt->calmPipeline;
}

/* Whether there are pictures for the mirrored rays beside these images' scene. */
static int ld_rt_mirror_ready(u32 set)
{
    static const wchar_t* const names[3] = {L"rt mirror share", L"rt mirror records", L"rt mirror taken"};
    ld_rt_images* images = &g_ld_rt.images[set];
    if (images->mirror[0] || images->mirrorFailed)
    {
        return images->mirror[0] != NULL;
    }
    for (u32 index = 0; index < 3; index++)
    {
        images->mirror[index] = ld_dlss_texture(images->width, images->height, k_ld_rt_mirror_formats[index],
                                                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                names[index]);
        images->mirrorFailed |= !images->mirror[index];
    }
    for (u32 index = 0; index < 3; index++)
    {
        if (images->mirrorFailed)
        {
            ld_dlss_release(images->mirror[index]);
            images->mirror[index] = NULL;
            continue;
        }
        g.dev->lpVtbl->CreateRenderTargetView(g.dev, images->mirror[index], NULL, rtv_handle(RTV_RT_MIRROR + set * 3u + index));
    }
    fprintf(stderr, "[rt] pictures for mirrored rays at %ux%u%s\n", images->width, images->height,
            images->mirrorFailed ? ": no room" : "");
    return !images->mirrorFailed;
}

/* `lit` can be written again. */
static void ld_rt_calm_ends(ld_rt_images* images)
{
    if (images->calm)
    {
        D3D12_RESOURCE_BARRIER barrier;
        ld_dlss_barrier(&barrier, images->lit, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
        images->calm = 0;
    }
}

/* Whether the scene in surface `index` has the noise of one ray a pixel in it
 * and it is known what that is: which of the images, + 1. */
static u32 ld_rt_noise_in(u32 index)
{
    const surface_t* surface = &g.surfaces[index];
    for (u32 set = 0; set < 2 && surface->noise_picture && surface->noise_picture == surface->dlss_picture; set++)
    {
        const ld_rt_images* images = &g_ld_rt.images[set];
        if (images->width && images->noisePicture == surface->noise_picture && images->format == surface->fmt &&
            images->width == ld_surface_x(surface, surface->w) && images->height == ld_surface_scaled(surface, surface->h))
        {
            return set + 1u;
        }
    }
    return 0;
}

/* Surface `index` (in RENDER_TARGET, left there) as the probes' light would have
 * lit it, if there is noise in it: the slot that has it, else 0. What was drawn
 * over it since, glows and smoke, stays. Needs LD_RT_CALM_TABLES free descriptor
 * tables; changes the list's descriptor heaps and compute state. */
static u32 ld_rt_calm(u32 index)
{
    const u32 set = ld_rt_noise_in(index);
    if (!set)
    {
        return 0;
    }
    ld_rt_images* images = &g_ld_rt.images[set - 1u];
    const surface_t* surface = &g.surfaces[index];
    const u32 slot = SRV_RT_CALM + set - 1u;
    if (images->calm && images->calmOf == index && images->calmGeneration == surface->last_write_generation)
    {
        return slot;
    }
    ld_rt_calm_ends(images);
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES write = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const D3D12_RESOURCE_STATES target = D3D12_RESOURCE_STATE_RENDER_TARGET;
    D3D12_RESOURCE_BARRIER barriers[3];
    ld_dlss_barrier(&barriers[0], surface->tex, target, read);
    ld_dlss_barrier(&barriers[1], images->noise, write, read);
    g.list->lpVtbl->ResourceBarrier(g.list, 2, barriers);
    u32 slots[SRV_TABLE_SIZE];
    for (u32 slotIndex = 0; slotIndex < SRV_TABLE_SIZE; slotIndex++)
    {
        slots[slotIndex] = slotIndex < LD_DLSS_UAV_IN_TABLE ? SRV_WHITE : UAV_RT_CALM + set - 1u;
    }
    slots[0] = SRV_SURFACE_BASE + index;
    slots[6] = SRV_RT_NOISE + set - 1u;
    float constants[LD_DLSS_COMPUTE_CONSTANTS];
    memset(constants, 0, sizeof(constants));
    constants[16] = (float)images->width;
    constants[17] = (float)images->height;
    ld_dlss_dispatch(g_ld_rt.calmPipeline, slots, constants, images->width, images->height);
    ld_dlss_barrier(&barriers[0], surface->tex, read, target);
    ld_dlss_barrier(&barriers[1], images->noise, read, write);
    ld_dlss_barrier(&barriers[2], images->lit, write, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    g.list->lpVtbl->ResourceBarrier(g.list, 3, barriers);
    images->calm = 1;
    images->calmOf = index;
    images->calmGeneration = surface->last_write_generation;
    return slot;
}

/* Right before a draw into `target` that reads `sources`: the first of them
 * with noise in it (`source`) as ld_rt_calm makes it, in the slot this returns.
 * Not where it goes from one scene buffer into another: that is its way to Ray
 * Reconstruction; and not `finished`, which has been through that. */
static u32 ld_rt_calm_source(u32 target, u32 finished, const u32* sources, u32 sourceCount, u32* source)
{
    if (!g.dlss_w || ld_surface_is_scene(g.surfaces[target].w, g.surfaces[target].h))
    {
        return 0;
    }
    for (u32 sourceIndex = 0; sourceIndex < sourceCount; sourceIndex++)
    {
        const u32 slot = sources[sourceIndex] == finished ? 0u : ld_rt_calm(sources[sourceIndex]);
        if (slot)
        {
            *source = sources[sourceIndex];
            return slot;
        }
    }
    return 0;
}

static void ld_rt_forget_things(void)
{
    ld_rt_state* rt = &g_ld_rt;
    memset(rt->things, 0, sizeof(rt->things));
    memset(rt->heads, 0, sizeof(rt->heads));
    rt->thingCount = 0;
    rt->cellsKept = 0;
    rt->keptCount = 0;
    rt->keptChanged = 1;
}

/* ---------------------------------------------------------------------------
 * The camera
 * -----------------------------------------------------------------------*/

/* The rows this draw's position is multiplied by last; 0 when it does not say. */
static const u32 (*ld_rt_rows(int* skinned))[4]
{
    const rsx_vp_position_analysis* analysis = ld_vp_position_get();
    if (!analysis || analysis->matrix < 0 || analysis->matrix + 4 > RSX_DSP_NUM_CONSTANTS || analysis->flat)
    {
        return NULL;
    }
    *skinned = analysis->indexed != 0;
    return (const u32(*)[4])g.rsx.constants[analysis->matrix];
}

/* The game works out the same camera more than once, for what stands in the
 * world and for people, and the last digits come out different. */
static int ld_rt_same_camera(const u32 (*one)[4], const u32 (*other)[4])
{
    if (memcmp(one, other, 4 * sizeof(one[0])) == 0)
    {
        return 1;
    }
    float first[4][4];
    float second[4][4];
    memcpy(first, one, sizeof(first));
    memcpy(second, other, sizeof(second));
    for (u32 row = 0; row < 4; row++)
    {
        for (u32 column = 0; column < 4; column++)
        {
            const float allowed = column == 3 ? 0.01f + 1.0e-5f * fabsf(first[row][3]) : 1.0e-4f;
            if (!(fabsf(first[row][column] - second[row][column]) <= allowed))
            {
                return 0;
            }
        }
    }
    return 1;
}

/* Every draw with a depth votes, also the ones that write no colour: the rows
 * most of them share are the camera's. What stands in the world without a
 * placement of its own has them as they are, and so have people. */
static void ld_rt_vote(void)
{
    ld_rt_state* rt = &g_ld_rt;
    int skinned = 0;
    const u32(*rows)[4] = ld_rt_rows(&skinned);
    if (!rows)
    {
        return;
    }
    u32 index = 0;
    while (index < rt->cameraCount && !ld_rt_same_camera((const u32(*)[4])rt->cameras[index], rows))
    {
        index++;
    }
    if (index == LD_RT_CAMERAS)
    {
        return;
    }
    if (index == rt->cameraCount)
    {
        memcpy(rt->cameras[index], rows, sizeof(rt->cameras[index]));
        rt->cameraVotes[index] = 0;
        rt->cameraCount++;
    }
    rt->cameraVotes[index]++;
    if (index != rt->cameraNow && rt->cameraVotes[index] > rt->cameraVotes[rt->cameraNow])
    {
        rt->cameraNow = index;
        rt->cameraValid = 0;
        rt->spoiled |= rt->painted;
    }
}

/* clip (x, y, w, 1) -> world, from `camera`. Not by way of the whole matrix: its
 * z and w rows differ only by the near plane. */
static int ld_rt_camera(void)
{
    ld_rt_state* rt = &g_ld_rt;
    if (rt->cameraValid)
    {
        return 1;
    }
    if (!rt->cameraCount)
    {
        return 0;
    }
    float rows[4][4];
    memcpy(rows, rt->cameras[rt->cameraNow], sizeof(rows));
    ld_dlss_matrix forward;
    ld_dlss_matrix back;
    memset(&forward, 0, sizeof(forward));
    static const u32 taken[3] = {0, 1, 3};
    for (u32 row = 0; row < 3; row++)
    {
        for (u32 column = 0; column < 4; column++)
        {
            forward.m[row][column] = rows[taken[row]][column];
        }
    }
    forward.m[3][3] = 1.0;
    if (!ld_dlss_invert(&forward, &back))
    {
        return 0;
    }
    for (u32 row = 0; row < 3; row++)
    {
        for (u32 column = 0; column < 4; column++)
        {
            rt->clipToWorld[row][column] = (float)back.m[row][column];
            if (!(fabs(back.m[row][column]) < 1.0e7))
            {
                return 0;
            }
        }
    }
    memcpy(rt->back, back.m, sizeof(rt->back));
    rt->cameraValid = 1;
    return 1;
}

/* Everything the rays read is written again from here on. */
static void ld_rt_begin_writing(void)
{
    ld_rt_state* rt = &g_ld_rt;
    if (rt->writing)
    {
        return;
    }
    rt->writing = 1;
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_BARRIER barriers[4];
    u32 count = 0;
    for (u32 index = 0; index < 3u && rt->ready; index++)      /* the pictures were read before */
    {
        ld_dlss_barrier(&barriers[count++], rsx_rtgi_picture(index), read, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    if (rt->cornersList == rt->list)
    {
        ld_dlss_barrier(&barriers[count++], rsx_rtgi_corners(), read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    if (count)
    {
        g.list->lpVtbl->ResourceBarrier(g.list, count, barriers);
    }
}

static void ld_rt_new_scene(u32 depthSlot)
{
    ld_rt_state* rt = &g_ld_rt;
    if (rt->frame != g_ld_frames && rt->quiet && --rt->quiet == 0u)
    {
        rt->reset = 1;
    }
    rt->frame = g_ld_frames;
    rt->depthSlot = depthSlot;
    rt->surface = 0;
    rt->outcome = LD_AO_PENDING;
    rt->cameraCount = 0;
    rt->cameraNow = 0;
    rt->cameraValid = 0;
    rt->painted = 0;
    rt->spoiled = 0;
    rt->mirrorWaiting = 0;
}

/* A clear of the depth buffer at this guest address: another scene begins. */
static void ld_rt_follow_clear(u32 location, u32 offset)
{
    const u32 depthSlot = g_ld_rt.depthSlot;
    if (depthSlot && (g.zdepths[depthSlot - 1u].location & ~LD_ZETA_FULL) == location &&
        g.zdepths[depthSlot - 1u].offset == offset)
    {
        ld_rt_new_scene(0);
    }
}

/* Before a draw into surface `target`, with depth buffer `depthSlot`, that reads
 * `sources`: whether the scene is to get its light first (ld_rt_take_step).
 * Goes by what ld_ao_before_draw goes by. */
static int ld_rt_stands(u32 depthSlot);
static int ld_rt_before_draw(u32 target, u32 depthSlot, const u32* sources, u32 sourceCount)
{
    ld_rt_state* rt = &g_ld_rt;
    rt->kind = LD_AO_OVERLAY;
    if (!ld_rt_on())
    {
        return 0;
    }
    if (!ld_rt_captures())
    {
        rt->asleep = 1;
        rt->surface = 0;
        return 0;
    }
    if (rt->asleep)
    {
        rt->asleep = 0;
        rt->reset = 1;                /* whatever it remembers is from before */
        ld_rt_new_scene(0);
    }
    if (!rsx_dsp_reg(&g.rsx, M_COLOR_MASK))
    {
        /* The depth before the colour: good for a vote on the camera. */
        if (depthSlot && ld_surface_is_scene(g.surfaces[target].w, g.surfaces[target].h) &&
            ld_ao_draw_kind() != LD_AO_OVERLAY)
        {
            if (rt->depthSlot != depthSlot || rt->frame != g_ld_frames)
            {
                ld_rt_new_scene(depthSlot);
            }
            ld_rt_vote();
        }
        return 0;
    }
    const int pending = rt->surface && rt->outcome == LD_AO_PENDING;
    for (u32 sourceIndex = 0; sourceIndex < sourceCount && pending; sourceIndex++)
    {
        if (sources[sourceIndex] == rt->surface - 1u)
        {
            return 1;
        }
    }
    const surface_t* surface = &g.surfaces[target];
    if (!ld_surface_is_scene(surface->w, surface->h))
    {
        return 0;
    }
    const u32 kind = depthSlot ? ld_ao_draw_kind() : LD_AO_OVERLAY;
    if (kind == LD_AO_OVERLAY)
    {
        return pending && rt->surface == target + 1u && !ld_scene_unfinished();
    }
    if (rt->depthSlot != depthSlot || rt->frame != g_ld_frames)
    {
        ld_rt_new_scene(depthSlot);
    }
    if (rt->outcome != LD_AO_PENDING)
    {
        rt->statLate += rt->outcome == LD_AO_APPLIED && rt->surface == target + 1u;
        return 0;
    }
    rt->kind = kind;
    ld_rt_vote();
    if (!rt->surface)
    {
        /* The first thing in it. */
        rt->scenes++;
        rt->statScenes++;
        rt->cellsMoving = 0;
        rt->movingCount = 0;
        rt->known = 0;
        rt->fresh = 0;
        rt->news = 0;
        rt->keptBefore = rt->keptCount;
        rt->coloured = 0;
        rt->ambientCount = 0;
        rt->worldTriangles = 0;
        rt->mappedTriangles = 0;
        rt->solidTriangles = 0;
        const int set = ld_rt_images_for(ld_surface_x(surface, surface->w), ld_surface_scaled(surface, surface->h),
                                         surface->fmt);
        if (set < 0)
        {
            rt->outcome = LD_AO_LEFT_OUT;
            rt->kind = LD_AO_OVERLAY;
            return 0;
        }
        rt->images_at = (u32)set;
        static const float nothing[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        for (u32 index = 0; index < 3; index++)
        {
            g.list->lpVtbl->ClearRenderTargetView(g.list, rtv_handle(RTV_RT_SCENE + rt->images_at * 3u + index), nothing, 0,
                                                  NULL);
        }
        rt->sunCount = 0;
        rt->sunlit = 0;
    }
    rt->surface = target + 1u;
    return 0;
}

/* The more render targets of a draw whose pipeline has them, behind rtvs[0]: three
 * for the light, three for mirrored rays. How many are to be bound in all. */
static u32 ld_rt_targets(u32 target, u32 depthSlot, D3D12_CPU_DESCRIPTOR_HANDLE* rtvs)
{
    ld_rt_state* rt = &g_ld_rt;
    const psocache_t* entry = &g.psos[g_ld_current_pso.entry];
    if (!entry->gi_receiver && !entry->reflects)
    {
        return 1;
    }
    const surface_t* surface = &g.surfaces[target];
    const u32 width = ld_surface_x(surface, surface->w);
    const u32 height = ld_surface_scaled(surface, surface->h);
    int set = (int)rt->images_at;
    if (!rt->images[set].width || rt->images[set].width != width || rt->images[set].height != height ||
        rt->images[set].format != surface->fmt)
    {
        set = ld_rt_images_for(width, height, surface->fmt);
        if (set < 0 && !entry->reflects)
        {
            return 1;
        }
    }
    u32 count = 1;
    for (u32 index = 0; index < 3 && entry->gi_receiver; index++)
    {
        rtvs[count++] = rtv_handle(set < 0 ? RTV_RT_NOTHING + index : RTV_RT_SCENE + (u32)set * 3u + index);
    }
    if (!entry->reflects)
    {
        return count;
    }
    /* Before the scene's light all wait for it: it makes the structure the rays go through.
     * What comes after it can only be of the same place, and in pictures of the same size. */
    u32 waits = 0;
    if (set >= 0 && rt->outcome == LD_AO_PENDING && rt->frame == g_ld_frames && rt->surface == target + 1u &&
        rt->depthSlot == depthSlot)
    {
        waits = LD_RT_WAITS_SCENE;
    }
    else if (set >= 0 && rt->outcome != LD_AO_PENDING && ld_rt_stands(depthSlot) && (u32)set == rt->images_at)
    {
        waits = LD_RT_WAITS_LATE;
    }
    if (rt->mirrorWaiting && (rt->mirrorWaiting != waits || rt->mirrorSurface != target + 1u || rt->mirrorSet != (u32)set ||
                              rt->mirrorDepth != depthSlot))
    {
        waits = 0;
    }
    waits = waits && ld_rt_mirror_ready((u32)set) ? waits : 0u;
    rt->statMirrorDraws++;
    rt->statMirrorNone += !waits;
    if (waits && !rt->mirrorWaiting)
    {
        static const float nothing[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        for (u32 index = 0; index < 3; index++)       /* all: two are blended into */
        {
            g.list->lpVtbl->ClearRenderTargetView(g.list, rtv_handle(RTV_RT_MIRROR + (u32)set * 3u + index), nothing, 0, NULL);
        }
        rt->mirrorWaiting = waits;
        rt->mirrorSurface = target + 1u;
        rt->mirrorSet = (u32)set;
        rt->mirrorDepth = depthSlot;
    }
    for (u32 index = 0; index < 3; index++)
    {
        rtvs[count++] = rtv_handle(waits ? RTV_RT_MIRROR + (u32)set * 3u + index : RTV_RT_NOTHING + 3u + index);
    }
    return count;
}

/* ---------------------------------------------------------------------------
 * Taking the triangles in
 * -----------------------------------------------------------------------*/

/* Where an object stands: clip -> world after object -> clip. */
static void ld_rt_placement(const u32 (*rowBits)[4], float placement[3][4])
{
    float rows[4][4];
    memcpy(rows, rowBits, sizeof(rows));
    static const u32 taken[3] = {0, 1, 3};
    for (u32 row = 0; row < 3; row++)
    {
        const double* back = g_ld_rt.back[row];
        for (u32 column = 0; column < 4; column++)
        {
            double sum = column == 3 ? back[3] : 0.0;
            for (u32 index = 0; index < 3; index++)
            {
                sum += back[index] * (double)rows[taken[index]][column];
            }
            placement[row][column] = (float)sum;
        }
    }
}

static int ld_rt_same_placement(const float one[3][4], const float other[3][4])
{
    for (u32 row = 0; row < 3; row++)
    {
        for (u32 column = 0; column < 4; column++)
        {
            /* What is left of rounding: a twentieth of a unit (5 mm) in place, 1 in 2000 in turn and size. */
            if (!(fabsf(one[row][column] - other[row][column]) <= (column == 3 ? 0.05f : 0.0005f)))
            {
                return 0;
            }
        }
    }
    return 1;
}

/* Draws `count` corners, with the vertex and index buffers bound, into `count` /
 * 3 cells from `first`. Changes the pipeline, the targets and the viewport. */
static void ld_rt_paint(ID3D12PipelineState* pipeline, u32 first, int indexed, u32 count, int unlit)
{
    ld_rt_begin_writing();
    const u32 across = RSX_RTGI_CELLS_ACROSS;
    const u32 rows = RSX_RTGI_KEPT_ROWS + RSX_RTGI_MOVING_ROWS;
    struct {
        float clipToWorld[3][4];
        u32 first;
        u32 across;
        float down;
        float farthest;
    } constants;
    memcpy(constants.clipToWorld, g_ld_rt.clipToWorld, sizeof(constants.clipToWorld));
    constants.first = first;
    constants.across = across;
    constants.down = (float)rows;
    constants.farthest = unlit ? 300.0f : 1.0e8f;
    const D3D12_VIEWPORT viewport = {0.0f, 0.0f, (float)(across * RSX_RTGI_CELL), (float)(rows * RSX_RTGI_CELL), 0.0f, 1.0f};
    const D3D12_RECT scissor = {0, 0, (LONG)(across * RSX_RTGI_CELL), (LONG)(rows * RSX_RTGI_CELL)};
    const D3D12_CPU_DESCRIPTOR_HANDLE targets[3] = {rtv_handle(RTV_RT_CELLS), rtv_handle(RTV_RT_CELLS + 1u),
                                                    rtv_handle(RTV_RT_CELLS + 2u)};
    ID3D12Resource* corners = rsx_rtgi_corners();
    g.list->lpVtbl->SetPipelineState(g.list, pipeline);
    g.list->lpVtbl->SetGraphicsRoot32BitConstants(g.list, LD_RT_ROOT_CONSTANTS, 16, &constants, 0);
    g.list->lpVtbl->SetGraphicsRootUnorderedAccessView(g.list, LD_RT_ROOT_CORNERS,
                                                       corners->lpVtbl->GetGPUVirtualAddress(corners));
    g.list->lpVtbl->OMSetRenderTargets(g.list, 3, targets, FALSE, NULL);
    g.list->lpVtbl->RSSetViewports(g.list, 1, &viewport);
    g.list->lpVtbl->RSSetScissorRects(g.list, 1, &scissor);
    if (indexed)
    {
        g.list->lpVtbl->DrawIndexedInstanced(g.list, count, 1, 0, 0, 0);
    }
    else
    {
        g.list->lpVtbl->DrawInstanced(g.list, count, 1, 0, 0);
    }
    g_ld_rt.cornersList = g_ld_rt.list;
    g_ld_rt.painted = 1;
    g_ld_rt.statDraws++;
    g_ld_rt.statTriangles += count / 3u;
}

/* The ball around geometry `key`; NULL when it has not been seen. */
static ld_rt_ball* ld_rt_find_ball(u64 key)
{
    for (u32 slot = (u32)(key ^ (key >> 32)) & (LD_RT_BALLS - 1u);; slot = (slot + 1u) & (LD_RT_BALLS - 1u))
    {
        ld_rt_ball* ball = &g_ld_rt.balls[slot];
        if (ball->key == key || !ball->key)
        {
            return ball;
        }
    }
}

/* Before ld_rt_after_draw, for a draw whose vertices are at hand: `position` is
 * the first one's place, the next one's is `stride` bytes on. */
static void ld_rt_note_shape(const u8* position, u32 stride, u32 count)
{
    ld_rt_state* rt = &g_ld_rt;
    const u64 key = g_ld_draw_geometry_key;
    if (rt->kind == LD_AO_OVERLAY || !key || !count)
    {
        return;
    }
    ld_rt_ball* ball = ld_rt_find_ball(key);
    if (ball->key)
    {
        return;
    }
    if (rt->ballCount >= LD_RT_BALLS / 2u)
    {
        memset(rt->balls, 0, sizeof(rt->balls));
        rt->ballCount = 0;
        ball = ld_rt_find_ball(key);
    }
    float low[3] = {1.0e30f, 1.0e30f, 1.0e30f};
    float high[3] = {-1.0e30f, -1.0e30f, -1.0e30f};
    for (u32 vertex = 0; vertex < count; vertex++)
    {
        float place[3];
        memcpy(place, position + (size_t)vertex * stride, sizeof(place));
        for (u32 axis = 0; axis < 3; axis++)
        {
            low[axis] = place[axis] < low[axis] ? place[axis] : low[axis];
            high[axis] = place[axis] > high[axis] ? place[axis] : high[axis];
        }
    }
    float square = 0.0f;
    for (u32 axis = 0; axis < 3; axis++)
    {
        ball->centre[axis] = 0.5f * (low[axis] + high[axis]);
        square += 0.25f * (high[axis] - low[axis]) * (high[axis] - low[axis]);
    }
    ball->key = key;
    ball->radius = square > 0.0f && square < 1.0e16f ? sqrtf(square) : 0.0f;
    rt->ballCount++;
}

static void ld_rt_place_ball(ld_rt_thing* thing)
{
    const ld_rt_ball* ball = ld_rt_find_ball(g_ld_draw_geometry_key);
    thing->radius = 0.0f;
    if (!ball->key || ball->radius <= 0.0f)
    {
        return;
    }
    float largest = 0.0f;
    for (u32 axis = 0; axis < 3; axis++)
    {
        const float* row = thing->placement[axis];
        thing->centre[axis] = row[0] * ball->centre[0] + row[1] * ball->centre[1] + row[2] * ball->centre[2] + row[3];
        const float size = sqrtf(thing->placement[0][axis] * thing->placement[0][axis] +
                                 thing->placement[1][axis] * thing->placement[1][axis] +
                                 thing->placement[2][axis] * thing->placement[2][axis]);
        largest = size > largest ? size : largest;
    }
    thing->radius = largest * ball->radius;
}

/* How far the camera is from the edge of a thing, when that is known. */
static float ld_rt_distance(const ld_rt_thing* thing)
{
    float squared = 0.0f;
    for (u32 axis = 0; axis < 3; axis++)
    {
        const float apart = thing->centre[axis] - g_ld_rt.clipToWorld[axis][3];
        squared += apart * apart;
    }
    return sqrtf(squared) - thing->radius;
}

/* Whether a thing is in the picture, and near: then the game would draw it if
 * it were still there. Right in front of the camera its middle says so, further
 * away only all of it. */
static int ld_rt_in_view(const ld_rt_thing* thing)
{
    if (thing->radius <= 0.0f)
    {
        return 0;
    }
    float rows[4][4];
    memcpy(rows, g_ld_rt.cameras[g_ld_rt.cameraNow], sizeof(rows));
    float at[4];
    float wide[2];
    for (u32 row = 0; row < 4; row++)
    {
        at[row] = rows[row][0] * thing->centre[0] + rows[row][1] * thing->centre[1] + rows[row][2] * thing->centre[2] +
                  rows[row][3];
        if (row < 2)
        {
            wide[row] = thing->radius * sqrtf(rows[row][0] * rows[row][0] + rows[row][1] * rows[row][1] +
                                              rows[row][2] * rows[row][2]);
        }
    }
    if (at[3] < 300.0f)
    {
        return at[3] > 2.0f && fabsf(at[0]) < 0.95f * at[3] && fabsf(at[1]) < 0.95f * at[3];
    }
    return at[3] > thing->radius + 2.0f && at[3] < 600.0f && fabsf(at[0]) + wide[0] < 0.95f * at[3] &&
           fabsf(at[1]) + wide[1] < 0.95f * at[3];
}

static void ld_rt_note_camera(ld_rt_thing* thing)
{
    for (u32 axis = 0; axis < 3; axis++)
    {
        thing->seenFrom[axis] = g_ld_rt.clipToWorld[axis][3];
    }
}

static ld_rt_thing* ld_rt_find_thing(u64 key, const float placement[3][4])
{
    ld_rt_state* rt = &g_ld_rt;
    for (u32 index = rt->heads[key & (LD_RT_HASH_SLOTS - 1u)]; index; index = rt->things[index - 1u].next)
    {
        ld_rt_thing* thing = &rt->things[index - 1u];
        if (thing->key == key && thing->state != LD_RT_FREE && ld_rt_same_placement(thing->placement, placement))
        {
            return thing;
        }
    }
    return NULL;
}

/* Whether either light from far away shines on what is being drawn. None does
 * on the sky. */
static int ld_rt_lit(const psocache_t* entry)
{
    for (u32 sun = 0; sun < 2; sun++)
    {
        float light[3];
        if (entry->rt_suns[sun] >= 0 && (u32)entry->rt_suns[sun] < g.fp_constants.count)
        {
            memcpy(light, g.fp_constants.values[entry->rt_suns[sun]], sizeof(light));
            if (light[0] > 0.0f || light[1] > 0.0f || light[2] > 0.0f)
            {
                return 1;
            }
        }
    }
    return 0;
}

/* How much a draw has to say about the light of a place. Plants -- cut out of
 * flat shapes, or lit the same whichever way they face -- often have a light of
 * their own, which comes from somewhere else than the one on the ground they
 * stand on; they decide only where there is hardly anything else. The same goes
 * for what has fewer triangles than a box: one card in a hall of cut-out walls. */
static u32 ld_rt_weight(const psocache_t* entry, u32 triangles)
{
    return entry->rt_flat || entry->rt_holes || triangles < 12u ? 1u : 16u;
}

/* What a draw of the world is lit with although no light shines on it: the
 * ambient colour, and a fifth of each light from far away, because the curve
 * the game shades with ends there and not at nothing. Counted for what such a
 * light does shine on (the sky has none), and not for plants that are given
 * less than no ambient light, a trick to colour them. */
static void ld_rt_vote_ambient(const psocache_t* entry, u32 triangles)
{
    ld_rt_state* rt = &g_ld_rt;
    float colour[3];
    memcpy(colour, g.fp_constants.values[entry->rt_ambient], sizeof(colour));
    float suns[2][3] = {{0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}};
    float lights = 0.0f;
    for (u32 sun = 0; sun < 2; sun++)
    {
        if (entry->rt_suns[sun] < 0 || (u32)entry->rt_suns[sun] >= g.fp_constants.count)
        {
            continue;
        }
        float light[3];
        memcpy(light, g.fp_constants.values[entry->rt_suns[sun]], sizeof(light));
        for (u32 channel = 0; channel < 3; channel++)
        {
            const float much = light[channel] > 0.0f ? light[channel] : 0.0f;
            lights += much;
            colour[channel] += LD_RT_DARKEST * much;
            suns[entry->rt_suns[1] >= 0 ? sun : 1u][channel] = much;
        }
    }
    if (!(lights > 0.0f) || !(colour[0] >= 0.0f) || !(colour[1] >= 0.0f) || !(colour[2] >= 0.0f))
    {
        return;
    }
    u32 index = 0;
    while (index < rt->ambientCount && fabsf(colour[0] - rt->ambients[index][0]) + fabsf(colour[1] - rt->ambients[index][1]) +
                                               fabsf(colour[2] - rt->ambients[index][2]) > 0.02f)
    {
        index++;
    }
    if (index == LD_RT_AMBIENTS)
    {
        return;
    }
    if (index == rt->ambientCount)
    {
        memcpy(rt->ambients[index], colour, sizeof(colour));
        memcpy(rt->ambientSuns[index], suns, sizeof(suns));
        rt->ambientVotes[index] = 0;
        rt->ambientCount++;
    }
    /* One for each draw and not for each triangle: the one large ground of a
     * place can have another ambient colour than everything on it. */
    rt->ambientVotes[index] += ld_rt_weight(entry, triangles);
}

static int ld_rt_same_sun(const float one[3], const float other[3])
{
    return one[0] * other[0] + one[1] * other[1] + one[2] * other[2] > 0.999f;
}

/* Where the main light on a draw of the world comes from. Here a hill says more
 * than a stone: shadows are seen on what is large. */
static void ld_rt_vote_sun(const psocache_t* entry, u32 triangles)
{
    ld_rt_state* rt = &g_ld_rt;
    const s16 colour = entry->rt_suns[1] >= 0 ? entry->rt_suns[1] : entry->rt_suns[0];
    if (!triangles || colour < 0 || (u32)colour >= g.fp_constants.count)
    {
        return;
    }
    float light[3];
    memcpy(light, g.fp_constants.values[colour], sizeof(light));
    if (!(light[0] > 0.0f || light[1] > 0.0f || light[2] > 0.0f))
    {
        return;
    }
    if (entry->rt_flat)
    {
        rt->sunlit = 1;               /* but its program does not read where from: that is the place of the draw before */
        return;
    }
    /* Every other lit vertex program takes it from there; 0 in the fourth place: from far away. */
    float from[4];
    memcpy(from, g.rsx.constants[12], sizeof(from));
    const float distant = sqrtf(from[0] * from[0] + from[1] * from[1] + from[2] * from[2]);
    if (from[3] != 0.0f || !(distant > 1.0e-3f) || !(distant < 1.0e6f))
    {
        return;
    }
    rt->sunlit = 1;
    const float towards[3] = {from[0] / distant, from[1] / distant, from[2] / distant};
    u32 index = 0;
    while (index < rt->sunCount && !ld_rt_same_sun(rt->suns[index], towards))
    {
        index++;
    }
    if (index == LD_RT_SUNS)
    {
        return;
    }
    if (index == rt->sunCount)
    {
        memcpy(rt->suns[index], towards, sizeof(towards));
        rt->sunVotes[index] = 0;
        rt->sunCount++;
    }
    rt->sunVotes[index] += ld_rt_weight(entry, triangles) * triangles;
}

/* A number for the vertices of a draw, from its entry in the geometry cache; 0:
 * not known. The game writes some meshes anew in the same place, so the place
 * says nothing about them. */
static u64 ld_rt_shape(const rsx_geom_entry* entry)
{
    if (!entry || !ld_rt_on())
    {
        return 0;
    }
    u64 shape = entry->n_spans;
    for (u32 index = 0; index < entry->n_spans; index++)
    {
        shape = rsx_geom_hash_u64(shape, entry->spans[index].hash);
    }
    return shape | 1u;
}

/* After a draw into the scene, with everything it was made with still bound.
 * `shape`: ld_rt_shape's. */
static void ld_rt_after_draw(int indexed, u32 count, u64 shape)
{
    ld_rt_state* rt = &g_ld_rt;
    if (rt->kind == LD_AO_OVERLAY || rt->quiet || !rsx_dsp_reg(&g.rsx, M_COLOR_MASK))
    {
        return;
    }
    const psocache_t* entry = &g.psos[g_ld_current_pso.entry];
    if (!entry->gi_receiver)
    {
        return;
    }
    const u32 triangles = count / 3u;
    if (entry->rt_kind == RSX_RTGI_WORLD && entry->rt_ambient >= 0 && (u32)entry->rt_ambient < g.fp_constants.count)
    {
        ld_rt_vote_ambient(entry, triangles);
        ld_rt_vote_sun(entry, triangles);
        rt->worldTriangles += triangles;
    }
    rt->mappedTriangles += entry->rt_kind == RSX_RTGI_LIGHT_MAPPED ? triangles : 0u;
    rt->solidTriangles += entry->rt_kind == RSX_RTGI_PERSON ? 0u : triangles;
    ID3D12PipelineState* pipeline = entry->capture_pso;
    const int unlit = entry->rt_kind == RSX_RTGI_WORLD && (entry->rt_suns[0] >= 0 || entry->rt_suns[1] >= 0) &&
                      !ld_rt_lit(entry) && !(entry->rt_flat && entry->rt_holes);
    if (!triangles || (rt->room && !ld_ao_rays()) || !ld_rt_camera())
    {
        return;
    }
    if (entry->rt_flat && g_ld_draw_geometry_key && ld_rt_find_ball(g_ld_draw_geometry_key)->radius > 2500.0f)
    {
        return;                          /* clouds, the haze at the horizon */
    }
    if (!pipeline)
    {
        rt->statMissing++;
        return;
    }
    const u32 cull = rsx_dsp_reg(&g.rsx, M_CULL_FACE_ENABLE) & 1u;
    const u32 blend = rsx_dsp_reg(&g.rsx, M_BLEND_ENABLE) & 1u;
    const int reversed = ((rsx_dsp_reg(&g.rsx, M_CULL_FACE) == 0x0404u) != (rsx_dsp_reg(&g.rsx, M_FRONT_FACE) == 0x0900u));
    const u32 flags = (cull ? 0u : RSX_RTGI_TWO_SIDED) | (entry->rt_holes ? RSX_RTGI_HOLES : 0u) |
                      (blend ? RSX_RTGI_BLENDED : 0u) | (cull && reversed ? RSX_RTGI_REVERSED : 0u) |
                      (entry->rt_flat && entry->rt_holes ? RSX_RTGI_LEAVES : 0u) |
                      (entry->rt_kind == RSX_RTGI_PERSON ? RSX_RTGI_PEOPLE : 0u);

    int skinned = 1;
    const u32(*rows)[4] = ld_rt_rows(&skinned);
    ld_rt_thing* thing = NULL;
    if (rows && !skinned && shape && g_ld_draw_geometry_key)
    {
        float placement[3][4];
        ld_rt_placement(rows, placement);
        const u64 key = rsx_geom_hash_u64(g_ld_draw_geometry_key, g_ld_current_pso.vp_hash);
        thing = ld_rt_find_thing(key, placement);
        if (thing && thing->drawn == rt->scenes)
        {
            rt->statSkipped++;           /* the same once more: another layer of paint */
            return;
        }
        if (thing && thing->shape != shape)
        {
            /* In the same place, but another shape: it moves after all. */
            rt->keptChanged |= thing->state == LD_RT_KEPT;
            thing->state = LD_RT_SEEN;
            thing->shape = shape;
            thing->still = 0;
            thing->drawn = rt->scenes;
        }
        else if (thing)
        {
            thing->drawn = rt->scenes;
            thing->still++;
            rt->news += thing->still == 1u;
            if (thing->state == LD_RT_KEPT && (!rt->strangeFrom || thing->keptAt < rt->strangeFrom))
            {
                rt->known++;
            }
            else
            {
                rt->fresh++;
            }
            if (thing->state == LD_RT_KEPT)
            {
                /* Its light may have changed (a lamp flickers): painted again once in a while, and less
                 * often for the occlusion alone, which only goes by its holes. */
                if (rt->scenes - thing->coloured >= (ld_rt_level() ? 8u : 60u) && rt->coloured < 24576u)
                {
                    rt->keptChanged |= thing->flags != flags;
                    if (unlit && fabsf(rt->clipToWorld[0][3] - thing->seenFrom[0]) +
                                         fabsf(rt->clipToWorld[1][3] - thing->seenFrom[1]) +
                                         fabsf(rt->clipToWorld[2][3] - thing->seenFrom[2]) > 50.0f)
                    {
                        rt->keptChanged = 1;     /* more of it may count as near now (RtCapture.farthest) */
                        ld_rt_note_camera(thing);
                    }
                    thing->flags = flags;
                    rt->coloured += triangles;
                    thing->coloured = rt->scenes;
                    ld_rt_paint(pipeline, thing->first, indexed, count, unlit);
                }
                else
                {
                    rt->statSkipped++;
                }
                return;
            }
            const int again = thing->count == triangles;     /* it has cells from before it moved */
            if (thing->still >= LD_RT_STILL && rt->keptCount < RSX_RTGI_MAX_PIECES &&
                (again || rt->cellsKept + triangles <= RSX_RTGI_KEPT_CELLS))
            {
                /* It stands where it stood: from now on it is kept. */
                if (!again)
                {
                    thing->first = rt->cellsKept;
                    thing->count = triangles;
                    rt->cellsKept += triangles;
                }
                thing->state = LD_RT_KEPT;
                thing->keptAt = rt->scenes;
                thing->flags = flags;
                thing->coloured = rt->scenes;
                thing->missing = 0;
                ld_rt_note_camera(thing);
                ld_rt_place_ball(thing);
                rt->keptCount++;
                rt->keptChanged = 1;
                ld_rt_paint(pipeline, thing->first, indexed, count, unlit);
                return;
            }
        }
        else
        {
            for (u32 index = rt->heads[key & (LD_RT_HASH_SLOTS - 1u)]; index && !thing; index = rt->things[index - 1u].next)
            {
                ld_rt_thing* old = &rt->things[index - 1u];
                if (old->key == key && old->state != LD_RT_KEPT && old->drawn != rt->scenes)
                {
                    thing = old;
                    memcpy(thing->placement, placement, sizeof(thing->placement));
                    thing->state = LD_RT_SEEN;
                    thing->shape = shape;
                    /* Somewhere else in the last scene: it was moving before. */
                    thing->since = old->drawn + 1u == rt->scenes ? old->since : rt->scenes;
                    thing->still = 0;
                    thing->drawn = rt->scenes;
                }
            }
            if (!thing && rt->thingCount < LD_RT_THINGS)
            {
                thing = &rt->things[rt->thingCount++];
                memset(thing, 0, sizeof(*thing));
                thing->key = key;
                memcpy(thing->placement, placement, sizeof(thing->placement));
                thing->state = LD_RT_SEEN;
                thing->shape = shape;
                thing->since = rt->scenes;
                thing->drawn = rt->scenes;
                u32* head = &rt->heads[key & (LD_RT_HASH_SLOTS - 1u)];
                thing->next = *head;
                *head = rt->thingCount;
            }
        }
    }
    if (rt->cellsMoving + triangles > RSX_RTGI_MOVING_CELLS || rt->movingCount >= RSX_RTGI_MAX_PIECES)
    {
        rt->statFull++;
        return;
    }
    rsx_rtgi_piece* piece = &rt->moving[rt->movingCount++];
    piece->first = RSX_RTGI_KEPT_CELLS + rt->cellsMoving;
    piece->count = triangles;
    piece->flags = flags;
    rt->cellsMoving += triangles;
    ld_rt_paint(pipeline, piece->first, indexed, count, unlit);
}

/* Once a scene is complete: which things are still there. */
static void ld_rt_tidy(void)
{
    ld_rt_state* rt = &g_ld_rt;
    if (rt->known || !rt->keptBefore)
    {
        rt->strangeFrom = 0;
        rt->strange = 0;
    }
    else if (rt->fresh)
    {
        /* Nothing that is known, but something else that stands still. With
         * enough of it, or for long enough, this is another place. */
        rt->strangeFrom = rt->strangeFrom ? rt->strangeFrom : rt->scenes;
        rt->strange += rt->news;
        if (rt->strange >= 4u || rt->scenes - rt->strangeFrom > 120u)
        {
            rt->reset = 1;
            rt->strangeFrom = 0;
            rt->strange = 0;
        }
    }
    u32 kept = 0;
    u32 inUse = 0;
    for (u32 index = 0; index < rt->thingCount; index++)
    {
        ld_rt_thing* thing = &rt->things[index];
        if (thing->state != LD_RT_KEPT)
        {
            continue;
        }
        const u32 ago = rt->scenes - thing->drawn;
        if (!ago)
        {
            thing->missing = 0;
        }
        else
        {
            /* Something that has gone -- broken, picked up -- would leave its
             * shadow behind. What is near stays however long the camera looks
             * another way: its shadow may lie in the picture. */
            thing->missing = ld_rt_in_view(thing) ? thing->missing + 1u : 0u;
            int gone = rt->reset || thing->missing > 20u ||
                       (ago > 3600u && (thing->radius <= 0.0f || ld_rt_distance(thing) > 300.0f));
            /* Something that stood there until just now and has just come up
             * somewhere else has moved. Others of its kind have been there before. */
            for (u32 other = rt->heads[thing->key & (LD_RT_HASH_SLOTS - 1u)]; other && !gone && ago <= 2u;
                 other = rt->things[other - 1u].next)
            {
                const ld_rt_thing* same = &rt->things[other - 1u];
                gone = same != thing && same->key == thing->key && same->state == LD_RT_SEEN && same->drawn == rt->scenes &&
                       rt->scenes - same->since <= 2u;
            }
            if (gone)
            {
                thing->state = LD_RT_FREE;
                rt->keptChanged = 1;
                continue;
            }
        }
        rsx_rtgi_piece* piece = &rt->kept[kept++];
        piece->first = thing->first;
        piece->count = thing->count;
        piece->flags = thing->flags;
        inUse += ago < 600u ? thing->count : 0u;
    }
    rt->keptCount = kept;
    /* What is not in use any more takes the room: from the beginning, once this
     * scene has its light. */
    rt->full = (rt->thingCount > LD_RT_THINGS / 4u * 3u || rt->cellsKept > RSX_RTGI_KEPT_CELLS / 8u * 7u ||
                kept > RSX_RTGI_MAX_PIECES / 8u * 7u) &&
               inUse < RSX_RTGI_KEPT_CELLS / 8u * 5u;
}

/* A room whose light is painted on has all of this light already, and better
 * than one colour of each cell could give it. By what most of the scene's
 * triangles are: in another place the first scene decides, after that 20 in a
 * row have to say otherwise. A picture without either kind says nothing. */
static void ld_rt_judge_room(void)
{
    ld_rt_state* rt = &g_ld_rt;
    const int looks = rt->mappedTriangles > rt->worldTriangles;
    rt->roomOpen |= rt->reset;
    rt->ambientValid = rt->ambientValid && !rt->reset;   /* another place has an ambient colour of its own */
    if (!rt->mappedTriangles && !rt->worldTriangles)
    {
        return;
    }
    if (rt->roomOpen)
    {
        rt->reset |= rt->room && !looks;
        rt->room = looks;
        rt->roomOpen = 0;
        rt->roomDoubts = 0;
        return;
    }
    const u32 more = looks ? rt->mappedTriangles : rt->worldTriangles;
    const u32 less = looks ? rt->worldTriangles : rt->mappedTriangles;
    rt->roomDoubts = looks != rt->room && more > 2u * less ? rt->roomDoubts + 1u : 0u;
    if (rt->roomDoubts >= 20u)
    {
        rt->room = looks;
        rt->roomDoubts = 0;
        rt->reset = 1;
    }
}

/* Which of this scene's `count` candidates it is, by their votes; `count`: none
 * of them, it is what it was. What is in the picture changes with every turn of
 * the camera, and many places are lit with more than one light; so it stays the
 * same until the others have had much more for a while (LD_RT_DOUBTS). A scene
 * without votes changes nothing. `same`: which one it was before, or `count`. */
static u32 ld_rt_choose(ld_rt_choice* choice, const u32* votes, u32 count, u32 same)
{
    if (!count)
    {
        return count;
    }
    same = choice->valid ? same : count;
    u32 most = 0;
    for (u32 index = 1; index < count; index++)
    {
        most = votes[index] > votes[most] ? index : most;
    }
    const float has = same < count ? (float)votes[same] : 0.0f;
    const float other = most != same ? (float)votes[most] : 0.0f;
    choice->share *= choice->open ? 1.0f : 0.998f;         /* half of it after 6 seconds */
    choice->share = has > choice->share ? has : choice->share;
    const u32 doubt = other > 1.5f * choice->share ? 2u : has <= 0.0f && other > 0.1f * choice->share ? 1u : 0u;
    choice->doubts = doubt ? choice->doubts + doubt : 0u;
    choice->outvoted = other > 1.5f * has ? choice->outvoted + 1u : 0u;
    const int now = choice->open && (doubt == 2u || (choice->arriving && other > choice->share));
    /* A frame that lacks draws, as their shaders are still being made, is not shown. */
    const int shown = InterlockedCompareExchange(&g_ld_pso_draws_skipped, 0, 0) == g_ld_skipped_at_present;
    choice->open -= choice->open && shown ? 1u : 0u;
    choice->arriving = choice->arriving && choice->open;
    if (choice->valid && !now && choice->doubts < LD_RT_DOUBTS && choice->outvoted < 3u * LD_RT_DOUBTS)
    {
        return same;
    }
    choice->changes += choice->valid && most != same;
    choice->valid = 1;
    choice->share = (float)votes[most];
    choice->doubts = 0;
    choice->outvoted = 0;
    return most;
}

/* What was in the last scenes says nothing about the picture from here on: the
 * camera is somewhere else, and nobody sees the light change. */
static void ld_rt_choose_anew(ld_rt_choice* choice)
{
    choice->open = LD_RT_FIRST_LOOKS;
    choice->share = 0.0f;
    if (g_ld_rt.reset)                /* in another place even */
    {
        choice->valid = 0;
        choice->arriving = 1;
    }
}

/* Once a scene is complete and it is known whether this is another place: the
 * sun that casts the shadows, and the ambient colour, which takes a third of a
 * second to get there unless the place is new. */
static void ld_rt_choose_light(void)
{
    ld_rt_state* rt = &g_ld_rt;
    if (rt->reset)
    {
        ld_rt_choose_anew(&rt->sunChoice);
        ld_rt_choose_anew(&rt->ambientChoice);
    }
    u32 same = rt->sunCount;
    for (u32 index = 0; index < rt->sunCount; index++)
    {
        same = ld_rt_same_sun(rt->suns[index], rt->sun) ? index : same;
    }
    u32 chosen = ld_rt_choose(&rt->sunChoice, rt->sunVotes, rt->sunCount, same);
    if (chosen < rt->sunCount)
    {
        memcpy(rt->sun, rt->suns[chosen], sizeof(rt->sun));   /* also the same one: it may be on its way across the sky */
    }
    same = rt->ambientCount;
    float nearest = 0.1f;
    for (u32 index = 0; index < rt->ambientCount; index++)
    {
        const float apart = fabsf(rt->ambients[index][0] - rt->ambient[0]) + fabsf(rt->ambients[index][1] - rt->ambient[1]) +
                            fabsf(rt->ambients[index][2] - rt->ambient[2]);
        same = apart < nearest ? index : same;
        nearest = apart < nearest ? apart : nearest;
    }
    chosen = ld_rt_choose(&rt->ambientChoice, rt->ambientVotes, rt->ambientCount, same);
    if (chosen < rt->ambientCount)
    {
        memcpy(rt->ambient, rt->ambients[chosen], sizeof(rt->ambient));
        memcpy(rt->ambientLights, rt->ambientSuns[chosen], sizeof(rt->ambientLights));
    }
    if (!rt->ambientChoice.valid)
    {
        return;
    }
    const float step = rt->ambientValid && !rt->reset && !rt->ambientChoice.arriving ? 0.05f : 1.0f;
    for (u32 channel = 0; channel < 3; channel++)
    {
        rt->ambientNow[channel] += step * (rt->ambient[channel] - rt->ambientNow[channel]);
        for (u32 sun = 0; sun < 2; sun++)
        {
            rt->sunsNow[sun][channel] += step * (rt->ambientLights[sun][channel] - rt->sunsNow[sun][channel]);
        }
    }
    rt->ambientValid = 1;
}

/* ---------------------------------------------------------------------------
 * The light
 * -----------------------------------------------------------------------*/

static void ld_rt_log(void)
{
    ld_rt_state* rt = &g_ld_rt;
    if (g_ld_frames - rt->logFrame < 300u)
    {
        return;
    }
    const u32 frames = g_ld_frames - rt->logFrame;
    rt->logFrame = g_ld_frames;
    float times[RSX_RTGI_TIMES];
    rsx_rtgi_times(times);
    fprintf(stderr,
            "[rt] frame %u: %u of %u scenes lit (left alone: %u of people only, %u of several pictures, %u of another camera); %u things kept (%u "
            "triangles), %u pieces anew (%u); a frame: %.0f draws taken in (%.0f triangles), %.0f known, %.1f without a "
            "pipeline, %.1f without room, %.1f after the light; ambient %.2f %.2f %.2f%s, sun %.2f %.2f %.2f%s (changed %u and %u times); "
            "card: structure %.2f, rays %.2f, probes %.2f, light %.2f, occlusion %.2f, reflections %.2f ms; mirrors: %u draws (%u without rays), %u passes, %u refused\n",
            g_ld_frames, rt->statLit, rt->statScenes, rt->statAlone, rt->statQuiet, rt->statSpoiled,
            rt->keptCount, rt->cellsKept, rt->movingCount, rt->cellsMoving, (double)rt->statDraws / frames,
            (double)rt->statTriangles / frames, (double)rt->statSkipped / frames, (double)rt->statMissing / frames,
            (double)rt->statFull / frames, (double)rt->statLate / frames, (double)rt->ambientNow[0], (double)rt->ambientNow[1], (double)rt->ambientNow[2],
            rt->room ? " (light maps)" : "", (double)rt->sun[0], (double)rt->sun[1], (double)rt->sun[2],
            rt->sunChoice.valid ? "" : " (none)", rt->ambientChoice.changes, rt->sunChoice.changes, (double)times[0], (double)times[1],
            (double)times[2], (double)times[3], (double)times[4], (double)times[5], rt->statMirrorDraws, rt->statMirrorNone,
            rt->statMirrored, rt->statMirrorRefused);
    rt->statMirrorDraws = rt->statMirrorNone = rt->statMirrored = rt->statMirrorRefused = 0;
    rt->statDraws = rt->statTriangles = rt->statSkipped = rt->statMissing = rt->statFull = rt->statLate = 0;
    rt->statScenes = rt->statLit = rt->statAlone = rt->statQuiet = rt->statSpoiled = 0;
    rt->ambientChoice.changes = rt->sunChoice.changes = 0;
}

/* Sends the rays and lights the scene. Needs LD_RT_TABLES free descriptor
 * tables; changes all of the list's state. The scene is left in RENDER_TARGET. */
static void ld_rt_take_step(void)
{
    ld_rt_state* rt = &g_ld_rt;
    const u32 surfaceIndex = rt->surface - 1u;
    surface_t* scene = &g.surfaces[surfaceIndex];
    zdepth_t* depth = &g.zdepths[rt->depthSlot - 1u];
    ld_rt_images* images = &rt->images[rt->images_at];
    const u32 width = ld_surface_x(scene, scene->w);
    const u32 height = ld_surface_scaled(scene, scene->h);
    rt->outcome = LD_AO_LEFT_OUT;
    const int camera = ld_rt_camera();
    float ahead[3] = {0.0f, 0.0f, 0.0f};
    if (camera)
    {
        const float eye[3] = {rt->clipToWorld[0][3], rt->clipToWorld[1][3], rt->clipToWorld[2][3]};
        /* One unit further away in the middle of the picture. */
        const float length = sqrtf(rt->clipToWorld[0][2] * rt->clipToWorld[0][2] + rt->clipToWorld[1][2] * rt->clipToWorld[1][2] +
                                   rt->clipToWorld[2][2] * rt->clipToWorld[2][2]);
        for (u32 axis = 0; axis < 3 && length > 0.0f; axis++)
        {
            ahead[axis] = rt->clipToWorld[axis][2] / length;
        }
        if (rt->lastEyeValid)
        {
            const float jump = fabsf(eye[0] - rt->lastEye[0]) + fabsf(eye[1] - rt->lastEye[1]) + fabsf(eye[2] - rt->lastEye[2]);
            const float same = ahead[0] * rt->lastAhead[0] + ahead[1] * rt->lastAhead[1] + ahead[2] * rt->lastAhead[2];
            if (rt->lastStep == g_ld_frames && (jump > 40.0f || same < 0.9f))
            {
                /* Two pictures of different places in one frame: a comic
                 * page. The probes are for one place, so they stay out of it. */
                rt->quiet = 20u;
            }
            rt->reset |= jump > 400.0f;
            if (jump > 40.0f || same < 0.9f)
            {
                /* A cut. A quick turn by mouse can look like one, and does no harm: the same light leads again. */
                ld_rt_choose_anew(&rt->sunChoice);
                ld_rt_choose_anew(&rt->ambientChoice);
            }
        }
        memcpy(rt->lastEye, eye, sizeof(eye));
        memcpy(rt->lastAhead, ahead, sizeof(ahead));
        rt->lastEyeValid = 1;
        rt->lastStep = g_ld_frames;
    }
    if (rt->quiet || rt->spoiled)
    {
        rt->statQuiet += rt->quiet != 0u;
        rt->statSpoiled += !rt->quiet;
        ld_rt_forget_things();        /* taken in with the wrong camera, or not for long */
        ld_rt_log();
        return;
    }
    if (!rt->solidTriangles)
    {
        /* People in front of a painted picture, as on most comic pages and in
         * the menus: there is nothing around them to light them. */
        rt->statAlone++;
        ld_rt_log();
        return;
    }
    ld_rt_tidy();
    ld_rt_judge_room();
    const int rays = ld_ao_rays();
    int light = ld_rt_level() && !rt->room;
    if (!light && !rays)
    {
        rt->shadows = 0;
        rt->lightRan = 0;
        rt->reset = 0;                /* set again when the room ends */
        ld_rt_forget_things();
        ld_rt_log();
        return;
    }
    if (!camera || images->width != width || images->height != height || images->format != scene->fmt ||
        (!rt->movingCount && !rt->keptCount) || !zdepth_snapshot(rt->depthSlot) ||
        depth->scale_x != scene->scale_x || depth->scale != scene->scale ||
        ld_scale_pixels(depth->snapshot_w, depth->scale_x) < width || ld_scale_pixels(depth->snapshot_h, depth->scale) < height)
    {
        return;
    }
    if (light)
    {
        if (!rt->lightRan)
        {
            rt->sunChoice.valid = 0;  /* from before it was turned off, or the room was entered */
            rt->ambientChoice.valid = 0;
            rt->ambientValid = 0;
            ld_rt_choose_anew(&rt->sunChoice);
            ld_rt_choose_anew(&rt->ambientChoice);
        }
        ld_rt_choose_light();
        light = rt->ambientValid;     /* 0: nothing yet that says what the game's own light is */
    }
    rt->lightRan = light;
    if (!light)
    {
        rt->shadows = 0;
        if (!rays)
        {
            return;
        }
    }
    ld_rt_begin_writing();           /* also when nothing had to be painted: the states below are the same then */

    rsx_rtgi_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.list = g.list;
    frame.bank = g.bank;
    frame.number = g_ld_frames;
    frame.kept = rt->kept;
    frame.keptCount = rt->keptCount;
    frame.keptChanged = rt->keptChanged;
    frame.moving = rt->moving;
    frame.movingCount = rt->movingCount;
    frame.reset = rt->reset;
    frame.light = light;
    LARGE_INTEGER now;
    LARGE_INTEGER frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    frame.milliseconds = rt->lastTicks ? (float)(1000.0 * (double)(now.QuadPart - rt->lastTicks) / (double)frequency.QuadPart)
                                       : 16.0f;
    rt->lastTicks = now.QuadPart;
    memcpy(frame.clipToWorld, rt->clipToWorld, sizeof(frame.clipToWorld));
    memcpy(frame.ahead, ahead, sizeof(frame.ahead));
    memcpy(frame.transform, rt->transform, sizeof(frame.transform));
    /* z = a * w + b in clip space (the rows differ by the near plane), then the viewport transform. */
    float rows[4][4];
    memcpy(rows, rt->cameras[rt->cameraNow], sizeof(rows));
    const float square = rows[3][0] * rows[3][0] + rows[3][1] * rows[3][1] + rows[3][2] * rows[3][2];
    const float along = (rows[2][0] * rows[3][0] + rows[2][1] * rows[3][1] + rows[2][2] * rows[3][2]) / square;
    frame.depthToDistance[0] = along * rt->transform[2] + rt->transform[6];
    frame.depthToDistance[1] = (rows[2][3] - along * rows[3][3]) * rt->transform[2];
    memcpy(rt->depthToDistance, frame.depthToDistance, sizeof(rt->depthToDistance));
    memcpy(frame.ambient, rt->ambientNow, sizeof(frame.ambient));
    frame.view = (u32)ld_ao_option("LD_RTGI_VIEW", 0.0f);
    frame.turn = ld_surface_dlss_sized(scene) ? g_ld_dlss.jitterPhase : 0u;      /* DLSS gathers the frames */
    frame.noisy = light && ld_surface_dlss_sized(scene) && ld_dlss_takes_noise() && ld_rt_noise_ready(rt->images_at);
    frame.noise = frame.noisy ? images->noise : NULL;
    frame.width = width;
    frame.height = height;
    frame.depth = depth->snapshot;
    frame.scene = scene->tex;
    frame.response = images->response;
    frame.sunlight = images->sun;
    frame.normals = images->normals;
    memcpy(frame.sun, rt->sun, sizeof(frame.sun));
    frame.sunReach = rt->sunChoice.valid ? 200.0f : 0.0f;
    frame.sunWidth = 0.03f;
    for (u32 channel = 0; channel < 3; channel++)
    {
        const float all = rt->ambientNow[channel] + rt->sunsNow[0][channel] + rt->sunsNow[1][channel] + 0.001f;
        frame.plantSun[channel] = rt->sunsNow[1][channel] / all;
        frame.plantAnswer[channel] = 1.0f / all;
    }
    frame.sunRays = ld_rt_level() > 1 ? 4u : 0u;
    /* Where nothing in the picture is sunlit the sun takes nothing away, and people keep the game's own shadows. */
    rt->shadows = light && frame.sunRays && frame.sunReach > 0.0f && rt->sunlit;
    frame.output = images->lit;
    frame.own = images->own;

    ld_rt_calm_ends(images);
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES target = D3D12_RESOURCE_STATE_RENDER_TARGET;
    D3D12_RESOURCE_BARRIER barriers[10];
    u32 count = 0;
    for (u32 index = 0; index < 3; index++)
    {
        ld_dlss_barrier(&barriers[count++], rsx_rtgi_picture(index), target, read);
    }
    ld_dlss_barrier(&barriers[count++], images->sun, target, read);
    ld_dlss_barrier(&barriers[count++], depth->snapshot, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, read);
    ld_dlss_barrier(&barriers[count++], scene->tex, target, read);
    ld_dlss_barrier(&barriers[count++], images->response, target, read);
    ld_dlss_barrier(&barriers[count++], images->normals, target, read);
    if (rt->cornersList == rt->list)
    {
        ld_dlss_barrier(&barriers[count++], rsx_rtgi_corners(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read);
    }
    g.list->lpVtbl->ResourceBarrier(g.list, count, barriers);
    rt->cornersList = rt->list;
    rt->writing = 0;
    rt->ready = 1;
    const int done = rsx_rtgi_run(&frame);
    const int lit = done == 2;
    rt->noisy = lit && frame.noisy;
    images->noisePicture = rt->noisy ? g.dlss_picture : 0u;
    scene->noise_picture = images->noisePicture;
    if (done)
    {
        rt->built = rt->scenes;
        rt->keptChanged = 0;
        rt->reset = 0;
        if (rt->full)
        {
            ld_rt_forget_things();
        }
    }

    count = 0;
    ld_dlss_barrier(&barriers[count++], depth->snapshot, read, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    ld_dlss_barrier(&barriers[count++], images->response, read, target);
    ld_dlss_barrier(&barriers[count++], images->sun, read, target);
    ld_dlss_barrier(&barriers[count++], images->normals, read, target);
    ld_dlss_barrier(&barriers[count++], scene->tex, read, lit ? D3D12_RESOURCE_STATE_COPY_DEST : target);
    if (lit)
    {
        ld_dlss_barrier(&barriers[count++], images->lit, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    }
    g.list->lpVtbl->ResourceBarrier(g.list, count, barriers);
    if (lit)
    {
        g.list->lpVtbl->CopyResource(g.list, scene->tex, images->lit);
        ld_dlss_barrier(&barriers[0], scene->tex, D3D12_RESOURCE_STATE_COPY_DEST, target);
        ld_dlss_barrier(&barriers[1], images->lit, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        g.list->lpVtbl->ResourceBarrier(g.list, 2, barriers);
        ld_surface_note_write(surfaceIndex, LD_SURFACE_WRITE_DRAW);
        rt->outcome = LD_AO_APPLIED;
        rt->statLit++;
    }
    ld_rt_log();
}

/* Whether there is a structure of the scene being drawn with depth buffer
 * `depthSlot`, complete, for rays to go through. */
static int ld_rt_stands(u32 depthSlot)
{
    const ld_rt_state* rt = &g_ld_rt;
    return ld_rt_on() && rt->scenes && rt->built == rt->scenes && rt->frame == g_ld_frames && rt->depthSlot == depthSlot;
}

/* ... and whether it has its light already, so that rsx_rtgi_frame.own is of it. */
static int ld_rt_lit_now(void)
{
    return g_ld_rt.outcome == LD_AO_APPLIED;
}

/* Sends the mirrored rays of the draws that wait for it and puts what they find
 * into their surface, in place of what the game took from a cube map; that is
 * in RENDER_TARGET, and left there. Changes the list's descriptor heaps and
 * compute state. `ends`: nothing may wait any longer. */
static void ld_rt_reflect(int ends)
{
    ld_rt_state* rt = &g_ld_rt;
    const u32 waited = rt->mirrorWaiting;
    if (!waited || (waited == LD_RT_WAITS_SCENE && rt->outcome == LD_AO_PENDING && rt->frame == g_ld_frames && !ends))
    {
        return;
    }
    rt->mirrorWaiting = 0;
    ld_rt_images* images = &rt->images[rt->mirrorSet];
    const u32 surfaceIndex = rt->mirrorSurface - 1u;
    surface_t* scene = &g.surfaces[surfaceIndex];
    zdepth_t* depth = &g.zdepths[rt->mirrorDepth - 1u];
    /* The scene's step has been taken: until then a structure can be the last scene's. With light or without. */
    if (rt->outcome == LD_AO_PENDING || !ld_rt_stands(rt->mirrorDepth) || !images->mirror[0] ||
        images->width != ld_surface_x(scene, scene->w) || images->height != ld_surface_scaled(scene, scene->h) ||
        images->format != scene->fmt || !depth->snapshot || !depth->snapshot_valid ||
        depth->snapshot_state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
    {
        rt->statMirrorRefused++;
        return;
    }
    ld_rt_calm_ends(images);
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES target = D3D12_RESOURCE_STATE_RENDER_TARGET;
    D3D12_RESOURCE_BARRIER barriers[6];
    ld_dlss_barrier(&barriers[0], scene->tex, target, read);
    ld_dlss_barrier(&barriers[1], depth->snapshot, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, read);
    for (u32 index = 0; index < 3; index++)
    {
        ld_dlss_barrier(&barriers[2u + index], images->mirror[index], target, read);
    }
    g.list->lpVtbl->ResourceBarrier(g.list, 5, barriers);
    rsx_rtgi_reflection reflection;
    memset(&reflection, 0, sizeof(reflection));
    reflection.list = g.list;
    reflection.width = images->width;
    reflection.height = images->height;
    reflection.reach = 600.0f;
    reflection.full = 250.0f;
    static float shown = -1.0f;
    if (shown < 0.0f)
    {
        shown = ld_ao_option("LD_REFLECT_VIEW", 0.0f);      /* rsx_rtgi_reflect.hlsl's `show` */
    }
    reflection.show = (u32)shown;
    reflection.depth = depth->snapshot;
    reflection.scene = scene->tex;
    reflection.share = images->mirror[0];
    reflection.records = images->mirror[1];
    reflection.taken = images->mirror[2];
    reflection.output = images->lit;
    const int done = rsx_rtgi_reflect(&reflection);
    if (done)
    {
        rt->cornersList = rt->list;   /* read in this one now, maybe a later one than the light's */
    }
    ld_dlss_barrier(&barriers[0], scene->tex, read, done ? D3D12_RESOURCE_STATE_COPY_DEST : target);
    ld_dlss_barrier(&barriers[1], depth->snapshot, read, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    for (u32 index = 0; index < 3; index++)
    {
        ld_dlss_barrier(&barriers[2u + index], images->mirror[index], read, target);
    }
    ld_dlss_barrier(&barriers[5], images->lit, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->lpVtbl->ResourceBarrier(g.list, done ? 6u : 5u, barriers);
    if (done)
    {
        g.list->lpVtbl->CopyResource(g.list, scene->tex, images->lit);
        ld_dlss_barrier(&barriers[0], scene->tex, D3D12_RESOURCE_STATE_COPY_DEST, target);
        ld_dlss_barrier(&barriers[1], images->lit, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        g.list->lpVtbl->ResourceBarrier(g.list, 2, barriers);
        ld_surface_note_write(surfaceIndex, LD_SURFACE_WRITE_DRAW);
    }
    rt->statMirrored += done != 0;
    rt->statMirrorRefused += !done;
    g_ld_ring_epoch++;                /* a repeated draw would go into pictures that have been read */
}

/* Before any draw into `target`: those that lie over the scene and mirror get
 * their rays before anything else does. */
static void ld_rt_reflect_before(u32 target)
{
    const ld_rt_state* rt = &g_ld_rt;
    if (rt->mirrorWaiting == LD_RT_WAITS_LATE &&
        !(g.psos[g_ld_current_pso.entry].reflects && rt->mirrorSurface == target + 1u))
    {
        ld_rt_reflect(0);
    }
}

/* Whether that light was by one ray a pixel: then it has what is close by in it. */
static int ld_rt_noisy_now(u32 depthSlot)
{
    return ld_rt_stands(depthSlot) && ld_rt_lit_now() && g_ld_rt.noisy;
}

/* The response and the normals of the scene that is drawn at this size with
 * depth buffer `depthSlot`, both in RENDER_TARGET; 0 when there are none. */
static int ld_rt_guides(u32 depthSlot, u32 width, u32 height, u32 slots[2], ID3D12Resource* textures[2])
{
    const ld_rt_state* rt = &g_ld_rt;
    const ld_rt_images* images = &rt->images[rt->images_at];
    if (!ld_rt_on() || rt->frame != g_ld_frames || rt->depthSlot != depthSlot || !rt->surface || images->width != width ||
        images->height != height)
    {
        return 0;
    }
    slots[0] = SRV_RT_RESPONSE + rt->images_at;
    slots[1] = SRV_RT_NORMALS + rt->images_at;
    textures[0] = images->response;
    textures[1] = images->normals;
    return 1;
}

static u32 ld_rt_own_slot(void)
{
    return ld_rt_lit_now() ? SRV_RT_OWN + g_ld_rt.images_at : SRV_WHITE;
}

/* Before and after ld_rt_own_slot's texture is read by compute shaders. */
static void ld_rt_own_readable(int readable)
{
    if (ld_rt_lit_now())
    {
        const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        D3D12_RESOURCE_BARRIER barrier;
        ld_dlss_barrier(&barrier, g_ld_rt.images[g_ld_rt.images_at].own, readable ? rest : read, readable ? read : rest);
        g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
    }
}

/* The occlusion of that scene by rays into `term`, which is `width` x `height`,
 * 1 / `squeeze` as wide as the scene, and in UNORDERED_ACCESS: `rays` from every
 * pixel that is nearer than `beyond`. The scene's depth, `solid`, the same without
 * grass and leaves, and ld_rt_own_slot's texture are readable by compute shaders.
 * Changes the list's descriptor heaps and compute state. */
static void ld_rt_occlude(u32 width, u32 height, u32 squeeze, u32 rays, float beyond, ID3D12Resource* solid, ID3D12Resource* term)
{
    const ld_rt_state* rt = &g_ld_rt;
    const ld_rt_images* images = &rt->images[rt->images_at];
    rsx_rtgi_occlusion occlusion;
    memset(&occlusion, 0, sizeof(occlusion));
    occlusion.list = g.list;
    occlusion.width = width;
    occlusion.height = height;
    occlusion.squeeze = squeeze;
    occlusion.rays = rays;
    occlusion.beyond = beyond;
    /* Where a room's light is painted on, its corners are dark already. */
    occlusion.reach = rt->room ? 6.0f : 16.0f;
    occlusion.full = rt->room ? 1.0f : 6.0f;
    occlusion.depth = g.zdepths[rt->depthSlot - 1u].snapshot;
    occlusion.solid = solid;
    occlusion.normals = images->normals;
    occlusion.own = ld_rt_lit_now() ? images->own : NULL;
    occlusion.term = term;
    D3D12_RESOURCE_BARRIER barrier;
    ld_dlss_barrier(&barrier, images->normals, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
    rsx_rtgi_occlude(&occlusion);
    ld_dlss_barrier(&barrier, images->normals, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &barrier);
}

/* Whether the scene drawn last has people's shadows already, so that the
 * game's own are left out. */
static int ld_rt_casts_shadows(void)
{
    const ld_rt_state* rt = &g_ld_rt;
    return ld_rt_on() && rt->shadows && rt->outcome == LD_AO_APPLIED && rt->frame == g_ld_frames;
}

/* ---------------------------------------------------------------------------
 * Contact-hardening shadows (ld_contact_draw, rsx_live_draw.c)
 * -----------------------------------------------------------------------*/

/* The lights the game's stencil shadows are cast from: c467 at the draws of its
 * shadow volumes. Their program works out to_light = c467.xyz - place * c467.w
 * in the world it shows with c256-c259, and draws the volumes out to c466.x.
 * One direction a scene, the same for everybody, wherever it was looked at; a
 * few are kept in case. The shadow quad uses them up. */
#define LD_RT_SHADOW_LIGHTS 4u
static struct {
    u32 frame;                        /* g_ld_frames of the ones below */
    u32 count;
    float light[LD_RT_SHADOW_LIGHTS][4];
    u32 rows[LD_RT_SHADOW_LIGHTS][4][4];          /* what its world is shown with */
    int hasRows[LD_RT_SHADOW_LIGHTS];
    float reach;                      /* the furthest a volume goes */
    /* For the [shadow] contact log lines. */
    u32 dropped;                      /* more lights than there is room for */
    u32 moved;                        /* in another world than the rays' camera's: moved into it */
    float last[4];                    /* the first light of the last quad, in the rays' world */
    float lastReach;
    u32 lastCount;
    u32 keptPeople;                   /* pieces of people among what is kept */
} g_ld_rt_shadow_lights;

/* INCR, DECR, INCR_WRAP, DECR_WRAP: what a shadow volume does to the stencil. */
static int ld_rt_stencil_counts(u32 operation)
{
    return operation == 0x1E02u || operation == 0x1E03u || operation == 0x8507u || operation == 0x8508u;
}

static int ld_rt_same_light(const float one[4], const float other[4])
{
    for (u32 index = 0; index < 4; index++)
    {
        if (!(fabsf(one[index] - other[index]) <= 1.0e-3f * (1.0f + fabsf(one[index]))))
        {
            return 0;
        }
    }
    return 1;
}

/* Before every draw, ld_repeat_draw's as well: one of the game's shadow volumes
 * (two-sided stencil that counts, no colour, depth tested and not written) keeps
 * the light it is cast from. Only for contact-hardening. */
static void ld_rt_note_shadow_volume(void)
{
    if (!ld_rt_on() || InterlockedCompareExchange(&g_ld_shadow_softness, 0, 0) != 3 ||
        !(rsx_dsp_reg(&g.rsx, M_STENCIL_TEST_ENABLE) & 1u) || !(rsx_dsp_reg(&g.rsx, M_TWO_SIDED_STENCIL) & 1u) ||
        rsx_dsp_reg(&g.rsx, M_COLOR_MASK) != 0u || (rsx_dsp_reg(&g.rsx, M_DEPTH_WRITE) & 1u) ||
        !(rsx_dsp_reg(&g.rsx, M_DEPTH_TEST_ENABLE) & 1u))
    {
        return;
    }
    if (!ld_rt_stencil_counts(rsx_dsp_reg(&g.rsx, M_STENCIL_OP_ZPASS)) &&
        !ld_rt_stencil_counts(rsx_dsp_reg(&g.rsx, M_STENCIL_OP_ZFAIL)) &&
        !ld_rt_stencil_counts(rsx_dsp_reg(&g.rsx, M_BACK_STENCIL_OP_ZPASS)) &&
        !ld_rt_stencil_counts(rsx_dsp_reg(&g.rsx, M_BACK_STENCIL_OP_ZFAIL)))
    {
        return;
    }
    float light[4];
    float extrusion[4];
    memcpy(light, g.rsx.constants[467], sizeof(light));
    memcpy(extrusion, g.rsx.constants[466], sizeof(extrusion));
    for (u32 index = 0; index < 4; index++)
    {
        if (!(fabsf(light[index]) < 1.0e30f))
        {
            return;
        }
    }
    if (light[0] == 0.0f && light[1] == 0.0f && light[2] == 0.0f)
    {
        return;
    }
    if (g_ld_rt_shadow_lights.frame != g_ld_frames)
    {
        g_ld_rt_shadow_lights.frame = g_ld_frames;
        g_ld_rt_shadow_lights.count = 0;
        g_ld_rt_shadow_lights.reach = 0.0f;
    }
    if (fabsf(extrusion[0]) < 1.0e30f && extrusion[0] > g_ld_rt_shadow_lights.reach)
    {
        g_ld_rt_shadow_lights.reach = extrusion[0];
    }
    int skinned = 0;
    const u32(*rows)[4] = ld_rt_rows(&skinned);
    for (u32 index = 0; index < g_ld_rt_shadow_lights.count; index++)
    {
        if (g_ld_rt_shadow_lights.hasRows[index] == (rows != NULL) &&
            (!rows || ld_rt_same_camera((const u32(*)[4])g_ld_rt_shadow_lights.rows[index], rows)) &&
            ld_rt_same_light(g_ld_rt_shadow_lights.light[index], light))
        {
            return;
        }
    }
    if (g_ld_rt_shadow_lights.count == LD_RT_SHADOW_LIGHTS)
    {
        g_ld_rt_shadow_lights.dropped++;
        return;
    }
    const u32 index = g_ld_rt_shadow_lights.count++;
    memcpy(g_ld_rt_shadow_lights.light[index], light, sizeof(light));
    g_ld_rt_shadow_lights.hasRows[index] = rows != NULL;
    if (rows)
    {
        memcpy(g_ld_rt_shadow_lights.rows[index], rows, sizeof(g_ld_rt_shadow_lights.rows[index]));
    }
}

/* The lights kept since the last shadow quad of this frame, in the rays' world,
 * and how far their volumes reach; the list is empty after it. */
static u32 ld_rt_take_shadow_lights(float lights[LD_RT_SHADOW_LIGHTS][4], float* reach)
{
    ld_rt_state* rt = &g_ld_rt;
    const u32 count = g_ld_rt_shadow_lights.frame == g_ld_frames ? g_ld_rt_shadow_lights.count : 0u;
    *reach = g_ld_rt_shadow_lights.reach;
    g_ld_rt_shadow_lights.count = 0;
    g_ld_rt_shadow_lights.reach = 0.0f;
    const int camera = count && ld_rt_camera();
    for (u32 index = 0; index < count; index++)
    {
        const float* light = g_ld_rt_shadow_lights.light[index];
        memcpy(lights[index], light, sizeof(lights[index]));
        if (camera && g_ld_rt_shadow_lights.hasRows[index] &&
            !ld_rt_same_camera((const u32(*)[4])g_ld_rt_shadow_lights.rows[index],
                               (const u32(*)[4])rt->cameras[rt->cameraNow]))
        {
            /* A place moves with all of the placement, a direction (w = 0) only turns. */
            float placement[3][4];
            ld_rt_placement((const u32(*)[4])g_ld_rt_shadow_lights.rows[index], placement);
            for (u32 row = 0; row < 3; row++)
            {
                lights[index][row] = placement[row][0] * light[0] + placement[row][1] * light[1] +
                                     placement[row][2] * light[2] + placement[row][3] * light[3];
            }
            g_ld_rt_shadow_lights.moved++;
        }
    }
    if (count)
    {
        memcpy(g_ld_rt_shadow_lights.last, lights[0], sizeof(g_ld_rt_shadow_lights.last));
        g_ld_rt_shadow_lights.lastReach = *reach;
        g_ld_rt_shadow_lights.lastCount = count;
    }
    return count;
}

/* What the passes of contact-hardening read of the scene the rays know. */
typedef struct {
    float depthOffset;                /* rsx_rtgi_frame.depthToDistance[0] of its run */
    u32 depthSlot;                    /* the depth snapshot's SRV; PIXEL_SHADER_RESOURCE */
    u32 responseSlot;                 /* the response's SRV; RENDER_TARGET */
    ID3D12Resource* depth;
    ID3D12Resource* response;
} ld_rt_contact_scene;

/* Whether rays can tell how far away what casts the shadows drawn into
 * `surface` (width x height, depth buffer `depthSlot`) is: 0 yes, and what
 * there is to read; 1 the structure is not of that scene, or there is none; 2
 * the picture is not the one the rays know; 3 its depth cannot be read. */
static u32 ld_rt_contact_ready(u32 depthSlot, const surface_t* surface, u32 width, u32 height, ld_rt_contact_scene* scene)
{
    const ld_rt_state* rt = &g_ld_rt;
    if (!depthSlot || !ld_rt_stands(depthSlot))
    {
        return 1;
    }
    const ld_rt_images* images = &rt->images[rt->images_at];
    if (!rt->surface || &g.surfaces[rt->surface - 1u] != surface || images->width != width || images->height != height ||
        !images->response)
    {
        return 2;
    }
    const zdepth_t* depth = &g.zdepths[depthSlot - 1u];
    if (!depth->snapshot || !depth->snapshot_valid || depth->snapshot_state != D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
    {
        return 3;
    }
    scene->depthOffset = rt->depthToDistance[0];
    scene->depthSlot = SRV_ZDEPTH_BASE + depthSlot - 1u;
    scene->responseSlot = SRV_RT_RESPONSE + rt->images_at;
    scene->depth = depth->snapshot;
    scene->response = images->response;
    return 0;
}

/* The rays of contact-hardening into `blockers` (rsx_rtgi_contact_shadows), for
 * the scene ld_rt_contact_ready said yes to: `marks`, its depth and its response
 * readable by compute shaders, `blockers` in UNORDERED_ACCESS. Changes the
 * list's descriptor heaps and compute state. 1: they are sent. */
static int ld_rt_contact(float lights[LD_RT_SHADOW_LIGHTS][4], u32 count, float reach, ID3D12Resource* marks,
                         ID3D12Resource* blockers)
{
    const ld_rt_state* rt = &g_ld_rt;
    const ld_rt_images* images = &rt->images[rt->images_at];
    rsx_rtgi_contact contact;
    memset(&contact, 0, sizeof(contact));
    contact.list = g.list;
    contact.width = images->width;
    contact.height = images->height;
    contact.lightCount = count < LD_RT_SHADOW_LIGHTS ? count : LD_RT_SHADOW_LIGHTS;
    memcpy(contact.lights, lights, contact.lightCount * sizeof(lights[0]));
    contact.reach = reach > 0.0f && reach < 200.0f ? reach : 200.0f;  /* as rsx_rtgi_frame.sunReach at most */
    contact.discRadius = 0.03f;       /* as rsx_rtgi_frame.sunWidth */
    contact.rayStart = 0.05f;
    /* People move, so they are not kept; but if one is, the rays go through what is kept as well. */
    u32 keptPeople = 0;
    for (u32 index = 0; index < rt->keptCount; index++)
    {
        keptPeople += (rt->kept[index].flags & RSX_RTGI_PEOPLE) != 0u;
    }
    g_ld_rt_shadow_lights.keptPeople = keptPeople;
    contact.instances = RSX_RTGI_MOVING_INSTANCE | (keptPeople ? RSX_RTGI_KEPT_INSTANCE : 0u);
    contact.depth = g.zdepths[rt->depthSlot - 1u].snapshot;
    contact.marks = marks;
    contact.response = images->response;
    contact.blockers = blockers;
    return contact.lightCount && rsx_rtgi_contact_shadows(&contact);
}

/* The viewport transform of the scene's draws, with the jitter. */
static void ld_rt_follow_draw(const float transform[8])
{
    if (g_ld_rt.kind != LD_AO_OVERLAY)
    {
        memcpy(g_ld_rt.transform, transform, sizeof(g_ld_rt.transform));
    }
}

#endif /* LD_RT_DRAWING */
