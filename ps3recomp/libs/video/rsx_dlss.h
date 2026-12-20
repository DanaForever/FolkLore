/*
 * rsx_dlss.h -- NVIDIA DLSS super resolution / DLAA, Ray Reconstruction and
 * frame generation for the D3D12 renderer (rsx_live_draw.c), through NGX. Built
 * only when the DLSS SDK is given to CMake (PS3RECOMP_DLSS_SDK); without it
 * every call reports "unavailable".
 * The SDK and its DLLs are NVIDIA's and are not part of this repository.
 */
#ifndef RSX_DLSS_H
#define RSX_DLSS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

typedef enum rsx_dlss_mode
{
    RSX_DLSS_OFF = 0,
    RSX_DLSS_DLAA = 1,              /* the output's own size */
    RSX_DLSS_QUALITY = 2,           /* 2/3 of it each way */
    RSX_DLSS_BALANCED = 3,          /* 0.58 */
    RSX_DLSS_PERFORMANCE = 4,       /* 1/2 */
    RSX_DLSS_ULTRA_PERFORMANCE = 5, /* 1/3 */
} rsx_dlss_mode;

/* Starts NGX on the device. `dllFolder` holds nvngx_dlss.dll, `dataFolder` is
 * where NGX may write its logs. 1 when DLSS can be used here; otherwise
 * `reason` (if given) says why not. */
int rsx_dlss_start(struct ID3D12Device* device, const wchar_t* dllFolder, const wchar_t* dataFolder,
                   char* reason, uint32_t reasonSize);

/* The size to render at for an output size and mode. */
int rsx_dlss_render_size(rsx_dlss_mode mode, uint32_t outputWidth, uint32_t outputHeight,
                         uint32_t* renderWidth, uint32_t* renderHeight);

/* Ray Reconstruction: DLSS that also takes out the noise of light by a few rays
 * a pixel. Needs rsx_dlss_start. 1 when the card, the driver and nvngx_dlssd.dll
 * (beside nvngx_dlss.dll) can do it; otherwise `reason` says why not. */
int rsx_dlss_reconstruct_available(char* reason, uint32_t reasonSize);

/* Makes the DLSS feature for these sizes (recorded on `list`). The one before
 * is released, so the GPU must be done with it. `hdr`: colour is linear and
 * may exceed 1; otherwise it is display encoded, 0-1. `reconstruct`: with Ray
 * Reconstruction, whose colour is always linear. */
int rsx_dlss_create(struct ID3D12GraphicsCommandList* list, rsx_dlss_mode mode, uint32_t renderWidth,
                    uint32_t renderHeight, uint32_t outputWidth, uint32_t outputHeight, int hdr, int reconstruct);

typedef struct rsx_dlss_frame
{
    struct ID3D12Resource* colour;  /* render size, NON_PIXEL_SHADER_RESOURCE */
    struct ID3D12Resource* depth;   /* render size, 0 near - 1 far, NON_PIXEL_SHADER_RESOURCE */
    struct ID3D12Resource* motion;  /* render size, RG: where the pixel was the frame before minus where it is, in
                                     * render pixels, x right, y down, both without jitter */
    struct ID3D12Resource* output;  /* output size, UNORDERED_ACCESS */
    float jitterX, jitterY;         /* how far this frame's picture was shifted, in render pixels, x right, y down:
                                     * a point lands this much right of and below where it would without jitter */
    int reset;                      /* nothing in common with the frame before */
    float frameMilliseconds;
    /* For Ray Reconstruction only, as large as colour and in the same state. */
    struct ID3D12Resource* albedo;  /* what a surface sends back of the light that falls on it, linear */
    struct ID3D12Resource* gloss;   /* ... as a mirror does */
    struct ID3D12Resource* normals; /* xyz, length 1 or nothing; w the roughness */
} rsx_dlss_frame;

/* Records the upscale. It leaves the list's descriptor heaps, pipeline and
 * root signature changed. */
int rsx_dlss_evaluate(struct ID3D12GraphicsCommandList* list, const rsx_dlss_frame* frame);

/* Frame generation: a picture half way between the last two. Needs
 * rsx_dlss_start. 1 when the card, the driver and nvngx_dlssg.dll (beside
 * nvngx_dlss.dll) can do it; otherwise `reason` says why not. */
int rsx_dlss_between_available(char* reason, uint32_t reasonSize);

/* Makes the feature for pictures of this size and DXGI_FORMAT, with depth and
 * motion at the render size (recorded on `list`). The one before is released,
 * so the GPU must be done with it. */
int rsx_dlss_between_create(struct ID3D12GraphicsCommandList* list, uint32_t width, uint32_t height,
                            uint32_t renderWidth, uint32_t renderHeight, uint32_t format);
void rsx_dlss_between_release(void);

/* The camera's place, axes, planes and projection, which the SDK also has room
 * for, are left out: they changed nothing in the picture (310.9, tried on a
 * scene with a known answer), while each of these does. */
typedef struct rsx_dlss_between_frame
{
    struct ID3D12Resource* picture; /* this frame without its UI, as a display takes it: 0-1, gamma or (hdr) PQ
                                     * encoded; NON_PIXEL_SHADER_RESOURCE, as depth and motion are */
    struct ID3D12Resource* depth;   /* as in rsx_dlss_frame */
    struct ID3D12Resource* motion;  /* as in rsx_dlss_frame */
    struct ID3D12Resource* output;  /* the size and format of `picture`, UNORDERED_ACCESS */
    float clipToBefore[4][4];       /* clip space now to clip space the frame before, for what stands still: a point
                                     * is a row in front of the matrix, and there is no jitter in it */
    float beforeToClip[4][4];       /* ... and back */
    int hdr;
    int reset;                      /* the frame before is not the one it was given last: the output is `picture` */
} rsx_dlss_between_frame;

/* Records it. Leaves the list's descriptor heaps, pipeline and root signature
 * changed. */
int rsx_dlss_between_evaluate(struct ID3D12GraphicsCommandList* list, const rsx_dlss_between_frame* frame);

/* Releases everything; the GPU must be idle. */
void rsx_dlss_stop(void);

#ifdef __cplusplus
}
#endif
#endif
