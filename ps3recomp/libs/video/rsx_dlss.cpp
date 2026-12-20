/* rsx_dlss.cpp -- see rsx_dlss.h. */
#include "rsx_dlss.h"

#include <cstdio>
#include <cstring>

#if defined(RSX_HAVE_DLSS_SDK)

#include <d3d12.h>
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_helpers.h>
#include <nvsdk_ngx_helpers_d3d.h>
#include <nvsdk_ngx_params.h>
#include <nvsdk_ngx_helpers_dlssd_d3d.h>
#include <nvsdk_ngx_helpers_dlssg_d3d.h>

namespace
{
    /* NGX asks every application for an id; this one is the port's own. */
    const char* const kProjectId = "5b1d3c52-6a0e-4f57-9c1c-0f2a6f0d7e31";

    ID3D12Device* device = nullptr;
    NVSDK_NGX_Parameter* parameters = nullptr;
    NVSDK_NGX_Handle* feature = nullptr;
    /* Ray Reconstruction and frame generation keep parameters of their own, as
     * NVIDIA advises: a map holds on to whatever the last feature put in it. */
    NVSDK_NGX_Parameter* reconstructParameters = nullptr;   /* there are some: `feature` is Ray Reconstruction */
    NVSDK_NGX_Parameter* betweenParameters = nullptr;
    NVSDK_NGX_Handle* betweenFeature = nullptr;
    NVSDK_NGX_Dimensions betweenRenderSize = {};
    uint32_t renderWidthNow = 0;
    uint32_t renderHeightNow = 0;
    bool started = false;

    void explain(char* reason, uint32_t reasonSize, const char* text, NVSDK_NGX_Result result)
    {
        if (reason && reasonSize)
        {
            std::snprintf(reason, reasonSize, "%s (NGX 0x%08X)", text, (unsigned)result);
        }
    }

    NVSDK_NGX_PerfQuality_Value qualityOf(rsx_dlss_mode mode)
    {
        switch (mode)
        {
        case RSX_DLSS_DLAA: return NVSDK_NGX_PerfQuality_Value_DLAA;
        case RSX_DLSS_BALANCED: return NVSDK_NGX_PerfQuality_Value_Balanced;
        case RSX_DLSS_PERFORMANCE: return NVSDK_NGX_PerfQuality_Value_MaxPerf;
        case RSX_DLSS_ULTRA_PERFORMANCE: return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
        default: return NVSDK_NGX_PerfQuality_Value_MaxQuality;
        }
    }

    void releaseFeature()
    {
        if (feature)
        {
            NVSDK_NGX_D3D12_ReleaseFeature(feature);
            feature = nullptr;
        }
        if (reconstructParameters)
        {
            NVSDK_NGX_D3D12_DestroyParameters(reconstructParameters);
            reconstructParameters = nullptr;
        }
    }

    void NVSDK_CONV logLine(const char* message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature)
    {
        const size_t length = message ? std::strlen(message) : 0;
        std::fprintf(stderr, "[ngx] %s%s", length ? message : "", length && message[length - 1] == '\n' ? "" : "\n");
    }
}

extern "C" int rsx_dlss_start(ID3D12Device* d3dDevice, const wchar_t* dllFolder, const wchar_t* dataFolder,
                              char* reason, uint32_t reasonSize)
{
    if (started)
    {
        return 1;
    }
    const wchar_t* folders[1] = {dllFolder};
    NVSDK_NGX_FeatureCommonInfo common = {};
    common.PathListInfo.Path = folders;
    common.PathListInfo.Length = dllFolder && *dllFolder ? 1u : 0u;
    common.LoggingInfo.LoggingCallback = logLine;
    common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF;
    common.LoggingInfo.DisableOtherLoggingSinks = true;
    NVSDK_NGX_Result result = NVSDK_NGX_D3D12_Init_with_ProjectID(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0",
                                                                  dataFolder, d3dDevice, &common);
    if (NVSDK_NGX_FAILED(result))
    {
        explain(reason, reasonSize, "an NVIDIA RTX card and a current driver are needed", result);
        return 0;
    }
    result = NVSDK_NGX_D3D12_GetCapabilityParameters(&parameters);
    int available = 0;
    if (NVSDK_NGX_SUCCEED(result))
    {
        parameters->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &available);
    }
    if (!available)
    {
        int needsDriver = 0;
        NVSDK_NGX_Result featureResult = result;
        if (parameters)
        {
            parameters->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needsDriver);
            parameters->Get(NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, (int*)&featureResult);
            NVSDK_NGX_D3D12_DestroyParameters(parameters);
            parameters = nullptr;
        }
        explain(reason, reasonSize, needsDriver ? "a newer NVIDIA driver is needed"
                                                : "nvngx_dlss.dll is not beside the game, or this card cannot run it",
                featureResult);
        NVSDK_NGX_D3D12_Shutdown1(d3dDevice);
        return 0;
    }
    device = d3dDevice;
    started = true;
    return 1;
}

extern "C" int rsx_dlss_render_size(rsx_dlss_mode mode, uint32_t outputWidth, uint32_t outputHeight,
                                    uint32_t* renderWidth, uint32_t* renderHeight)
{
    if (!started || mode == RSX_DLSS_OFF)
    {
        return 0;
    }
    if (mode == RSX_DLSS_DLAA)
    {
        *renderWidth = outputWidth;
        *renderHeight = outputHeight;
        return 1;
    }
    unsigned int width = 0, height = 0, maxWidth = 0, maxHeight = 0, minWidth = 0, minHeight = 0;
    float sharpness = 0.0f;
    const NVSDK_NGX_Result result =
        NGX_DLSS_GET_OPTIMAL_SETTINGS(parameters, outputWidth, outputHeight, qualityOf(mode), &width, &height,
                                      &maxWidth, &maxHeight, &minWidth, &minHeight, &sharpness);
    if (NVSDK_NGX_FAILED(result) || !width || !height)
    {
        return 0;
    }
    *renderWidth = width;
    *renderHeight = height;
    return 1;
}

extern "C" int rsx_dlss_reconstruct_available(char* reason, uint32_t reasonSize)
{
    if (!started)
    {
        if (reason && reasonSize)
        {
            std::snprintf(reason, reasonSize, "DLSS is not running");
        }
        return 0;
    }
    int available = 0;
    parameters->Get(NVSDK_NGX_Parameter_SuperSamplingDenoising_Available, &available);
    if (available)
    {
        return 1;
    }
    int needsDriver = 0;
    int initResult = 0;
    parameters->Get(NVSDK_NGX_Parameter_SuperSamplingDenoising_NeedsUpdatedDriver, &needsDriver);
    parameters->Get(NVSDK_NGX_Parameter_SuperSamplingDenoising_FeatureInitResult, &initResult);
    explain(reason, reasonSize,
            needsDriver ? "a newer NVIDIA driver is needed"
                        : "nvngx_dlssd.dll is not beside the game, or this card cannot run it",
            (NVSDK_NGX_Result)initResult);
    return 0;
}

extern "C" int rsx_dlss_create(ID3D12GraphicsCommandList* list, rsx_dlss_mode mode, uint32_t renderWidth,
                               uint32_t renderHeight, uint32_t outputWidth, uint32_t outputHeight, int hdr,
                               int reconstruct)
{
    if (!started)
    {
        return 0;
    }
    releaseFeature();
    NVSDK_NGX_Result result;
    if (reconstruct)
    {
        result = NVSDK_NGX_D3D12_AllocateParameters(&reconstructParameters);
        if (NVSDK_NGX_SUCCEED(result))
        {
            NVSDK_NGX_DLSSD_Create_Params create = {};
            create.InDenoiseMode = NVSDK_NGX_DLSS_Denoise_Mode_DLUnified;
            create.InRoughnessMode = NVSDK_NGX_DLSS_Roughness_Mode_Packed;
            create.InUseHWDepth = NVSDK_NGX_DLSS_Depth_Type_HW;
            create.InWidth = renderWidth;
            create.InHeight = renderHeight;
            create.InTargetWidth = outputWidth;
            create.InTargetHeight = outputHeight;
            create.InPerfQualityValue = qualityOf(mode);
            create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
            result = NGX_D3D12_CREATE_DLSSD_EXT(list, 1, 1, &feature, reconstructParameters, &create);
        }
    }
    else
    {
        NVSDK_NGX_DLSS_Create_Params create = {};
        create.Feature.InWidth = renderWidth;
        create.Feature.InHeight = renderHeight;
        create.Feature.InTargetWidth = outputWidth;
        create.Feature.InTargetHeight = outputHeight;
        create.Feature.InPerfQualityValue = qualityOf(mode);
        create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure |
                                      (hdr ? NVSDK_NGX_DLSS_Feature_Flags_IsHDR : 0);
        result = NGX_D3D12_CREATE_DLSS_EXT(list, 1, 1, &feature, parameters, &create);
    }
    if (NVSDK_NGX_FAILED(result))
    {
        std::fprintf(stderr, "[dlss] %s%ux%u -> %ux%u failed (NGX 0x%08X)\n", reconstruct ? "Ray Reconstruction " : "",
                     renderWidth, renderHeight, outputWidth, outputHeight, (unsigned)result);
        feature = nullptr;
        releaseFeature();
        return 0;
    }
    renderWidthNow = renderWidth;
    renderHeightNow = renderHeight;
    return 1;
}

extern "C" int rsx_dlss_evaluate(ID3D12GraphicsCommandList* list, const rsx_dlss_frame* frame)
{
    if (!feature)
    {
        return 0;
    }
    NVSDK_NGX_Result result;
    if (reconstructParameters)
    {
        NVSDK_NGX_D3D12_DLSSD_Eval_Params evaluate = {};
        evaluate.pInDiffuseAlbedo = frame->albedo;
        evaluate.pInSpecularAlbedo = frame->gloss;
        evaluate.pInNormals = frame->normals;
        evaluate.pInRoughness = frame->normals;
        evaluate.pInColor = frame->colour;
        evaluate.pInOutput = frame->output;
        evaluate.pInDepth = frame->depth;
        evaluate.pInMotionVectors = frame->motion;
        evaluate.pInMotionVectorsReflections = frame->motion;   /* nothing here is mirrored by rays */
        evaluate.InJitterOffsetX = frame->jitterX;
        evaluate.InJitterOffsetY = frame->jitterY;
        evaluate.InRenderSubrectDimensions.Width = renderWidthNow;
        evaluate.InRenderSubrectDimensions.Height = renderHeightNow;
        evaluate.InReset = frame->reset;
        evaluate.InMVScaleX = 1.0f;
        evaluate.InMVScaleY = 1.0f;
        evaluate.InFrameTimeDeltaInMsec = frame->frameMilliseconds;
        result = NGX_D3D12_EVALUATE_DLSSD_EXT(list, feature, reconstructParameters, &evaluate);
    }
    else
    {
        NVSDK_NGX_D3D12_DLSS_Eval_Params evaluate = {};
        evaluate.Feature.pInColor = frame->colour;
        evaluate.Feature.pInOutput = frame->output;
        evaluate.pInDepth = frame->depth;
        evaluate.pInMotionVectors = frame->motion;
        evaluate.InJitterOffsetX = frame->jitterX;
        evaluate.InJitterOffsetY = frame->jitterY;
        evaluate.InRenderSubrectDimensions.Width = renderWidthNow;
        evaluate.InRenderSubrectDimensions.Height = renderHeightNow;
        evaluate.InReset = frame->reset;
        evaluate.InMVScaleX = 1.0f;
        evaluate.InMVScaleY = 1.0f;
        evaluate.InPreExposure = 1.0f;
        evaluate.InExposureScale = 1.0f;
        evaluate.InFrameTimeDeltaInMsec = frame->frameMilliseconds;
        result = NGX_D3D12_EVALUATE_DLSS_EXT(list, feature, parameters, &evaluate);
    }
    if (NVSDK_NGX_FAILED(result))
    {
        static int logged = 0;
        if (logged++ < 8)
        {
            std::fprintf(stderr, "[dlss] evaluate failed (NGX 0x%08X)\n", (unsigned)result);
        }
        return 0;
    }
    return 1;
}

extern "C" int rsx_dlss_between_available(char* reason, uint32_t reasonSize)
{
    if (!started)
    {
        if (reason && reasonSize)
        {
            std::snprintf(reason, reasonSize, "DLSS is not running");
        }
        return 0;
    }
    int available = 0;
    parameters->Get(NVSDK_NGX_Parameter_FrameGeneration_Available, &available);
    if (available)
    {
        return 1;
    }
    int needsDriver = 0;
    int initResult = 0;
    parameters->Get(NVSDK_NGX_Parameter_FrameGeneration_NeedsUpdatedDriver, &needsDriver);
    parameters->Get(NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult, &initResult);
    explain(reason, reasonSize,
            needsDriver ? "a newer NVIDIA driver is needed"
                        : "it needs an RTX 40 or 50 card, nvngx_dlssg.dll beside the game, and Windows' "
                          "hardware-accelerated GPU scheduling",
            (NVSDK_NGX_Result)initResult);
    return 0;
}

extern "C" void rsx_dlss_between_release(void)
{
    if (betweenFeature)
    {
        NVSDK_NGX_D3D12_ReleaseFeature(betweenFeature);
        betweenFeature = nullptr;
    }
    if (betweenParameters)
    {
        NVSDK_NGX_D3D12_DestroyParameters(betweenParameters);
        betweenParameters = nullptr;
    }
}

extern "C" int rsx_dlss_between_create(ID3D12GraphicsCommandList* list, uint32_t width, uint32_t height,
                                       uint32_t renderWidth, uint32_t renderHeight, uint32_t format)
{
    rsx_dlss_between_release();
    if (!started)
    {
        return 0;
    }
    NVSDK_NGX_Result result = NVSDK_NGX_D3D12_AllocateParameters(&betweenParameters);
    if (NVSDK_NGX_SUCCEED(result))
    {
        NVSDK_NGX_DLSSG_Create_Params create = {};
        create.Width = width;
        create.Height = height;
        create.NativeBackbufferFormat = format;
        create.RenderWidth = renderWidth;
        create.RenderHeight = renderHeight;
        result = NGX_D3D12_CREATE_DLSSG(list, 1, 1, &betweenFeature, betweenParameters, &create);
    }
    if (NVSDK_NGX_FAILED(result))
    {
        std::fprintf(stderr, "[framegen] %ux%u with motion at %ux%u failed (NGX 0x%08X)\n", width, height, renderWidth,
                     renderHeight, (unsigned)result);
        betweenFeature = nullptr;
        rsx_dlss_between_release();
        return 0;
    }
    betweenRenderSize.Width = renderWidth;
    betweenRenderSize.Height = renderHeight;
    return 1;
}

extern "C" int rsx_dlss_between_evaluate(ID3D12GraphicsCommandList* list, const rsx_dlss_between_frame* frame)
{
    if (!betweenFeature)
    {
        return 0;
    }
    NVSDK_NGX_D3D12_DLSSG_Eval_Params resources = {};
    resources.pBackbuffer = frame->picture;
    resources.pDepth = frame->depth;
    resources.pMVecs = frame->motion;
    resources.pOutputInterpFrame = frame->output;
    NVSDK_NGX_DLSSG_Opt_Eval_Params options = {};
    options.multiFrameCount = 1;
    options.multiFrameIndex = 1;
    std::memcpy(options.clipToPrevClip, frame->clipToBefore, sizeof(options.clipToPrevClip));
    std::memcpy(options.prevClipToClip, frame->beforeToClip, sizeof(options.prevClipToClip));
    for (int axis = 0; axis < 4; axis++)
    {
        options.cameraViewToClip[axis][axis] = 1.0f;
        options.clipToCameraView[axis][axis] = 1.0f;
        options.clipToLensClip[axis][axis] = 1.0f;
    }
    options.mvecScale[0] = 1.0f;
    options.mvecScale[1] = 1.0f;
    options.mvecsSubrectSize = betweenRenderSize;
    options.depthSubrectSize = betweenRenderSize;
    options.colorBuffersHDR = frame->hdr != 0;
    options.cameraMotionIncluded = true;
    options.reset = frame->reset != 0;
    options.motionVectorsInvalidValue = 65504.0f;   /* none of ours has it */
    const NVSDK_NGX_Result result =
        NGX_D3D12_EVALUATE_DLSSG(list, betweenFeature, betweenParameters, &resources, &options);
    if (NVSDK_NGX_FAILED(result))
    {
        static int logged = 0;
        if (logged++ < 8)
        {
            std::fprintf(stderr, "[framegen] evaluate failed (NGX 0x%08X)\n", (unsigned)result);
        }
        return 0;
    }
    return 1;
}

extern "C" void rsx_dlss_stop(void)
{
    rsx_dlss_between_release();
    releaseFeature();
    if (parameters)
    {
        NVSDK_NGX_D3D12_DestroyParameters(parameters);
        parameters = nullptr;
    }
    if (started)
    {
        NVSDK_NGX_D3D12_Shutdown1(device);
        started = false;
    }
    device = nullptr;
}

#else

extern "C" int rsx_dlss_start(ID3D12Device*, const wchar_t*, const wchar_t*, char* reason, uint32_t reasonSize)
{
    if (reason && reasonSize)
    {
        std::snprintf(reason, reasonSize, "this build was made without the DLSS SDK");
    }
    return 0;
}
extern "C" int rsx_dlss_render_size(rsx_dlss_mode, uint32_t, uint32_t, uint32_t*, uint32_t*) { return 0; }
extern "C" int rsx_dlss_reconstruct_available(char* reason, uint32_t reasonSize)
{
    if (reason && reasonSize)
    {
        std::snprintf(reason, reasonSize, "this build was made without the DLSS SDK");
    }
    return 0;
}
extern "C" int rsx_dlss_create(ID3D12GraphicsCommandList*, rsx_dlss_mode, uint32_t, uint32_t, uint32_t, uint32_t, int, int) { return 0; }
extern "C" int rsx_dlss_evaluate(ID3D12GraphicsCommandList*, const rsx_dlss_frame*) { return 0; }
extern "C" int rsx_dlss_between_available(char* reason, uint32_t reasonSize)
{
    if (reason && reasonSize)
    {
        std::snprintf(reason, reasonSize, "this build was made without the DLSS SDK");
    }
    return 0;
}
extern "C" int rsx_dlss_between_create(ID3D12GraphicsCommandList*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { return 0; }
extern "C" void rsx_dlss_between_release(void) {}
extern "C" int rsx_dlss_between_evaluate(ID3D12GraphicsCommandList*, const rsx_dlss_between_frame*) { return 0; }
extern "C" void rsx_dlss_stop(void) {}

#endif
