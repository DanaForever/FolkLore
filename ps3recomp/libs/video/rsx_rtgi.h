/*
 * rsx_rtgi.h -- ray traced global illumination for the D3D12 renderer
 * (rsx_live_draw.c): light that comes off the surfaces around a place instead
 * of one ambient colour everywhere. The rays go out from a grid of probes, and
 * NVIDIA RTXGI's DDGI (dynamic diffuse global illumination, 1.3.7) keeps what
 * they find. Built only when that SDK is given to CMake
 * (PS3RECOMP_RTXGI_SDK); without it every call reports "unavailable". The SDK
 * is NVIDIA's and is not part of this repository.
 *
 * The scene comes in as triangles, each with its three corners and a cell of
 * RSX_RTGI_CELL x RSX_RTGI_CELL texels in three pictures: the light that leaves
 * it, how it answers to light, and what of its light is the sun's.
 * rsx_live_draw_rt.h fills them.
 */
#ifndef RSX_RTGI_H
#define RSX_RTGI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

#define RSX_RTGI_CELL 4u
#define RSX_RTGI_CELLS_ACROSS 512u
/* Cells for what stands still, kept from frame to frame, and behind them the
 * ones filled anew every frame. */
#define RSX_RTGI_KEPT_ROWS 384u
#define RSX_RTGI_MOVING_ROWS 384u
#define RSX_RTGI_KEPT_CELLS (RSX_RTGI_CELLS_ACROSS * RSX_RTGI_KEPT_ROWS)
#define RSX_RTGI_MOVING_CELLS (RSX_RTGI_CELLS_ACROSS * RSX_RTGI_MOVING_ROWS)
#define RSX_RTGI_CELLS (RSX_RTGI_KEPT_CELLS + RSX_RTGI_MOVING_CELLS)
/* A corner: x, y, z in the world, and one unused number. */
#define RSX_RTGI_CORNER_BYTES 16u
#define RSX_RTGI_MAX_PIECES 2048u

enum {
    RSX_RTGI_TWO_SIDED = 1,         /* seen from both sides */
    RSX_RTGI_HOLES = 2,             /* it covers as much as its cells' alpha says */
    RSX_RTGI_BLENDED = 4,           /* the same */
    RSX_RTGI_REVERSED = 8,          /* its corners go round the other way */
    RSX_RTGI_LEAVES = 16,           /* plants: some of the light gets through them */
    RSX_RTGI_PEOPLE = 32            /* one of the people: the rays of rsx_rtgi_contact_shadows meet only these */
};

/* The instances' masks: what stands still and is kept, and what is filled anew
 * every frame (people always are: they move). The light and the occlusion trace
 * through both. */
#define RSX_RTGI_KEPT_INSTANCE 1u
#define RSX_RTGI_MOVING_INSTANCE 2u

/* Some triangles that belong together: `count` cells from `first`. */
typedef struct rsx_rtgi_piece
{
    uint32_t first;
    uint32_t count;
    uint32_t flags;
} rsx_rtgi_piece;

/* What a pixel of the scene is (the response picture's alpha, times 3). */
enum {
    RSX_RTGI_NOTHING = 0,
    RSX_RTGI_WORLD = 1,             /* a thing; nearly all are lit by the game's ambient colour as well */
    RSX_RTGI_PERSON = 2,            /* people have lights of their own */
    RSX_RTGI_LIGHT_MAPPED = 3       /* its light is painted on already */
};

/* Light is in the game's own numbers: what its shaders multiply a surface's
 * colour by. Its scene buffer holds half of the result. */
typedef struct rsx_rtgi_frame
{
    struct ID3D12GraphicsCommandList* list;
    uint32_t bank;                  /* 0 or 1: which of the two frames in flight */
    uint32_t number;                /* another one for every frame that goes to the card */
    const rsx_rtgi_piece* kept;
    uint32_t keptCount;
    int keptChanged;                /* since the last frame */
    const rsx_rtgi_piece* moving;
    uint32_t movingCount;
    float milliseconds;             /* since the last frame */
    int reset;                      /* another place: nothing of before holds */
    int light;                      /* 0: only the structure, for rsx_rtgi_occlude; what is only for the light below
                                     * (its colours, the sun, the pictures but `depth`) is not looked at */
    float clipToWorld[3][4];        /* (x, y, w, 1) of clip space before the viewport transform -> world */
    float ahead[3];                 /* where the camera looks, length 1 */
    float transform[8];             /* the viewport transform: scale xyz -, offset xyz -, with the jitter */
    float depthToDistance[2];       /* w = [1] / (depth - [0]) */
    float ambient[3];               /* the game's ambient colour, and what its curve leaves of the lights from far away
                                     * where they do not shine */
    float sun[3];                   /* towards the light from far away, length 1 */
    float sunReach;                 /* what is further away than this casts no shadow; 0: no such light */
    float sunWidth;                 /* how wide it is: the radius of its disc, one unit away */
    float plantSun[3];              /* the sun's part of all the light that falls on the ground ... */
    float plantAnswer[3];           /* ... and one through that light */
    uint32_t sunRays;               /* towards it from a pixel at a shadow's edge; 0: the scene's sunlight stays as it is */
    uint32_t width, height;         /* of the scene, in texels */
    uint32_t view;                  /* diagnostics, 0: none; 1 the traced light, 2 the response, 3 the normals, 4 what
                                     * changes, 5 the scene as the rays see it, 6 the kinds, 7 the sun that is left */
    uint32_t turn;                  /* another number every frame where something gathers the frames, else 0 */
    int noisy;                      /* one ray a pixel for the light from everywhere and one for the sun, and the scene as
                                     * they make it: right only as the mean of many frames (DLSS Ray Reconstruction) */
    /* All as large as the scene, all in NON_PIXEL_SHADER_RESOURCE but the last three: UNORDERED_ACCESS. */
    struct ID3D12Resource* depth;   /* R32_FLOAT */
    struct ID3D12Resource* scene;
    struct ID3D12Resource* response;
    struct ID3D12Resource* sunlight; /* what of the scene's colour is the sun's */
    struct ID3D12Resource* normals;
    struct ID3D12Resource* output;  /* the scene with the traced light in it */
    struct ID3D12Resource* own;     /* R16G16_FLOAT, for rsx_rtgi_occlude and what comes after it: how bright the traced
                                     * light is on a pixel, as light adds up (0: not known), and how much of the pixel's
                                     * colour is not from the sun, whose shadows are traced */
    struct ID3D12Resource* noise;   /* R10G10B10A2_UNORM, only with `noisy`, else NULL: what `output` has more than it would
                                     * have by the probes' light, / 4 + 512 / 1023. Without it the noise is gone, but for
                                     * the soft edges of the sun's shadows */
} rsx_rtgi_frame;

/* 1 when this card can do it; otherwise `reason` says why not. Makes nothing. */
int rsx_rtgi_possible(struct ID3D12Device* device, char* reason, uint32_t reasonSize);

/* The same, and gets everything ready. */
int rsx_rtgi_start(struct ID3D12Device* device, struct ID3D12GraphicsCommandList* list, char* reason,
                   uint32_t reasonSize);

/* Where the triangles go: the corners (UNORDERED_ACCESS while they are
 * written, NON_PIXEL_SHADER_RESOURCE for rsx_rtgi_run) and the three pictures
 * (RENDER_TARGET, then the same): 0 the light, R16G16B16A16_FLOAT; 1 the
 * response, R10G10B10A2_UNORM; 2 what of the light is the sun's,
 * R11G11B10_FLOAT. */
struct ID3D12Resource* rsx_rtgi_corners(void);
struct ID3D12Resource* rsx_rtgi_picture(uint32_t index);

/* Records everything: the structure the rays go through, the probes, the
 * scene. Leaves the list's descriptor heaps, pipeline and root signatures
 * changed. 0: nothing was done, 1: there is a structure, 2: and `output` is
 * written. */
int rsx_rtgi_run(const rsx_rtgi_frame* frame);

/* Ambient occlusion by rays through the structure of the last run, which has to
 * be in the same frame and scene (rsx_rtgi_occlude.hlsl): how much of the light
 * that comes to a place from everywhere what is close by leaves of it, or adds.
 * All pictures in NON_PIXEL_SHADER_RESOURCE but `term`: UNORDERED_ACCESS. */
typedef struct rsx_rtgi_occlusion
{
    struct ID3D12GraphicsCommandList* list;
    uint32_t width, height;         /* of `term` and `solid`: the scene's, its width divided by `squeeze` */
    uint32_t squeeze;
    float beyond;                   /* nothing from here on */
    uint32_t rays;                  /* from each pixel */
    float reach;                    /* in units of the world: from here on nothing counts, */
    float full;                     /* ... up to here it does fully */
    struct ID3D12Resource* depth;   /* R32_FLOAT, as the light gets it */
    struct ID3D12Resource* solid;   /* R32_FLOAT: the same without grass and leaves */
    struct ID3D12Resource* normals;
    struct ID3D12Resource* own;     /* rsx_rtgi_frame.own of that run; NULL without light */
    struct ID3D12Resource* term;    /* R8_UINT: 84 is nothing in the way, 252 three times as much light */
} rsx_rtgi_occlusion;
int rsx_rtgi_occlude(const rsx_rtgi_occlusion* occlusion);

/* How far away what casts the game's stencil shadows is (rsx_rtgi_contact.hlsl):
 * rays through the structure of the last run, which has to be in the same frame
 * and scene, from the shadow toward its light, that meet nothing but people.
 * For each block of 4 x 4 pixels of the scene one ray, from its shadowed pixel
 * nearest the middle; it writes how wide the shadow's edge is there, as the
 * traced sun's (sunLost, rsx_rtgi_light.hlsl): the sigma of a Gaussian across and
 * down, in the scene's texels (0: nobody was met), and how much of the block is
 * in the shadow. All pictures in NON_PIXEL_SHADER_RESOURCE but `blockers`:
 * UNORDERED_ACCESS. Leaves the list's descriptor heaps and compute state
 * changed; 0: nothing was done. */
typedef struct rsx_rtgi_contact
{
    struct ID3D12GraphicsCommandList* list;
    uint32_t width, height;         /* of the scene, in texels: the last run's */
    float lights[4][4];             /* xyz - place * w points to a light, in the rays' world */
    uint32_t lightCount;
    float reach;                    /* nothing further away casts a shadow */
    float discRadius;               /* the light's disc, one unit away (as rsx_rtgi_frame.sunWidth) */
    float rayStart;                 /* the rays' TMin */
    uint32_t instances;             /* the masks of the instances the rays go through */
    struct ID3D12Resource* depth;   /* R32_FLOAT, as the light gets it */
    struct ID3D12Resource* marks;   /* R8_UNORM: 1 where the game's shadow falls */
    struct ID3D12Resource* response; /* the scene's response (rsx_rtgi_frame.response): its alpha tells people */
    struct ID3D12Resource* blockers; /* R16G16B16A16_FLOAT, (width + 3) / 4 x (height + 3) / 4 */
} rsx_rtgi_contact;
int rsx_rtgi_contact_shadows(const rsx_rtgi_contact* contact);

/* Mirrored rays in place of a cube map the game's shaders took a reflection from
 * (rsx_rtgi_reflect.hlsl), through the structure of the last run, which has to be
 * in the same frame and scene. All pictures as large as that scene, and in
 * NON_PIXEL_SHADER_RESOURCE but `output`: UNORDERED_ACCESS. Leaves the list's
 * descriptor heaps and compute state changed; 0: nothing was done. */
typedef struct rsx_rtgi_reflection
{
    struct ID3D12GraphicsCommandList* list;
    uint32_t width, height;         /* the last run's */
    float reach;                    /* in units of the world: from here on nothing counts, */
    float full;                     /* ... up to here it does fully */
    uint32_t show;                  /* diagnostics, 0: none */
    struct ID3D12Resource* depth;   /* R32_FLOAT, as the light gets it */
    struct ID3D12Resource* scene;
    struct ID3D12Resource* share;   /* RGBA16_FLOAT: what the scene gains for each 1 of the cube's colour */
    struct ID3D12Resource* records; /* R32G32B32A32_FLOAT: folded direction, distance, 1 + packed normal; w 0: none */
    struct ID3D12Resource* taken;   /* RGBA16_FLOAT: share * the cube's colour, what of it is in the scene */
    struct ID3D12Resource* output;  /* as the scene */
} rsx_rtgi_reflection;
int rsx_rtgi_reflect(const rsx_rtgi_reflection* reflection);

/* How long the steps take on the card in a frame, in ms: the structure,
 * the rays, the probes, the scene, the occlusion, the reflections; the mean
 * since the last call. Needs the queue's timestamp frequency. */
#define RSX_RTGI_TIMES 6u
void rsx_rtgi_clock(uint64_t ticksPerSecond);
void rsx_rtgi_times(float milliseconds[RSX_RTGI_TIMES]);

/* Releases everything; the GPU must be idle. */
void rsx_rtgi_stop(void);

#ifdef __cplusplus
}
#endif
#endif
