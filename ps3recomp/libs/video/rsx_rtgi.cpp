/* rsx_rtgi.cpp -- see rsx_rtgi.h. */
#include "rsx_rtgi.h"

#include <cstdio>
#include <cstring>

#if defined(RSX_HAVE_RTXGI_SDK)

#define NOMINMAX
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <vector>

#include "rtxgi/ddgi/gfx/DDGIVolume_D3D12.h"

/* Made by dxc while building (ps3recomp/CMakeLists.txt): RTXGI's shaders and ours. */
#include "rtgi_blend_distance.h"
#include "rtgi_blend_irradiance.h"
#include "rtgi_cells.h"
#include "rtgi_classify.h"
#include "rtgi_classify_reset.h"
#include "rtgi_contact.h"
#include "rtgi_reflect.h"
#include "rtgi_light.h"
#include "rtgi_occlude.h"
#include "rtgi_reduce.h"
#include "rtgi_reduce_more.h"
#include "rtgi_relocate.h"
#include "rtgi_relocate_reset.h"
#include "rtgi_trace.h"

using Microsoft::WRL::ComPtr;

namespace
{
    constexpr UINT kBanks = 2;
    constexpr UINT kVolumes = 3;
    /* Rays a probe sends out each frame; also compiled into the blending shaders. */
    constexpr int kRays = RTGI_RAYS;
    /* Pictures lit in one frame, at most. */
    constexpr UINT kRunsPerBank = 4;

    /* How far apart a volume's probes are, and how far ahead of the camera and
     * above its line of sight the volume's middle is. One unit is 10 cm. */
    constexpr float kSpacing[kVolumes] = {15.0f, 45.0f, 150.0f};
    constexpr float kAhead[kVolumes] = {80.0f, 200.0f, 600.0f};
    constexpr float kAbove[kVolumes] = {10.0f, 40.0f, 150.0f};

    /* Descriptors: the volumes' constants, each volume's textures (RTXGI sets
     * its tables from the start of the heap, so they never move), our three
     * pictures, the light on the cells (to read and to write), then what changes
     * from run to run. */
    constexpr UINT kVolumeDescriptors = 12;
    constexpr UINT kFirstVolume = 1;
    constexpr UINT kPictures = kFirstVolume + kVolumes * kVolumeDescriptors;
    constexpr UINT kCells = kPictures + 3;
    constexpr UINT kRunFirst = kCells + 2;
    constexpr UINT kLightDescriptors = 8;       /* depth, scene, response, normals, sunlight, output, own, noise */
    constexpr UINT kReflections = 4;            /* passes of the reflections in one run, at most */
    /* ... and as many for the occlusion, for the contact and for each of the reflections */
    constexpr UINT kRunDescriptors = (3 + kReflections) * kLightDescriptors;
    constexpr UINT kStamps = 16;                /* of a bank: 0 to 6, then two for each of the reflections */
    constexpr UINT kReflectionStamps = 7;
    constexpr UINT kDescriptors = kRunFirst + kBanks * kRunsPerBank * kRunDescriptors;

    /* RTXGI's packed volume: the bits that say which planes of probes have
     * just come in and are to be cleared. */
    constexpr uint32_t kClearPlanes = 0x1C000000u;

    struct Constants
    {
        float clipToWorld[3][4];
        float eye[3];
        float farthest;
        float ambient[3];
        float brightest;
        float size[2];
        float pixelSize[2];
        float clipScale[2];
        float clipOffset[2];
        float depthToDistance[2];
        uint32_t view;
        uint32_t turn;
        float sun[3];
        float sunReach;
        float plantSun[3];
        float sunWidth;
        float plantAnswer[3];
        uint32_t sunRays;
        uint32_t noisy;
        uint32_t number;
    };
    constexpr UINT kConstantsBytes = 256;
    static_assert(sizeof(Constants) <= kConstantsBytes, "the constants have outgrown their place");
    constexpr UINT kPieceBytes = 16;

    /* One bank of what the CPU writes for a run. */
    constexpr UINT64 kUploadPieces = kConstantsBytes;
    constexpr UINT64 kUploadInstances = kUploadPieces + 2ull * RSX_RTGI_MAX_PIECES * kPieceBytes;
    constexpr UINT64 kUploadVolumes = kUploadInstances + 2 * sizeof(D3D12_RAYTRACING_INSTANCE_DESC) + 128;
    constexpr UINT64 kVolumeBytes = sizeof(rtxgi::DDGIVolumeDescGPUPacked);
    constexpr UINT64 kUploadRun = (kUploadVolumes + 2 * kVolumes * kVolumeBytes + 255) & ~255ull;

    struct Structure
    {
        ComPtr<ID3D12Resource> buffer;
        ComPtr<ID3D12Resource> scratch;
        UINT64 bufferBytes = 0;
        UINT64 scratchBytes = 0;
    };

    struct Retired
    {
        ComPtr<ID3D12Resource> resource;
        uint32_t run;
    };

    struct State
    {
        ComPtr<ID3D12Device5> device;
        ComPtr<ID3D12DescriptorHeap> heap;
        UINT step = 0;
        ComPtr<ID3D12RootSignature> signature;
        ComPtr<ID3D12PipelineState> cells;
        ComPtr<ID3D12PipelineState> trace;
        ComPtr<ID3D12PipelineState> light;
        ComPtr<ID3D12PipelineState> occlude;
        ComPtr<ID3D12PipelineState> contact;
        ComPtr<ID3D12PipelineState> reflect;
        ComPtr<ID3D12Resource> corners;
        ComPtr<ID3D12Resource> pictures[3];
        ComPtr<ID3D12Resource> cellsAround;         /* NON_PIXEL_SHADER_RESOURCE at rest */
        ComPtr<ID3D12Resource> upload;
        uint8_t* mapped = nullptr;
        ComPtr<ID3D12Resource> volumeConstants;
        rtxgi::d3d12::DDGIVolume volumes[kVolumes];
        bool volumesMade = false;
        bool volumesCleared = false;
        uint32_t age[kVolumes] = {};
        Structure kept;
        Structure moving;
        Structure top;
        bool keptBuilt = false;
        uint32_t runs = 0;
        uint32_t runsInBank[kBanks] = {};
        uint32_t lastBank = ~0u;
        uint32_t lastNumber = 0;
        std::vector<Retired> retired;
        ComPtr<ID3D12QueryHeap> queries;
        ComPtr<ID3D12Resource> queryResults;
        double ticksPerMillisecond = 0.0;
        bool timed[kBanks] = {};
        bool timedLight[kBanks] = {};
        bool timedOcclusion[kBanks] = {};
        double milliseconds[RSX_RTGI_TIMES] = {};       /* summed up */
        /* The last run, for the occlusion. */
        bool stands = false;                /* its structure */
        uint32_t lastRun = 0;               /* ... its number in its bank */
        D3D12_GPU_VIRTUAL_ADDRESS lastUpload = 0;
        /* What the last contact pass's descriptors were written for: another pass of the same run may write
         * them only as they are, as the card reads them when it gets there. */
        uint32_t contactRun = ~0u;
        ID3D12Resource* contactInputs[4] = {};
        bool cellsLit = false;              /* the last run: what the probes know is on the cells */
        uint32_t lastWidth = 0;
        uint32_t lastHeight = 0;
        uint32_t reflectRun = ~0u;          /* the run the reflections are counted in */
        uint32_t reflections = 0;
        uint32_t timedReflections[kBanks] = {};
        uint32_t timesRead = 0;
        bool started = false;
    };
    State* state = nullptr;

    int explain(char* reason, uint32_t reasonSize, const char* text)
    {
        if (reason && reasonSize)
        {
            std::snprintf(reason, reasonSize, "%s", text);
        }
        return 0;
    }

    ComPtr<ID3D12Resource> makeBuffer(UINT64 bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES at,
                                      D3D12_RESOURCE_FLAGS flags, const wchar_t* name)
    {
        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = type;
        D3D12_RESOURCE_DESC description = {};
        description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        description.Width = bytes;
        description.Height = 1;
        description.DepthOrArraySize = 1;
        description.MipLevels = 1;
        description.SampleDesc.Count = 1;
        description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        description.Flags = flags;
        ComPtr<ID3D12Resource> buffer;
        if (FAILED(state->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description, at, nullptr,
                                                          IID_PPV_ARGS(&buffer))))
        {
            return nullptr;
        }
        buffer->SetName(name);
        return buffer;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE descriptor(UINT index)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = state->heap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += (SIZE_T)index * state->step;
        return handle;
    }

    D3D12_GPU_DESCRIPTOR_HANDLE table(UINT index)
    {
        D3D12_GPU_DESCRIPTOR_HANDLE handle = state->heap->GetGPUDescriptorHandleForHeapStart();
        handle.ptr += (UINT64)index * state->step;
        return handle;
    }

    bool makeSignature()
    {
        D3D12_DESCRIPTOR_RANGE fixed[2 + kVolumes] = {};
        for (D3D12_DESCRIPTOR_RANGE& range : fixed)
        {
            range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        }
        fixed[0].NumDescriptors = 3;                    /* t4-t6: the pictures */
        fixed[0].BaseShaderRegister = 4;
        fixed[0].OffsetInDescriptorsFromTableStart = kPictures;
        for (UINT volume = 0; volume < kVolumes; volume++)
        {
            fixed[1 + volume].NumDescriptors = 3;       /* irradiance, distance, data */
            fixed[1 + volume].BaseShaderRegister = 7 + 3 * volume;
            fixed[1 + volume].OffsetInDescriptorsFromTableStart = kFirstVolume + volume * kVolumeDescriptors + 7;
        }
        fixed[1 + kVolumes].NumDescriptors = 1;         /* t21: the light on the cells */
        fixed[1 + kVolumes].BaseShaderRegister = 7 + 3 * kVolumes + 5;
        fixed[1 + kVolumes].OffsetInDescriptorsFromTableStart = kCells;
        D3D12_DESCRIPTOR_RANGE rays = {};
        rays.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        rays.NumDescriptors = 1;
        D3D12_DESCRIPTOR_RANGE scene[2] = {};
        scene[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        scene[0].NumDescriptors = 5;
        scene[0].BaseShaderRegister = 7 + 3 * kVolumes;
        scene[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        scene[1].NumDescriptors = 3;
        scene[1].BaseShaderRegister = 1;
        scene[1].OffsetInDescriptorsFromTableStart = 5;
        D3D12_ROOT_PARAMETER parameters[9] = {};
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[1].Constants.ShaderRegister = 1;
        parameters[1].Constants.Num32BitValues = 21;    /* RtgiCells, RtgiPass, Occlusion or Contact */
        for (UINT index = 0; index < 4; index++)        /* t0-t3: structure, volumes, pieces, corners */
        {
            parameters[2 + index].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            parameters[2 + index].Descriptor.ShaderRegister = index;
        }
        parameters[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[6].DescriptorTable = {2 + kVolumes, fixed};
        parameters[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[7].DescriptorTable = {1, &rays};
        parameters[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[8].DescriptorTable = {2, scene};
        D3D12_STATIC_SAMPLER_DESC sampler = {};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        D3D12_ROOT_SIGNATURE_DESC description = {};
        description.NumParameters = 9;
        description.pParameters = parameters;
        description.NumStaticSamplers = 1;
        description.pStaticSamplers = &sampler;
        ComPtr<ID3DBlob> blob;
        ComPtr<ID3DBlob> errors;
        return SUCCEEDED(D3D12SerializeRootSignature(&description, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) &&
               SUCCEEDED(state->device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                            IID_PPV_ARGS(&state->signature)));
    }

    ComPtr<ID3D12PipelineState> makePipeline(const void* code, size_t bytes)
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC description = {};
        description.pRootSignature = state->signature.Get();
        description.CS = {code, bytes};
        ComPtr<ID3D12PipelineState> pipeline;
        if (FAILED(state->device->CreateComputePipelineState(&description, IID_PPV_ARGS(&pipeline))))
        {
            return nullptr;
        }
        return pipeline;
    }

    bool makePictures()
    {
        static const DXGI_FORMAT formats[3] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R10G10B10A2_UNORM,
                                               DXGI_FORMAT_R11G11B10_FLOAT};
        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        for (UINT index = 0; index < 3; index++)
        {
            D3D12_RESOURCE_DESC description = {};
            description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            description.Width = RSX_RTGI_CELLS_ACROSS * RSX_RTGI_CELL;
            description.Height = (RSX_RTGI_KEPT_ROWS + RSX_RTGI_MOVING_ROWS) * RSX_RTGI_CELL;
            description.DepthOrArraySize = 1;
            description.MipLevels = 1;
            description.Format = formats[index];
            description.SampleDesc.Count = 1;
            description.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            D3D12_CLEAR_VALUE clear = {};
            clear.Format = formats[index];
            if (FAILED(state->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description,
                                                              D3D12_RESOURCE_STATE_RENDER_TARGET, &clear,
                                                              IID_PPV_ARGS(&state->pictures[index]))))
            {
                return false;
            }
            state->pictures[index]->SetName(index == 0 ? L"rtgi cell light" : index == 1 ? L"rtgi cell response"
                                                                                         : L"rtgi cell sunlight");
            state->device->CreateShaderResourceView(state->pictures[index].Get(), nullptr, descriptor(kPictures + index));
        }
        D3D12_RESOURCE_DESC description = state->pictures[1]->GetDesc();
        description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(state->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description,
                                                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                          IID_PPV_ARGS(&state->cellsAround))))
        {
            return false;
        }
        state->cellsAround->SetName(L"rtgi light on the cells");
        state->device->CreateShaderResourceView(state->cellsAround.Get(), nullptr, descriptor(kCells));
        state->device->CreateUnorderedAccessView(state->cellsAround.Get(), nullptr, nullptr, descriptor(kCells + 1));
        return true;
    }

    bool makeVolumes()
    {
        static char names[kVolumes][8] = {"near", "middle", "far"};
        rtxgi::SetInsertPerfMarkers(false);
        state->volumeConstants = makeBuffer(2 * kVolumes * kVolumeBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
                                            D3D12_RESOURCE_FLAG_NONE, L"rtgi volumes");
        if (!state->volumeConstants)
        {
            return false;
        }
        for (UINT index = 0; index < kVolumes; index++)
        {
            rtxgi::DDGIVolumeDesc volume = {};
            volume.name = names[index];
            volume.index = index;
            volume.rngSeed = 1234u + index;
            volume.probeSpacing = {kSpacing[index], 0.7f * kSpacing[index], kSpacing[index]};
            volume.probeCounts = {24, 10, 24};
            volume.probeNumRays = kRays;
            volume.probeNumIrradianceTexels = 8;
            volume.probeNumIrradianceInteriorTexels = 6;
            volume.probeNumDistanceTexels = 16;
            volume.probeNumDistanceInteriorTexels = 14;
            volume.probeHysteresis = 0.0f;
            volume.probeMaxRayDistance = 2000.0f;
            volume.probeIrradianceThreshold = 0.25f;
            volume.probeBrightnessThreshold = 1.0f;     /* at its default, new probes take seconds to light up */
            volume.probeNormalBias = 0.12f * kSpacing[index];
            volume.probeViewBias = 0.35f * kSpacing[index];
            volume.probeRayDataFormat = rtxgi::EDDGIVolumeTextureFormat::F32x4;
            volume.probeIrradianceFormat = rtxgi::EDDGIVolumeTextureFormat::F16x4;
            volume.probeDistanceFormat = rtxgi::EDDGIVolumeTextureFormat::F32x2;
            volume.probeDataFormat = rtxgi::EDDGIVolumeTextureFormat::F16x4;
            volume.probeVariabilityFormat = rtxgi::EDDGIVolumeTextureFormat::F16;
            volume.probeRelocationEnabled = true;
            volume.probeRelocationNeedsReset = true;
            volume.probeMinFrontfaceDistance = 0.35f * kSpacing[index];
            volume.probeClassificationEnabled = true;
            volume.probeClassificationNeedsReset = true;
            volume.movementType = rtxgi::EDDGIVolumeMovementType::Scrolling;

            rtxgi::d3d12::DDGIVolumeResources resources = {};
            const UINT base = kFirstVolume + index * kVolumeDescriptors;
            resources.descriptorHeap.resources = state->heap.Get();
            resources.descriptorHeap.entrySize = state->step;
            resources.descriptorHeap.constantsIndex = 0;
            resources.descriptorHeap.resourceIndicesIndex = 0;
            resources.descriptorHeap.resourceIndices.rayDataUAVIndex = base;
            resources.descriptorHeap.resourceIndices.probeIrradianceUAVIndex = base + 1;
            resources.descriptorHeap.resourceIndices.probeDistanceUAVIndex = base + 2;
            resources.descriptorHeap.resourceIndices.probeDataUAVIndex = base + 3;
            resources.descriptorHeap.resourceIndices.probeVariabilityUAVIndex = base + 4;
            resources.descriptorHeap.resourceIndices.probeVariabilityAverageUAVIndex = base + 5;
            resources.descriptorHeap.resourceIndices.rayDataSRVIndex = base + 6;
            resources.descriptorHeap.resourceIndices.probeIrradianceSRVIndex = base + 7;
            resources.descriptorHeap.resourceIndices.probeDistanceSRVIndex = base + 8;
            resources.descriptorHeap.resourceIndices.probeDataSRVIndex = base + 9;
            resources.descriptorHeap.resourceIndices.probeVariabilitySRVIndex = base + 10;
            resources.descriptorHeap.resourceIndices.probeVariabilityAverageSRVIndex = base + 11;
            resources.bindless.enabled = false;
            resources.bindless.type = rtxgi::d3d12::EBindlessType::RESOURCE_ARRAYS;
            resources.managed.enabled = true;
            resources.managed.device = state->device.Get();
            resources.managed.probeBlendingIrradianceCS = {g_rtgi_blend_irradiance, sizeof(g_rtgi_blend_irradiance)};
            resources.managed.probeBlendingDistanceCS = {g_rtgi_blend_distance, sizeof(g_rtgi_blend_distance)};
            resources.managed.probeRelocation.updateCS = {g_rtgi_relocate, sizeof(g_rtgi_relocate)};
            resources.managed.probeRelocation.resetCS = {g_rtgi_relocate_reset, sizeof(g_rtgi_relocate_reset)};
            resources.managed.probeClassification.updateCS = {g_rtgi_classify, sizeof(g_rtgi_classify)};
            resources.managed.probeClassification.resetCS = {g_rtgi_classify_reset, sizeof(g_rtgi_classify_reset)};
            resources.managed.probeVariability.reductionCS = {g_rtgi_reduce, sizeof(g_rtgi_reduce)};
            resources.managed.probeVariability.extraReductionCS = {g_rtgi_reduce_more, sizeof(g_rtgi_reduce_more)};
            resources.constantsBuffer = state->volumeConstants.Get();
            const rtxgi::ERTXGIStatus status = state->volumes[index].Create(volume, resources);
            if (status != rtxgi::ERTXGIStatus::OK)
            {
                std::fprintf(stderr, "[rtgi] volume %u was not made (RTXGI status %d)\n", index, (int)status);
                return false;
            }
            state->volumesMade = true;
        }
        /* Create made the constants' view only as long as the last index needs. */
        D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
        view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Buffer.NumElements = 2 * kVolumes;
        view.Buffer.StructureByteStride = (UINT)kVolumeBytes;
        state->device->CreateShaderResourceView(state->volumeConstants.Get(), &view, descriptor(0));
        return true;
    }

    void retire(ComPtr<ID3D12Resource>& resource)
    {
        if (resource)
        {
            state->retired.push_back({resource, state->runs});
            resource.Reset();
        }
    }

    bool room(Structure& structure, UINT64 bytes, UINT64 scratchBytes, const wchar_t* name)
    {
        if (structure.bufferBytes < bytes)
        {
            retire(structure.buffer);
            structure.bufferBytes = bytes + bytes / 4;
            structure.buffer = makeBuffer(structure.bufferBytes, D3D12_HEAP_TYPE_DEFAULT,
                                          D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
                                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, name);
        }
        if (structure.scratchBytes < scratchBytes)
        {
            retire(structure.scratch);
            structure.scratchBytes = scratchBytes + scratchBytes / 4;
            structure.scratch = makeBuffer(structure.scratchBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
                                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"rtgi scratch");
        }
        if (!structure.buffer || !structure.scratch)
        {
            structure.bufferBytes = 0;
            structure.scratchBytes = 0;
            return false;
        }
        return true;
    }

    bool buildBottom(ID3D12GraphicsCommandList4* list, Structure& structure, const rsx_rtgi_piece* pieces, uint32_t count,
                     bool often, const wchar_t* name)
    {
        static std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometry;
        geometry.assign(count, {});
        const D3D12_GPU_VIRTUAL_ADDRESS corners = state->corners->GetGPUVirtualAddress();
        for (uint32_t index = 0; index < count; index++)
        {
            D3D12_RAYTRACING_GEOMETRY_DESC& piece = geometry[index];
            piece.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            /* What lets some light through is counted: once. */
            piece.Flags = (pieces[index].flags & (RSX_RTGI_HOLES | RSX_RTGI_BLENDED))
                              ? D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION
                              : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            piece.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            piece.Triangles.VertexCount = pieces[index].count * 3;
            piece.Triangles.VertexBuffer.StartAddress =
                corners + (UINT64)pieces[index].first * 3 * RSX_RTGI_CORNER_BYTES;
            piece.Triangles.VertexBuffer.StrideInBytes = RSX_RTGI_CORNER_BYTES;
        }
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build = {};
        build.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        build.Inputs.Flags = often ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD
                                   : D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        build.Inputs.NumDescs = count;
        build.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        build.Inputs.pGeometryDescs = geometry.data();
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
        state->device->GetRaytracingAccelerationStructurePrebuildInfo(&build.Inputs, &info);
        if (!info.ResultDataMaxSizeInBytes ||
            !room(structure, info.ResultDataMaxSizeInBytes, info.ScratchDataSizeInBytes, name))
        {
            return false;
        }
        build.DestAccelerationStructureData = structure.buffer->GetGPUVirtualAddress();
        build.ScratchAccelerationStructureData = structure.scratch->GetGPUVirtualAddress();
        list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
        return true;
    }

    void allWritten(ID3D12GraphicsCommandList* list)
    {
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        list->ResourceBarrier(1, &barrier);
    }

    void turn(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
              D3D12_RESOURCE_STATES after)
    {
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
        list->ResourceBarrier(1, &barrier);
    }

    void stamp(ID3D12GraphicsCommandList* list, bool timing, uint32_t bank, UINT index)
    {
        if (timing && state->queries)
        {
            list->EndQuery(state->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, bank * kStamps + index);
        }
    }

    /* Once the renderer has waited for the frame that used this bank before. */
    void readTimes(uint32_t bank)
    {
        if (!state->timed[bank] || !state->queries)
        {
            return;
        }
        state->timed[bank] = false;
        const bool light = state->timedLight[bank];
        const bool occlusion = state->timedOcclusion[bank];
        state->timedOcclusion[bank] = false;
        const uint32_t reflections = state->timedReflections[bank];
        state->timedReflections[bank] = 0;
        const D3D12_RANGE range = {bank * kStamps * sizeof(UINT64), (bank * kStamps + kStamps) * sizeof(UINT64)};
        const D3D12_RANGE nothingWritten = {0, 0};
        UINT64* ticks = nullptr;
        if (FAILED(state->queryResults->Map(0, &range, reinterpret_cast<void**>(&ticks))))
        {
            return;
        }
        for (UINT index = 0; index < 5 + reflections; index++)
        {
            if (index && index < 5 && !(index == 4 ? occlusion : light))
            {
                continue;
            }
            const UINT first = index < 4 ? index : index == 4 ? 5 : kReflectionStamps + 2 * (index - 5);
            const UINT64 from = ticks[bank * kStamps + first];
            const UINT64 to = ticks[bank * kStamps + first + 1];
            state->milliseconds[std::min(index, 5u)] +=
                to > from && state->ticksPerMillisecond > 0.0 ? (double)(to - from) / state->ticksPerMillisecond : 0.0;
        }
        state->timesRead++;
        state->queryResults->Unmap(0, &nothingWritten);
    }

    /* Moves the volumes along with the camera. They move by whole probes, and
     * RTXGI clears one plane of them at a time; when there is further to go
     * they start over. */
    void moveVolumes(const rsx_rtgi_frame* frame)
    {
        for (UINT index = 0; index < kVolumes; index++)
        {
            rtxgi::d3d12::DDGIVolume& volume = state->volumes[index];
            const rtxgi::float3 spacing = volume.GetProbeSpacing();
            const float want[3] = {frame->clipToWorld[0][3] + frame->ahead[0] * kAhead[index],
                                   frame->clipToWorld[1][3] + frame->ahead[1] * kAhead[index] + kAbove[index],
                                   frame->clipToWorld[2][3] + frame->ahead[2] * kAhead[index]};
            const rtxgi::float3 now = volume.GetOrigin();
            const bool tooFar = std::fabs(want[0] - now.x) >= 2.0f * spacing.x ||
                                std::fabs(want[1] - now.y) >= 2.0f * spacing.y ||
                                std::fabs(want[2] - now.z) >= 2.0f * spacing.z;
            if (!state->volumesCleared || frame->reset || tooFar)
            {
                const rtxgi::float3 origin = {std::floor(want[0] / spacing.x) * spacing.x,
                                              std::floor(want[1] / spacing.y) * spacing.y,
                                              std::floor(want[2] / spacing.z) * spacing.z};
                volume.SetMovementType(rtxgi::EDDGIVolumeMovementType::Default);
                volume.SetOrigin(origin);
                volume.SetMovementType(rtxgi::EDDGIVolumeMovementType::Scrolling);
                volume.SetScrollAnchor(origin);
                volume.SetProbeRelocationNeedsReset(true);
                volume.SetProbeClassificationNeedsReset(true);
                volume.ClearProbes(frame->list);
                state->age[index] = 0;
            }
            else
            {
                volume.SetScrollAnchor({want[0], want[1], want[2]});
            }
            /* Half of what a probe knows is from the last third of a second;
             * a new one takes what it finds. */
            const float settled = std::exp(-std::min(std::max(frame->milliseconds, 1.0f), 100.0f) / 500.0f);
            const float young = (float)state->age[index] / (float)(state->age[index] + 1u);
            volume.SetProbeHysteresis(std::min(settled, young));
            state->age[index]++;
            volume.Update();
        }
        state->volumesCleared = true;
    }
}

extern "C" int rsx_rtgi_possible(ID3D12Device* d3dDevice, char* reason, uint32_t reasonSize)
{
    ComPtr<ID3D12Device5> device;
    D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 rays = {};
    D3D12_FEATURE_DATA_SHADER_MODEL model = {D3D_SHADER_MODEL_6_5};
    if (FAILED(d3dDevice->QueryInterface(IID_PPV_ARGS(&device))) ||
        FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &rays, sizeof(rays))) ||
        rays.RaytracingTier < D3D12_RAYTRACING_TIER_1_1)
    {
        return explain(reason, reasonSize, "a graphics card with ray tracing is needed");
    }
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model))) ||
        model.HighestShaderModel < D3D_SHADER_MODEL_6_5 ||
        FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) ||
        !options.TypedUAVLoadAdditionalFormats)
    {
        return explain(reason, reasonSize, "the graphics card's driver is too old");
    }
    return 1;
}

extern "C" int rsx_rtgi_start(ID3D12Device* d3dDevice, ID3D12GraphicsCommandList* list, char* reason, uint32_t reasonSize)
{
    if (state)
    {
        return state->started ? 1 : 0;
    }
    if (!rsx_rtgi_possible(d3dDevice, reason, reasonSize))
    {
        return 0;
    }
    ComPtr<ID3D12Device5> device;
    ComPtr<ID3D12GraphicsCommandList4> list4;
    if (FAILED(d3dDevice->QueryInterface(IID_PPV_ARGS(&device))) || FAILED(list->QueryInterface(IID_PPV_ARGS(&list4))))
    {
        return explain(reason, reasonSize, "Windows is too old");
    }
    state = new State;
    state->device = device;
    D3D12_DESCRIPTOR_HEAP_DESC heap = {};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap.NumDescriptors = kDescriptors;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&state->heap))))
    {
        rsx_rtgi_stop();
        return explain(reason, reasonSize, "no room for its descriptors");
    }
    state->step = device->GetDescriptorHandleIncrementSize(heap.Type);
    state->corners = makeBuffer((UINT64)RSX_RTGI_CELLS * 3 * RSX_RTGI_CORNER_BYTES, D3D12_HEAP_TYPE_DEFAULT,
                                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"rtgi corners");
    state->upload = makeBuffer(kUploadRun * kRunsPerBank * kBanks, D3D12_HEAP_TYPE_UPLOAD,
                               D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, L"rtgi upload");
    const D3D12_RANGE nothingRead = {0, 0};
    if (!state->corners || !state->upload ||
        FAILED(state->upload->Map(0, &nothingRead, reinterpret_cast<void**>(&state->mapped))) || !makePictures())
    {
        rsx_rtgi_stop();
        return explain(reason, reasonSize, "no room on the graphics card");
    }
    if (!makeSignature() || !(state->cells = makePipeline(g_rtgi_cells, sizeof(g_rtgi_cells))) ||
        !(state->trace = makePipeline(g_rtgi_trace, sizeof(g_rtgi_trace))) ||
        !(state->light = makePipeline(g_rtgi_light, sizeof(g_rtgi_light))) ||
        !(state->occlude = makePipeline(g_rtgi_occlude, sizeof(g_rtgi_occlude))) || !makeVolumes())
    {
        rsx_rtgi_stop();
        return explain(reason, reasonSize, "its shaders could not be set up");
    }
    /* Contact-hardening shadows are optional: without their pass they look like Softer, and the light and the
     * occlusion work as before. */
    state->contact = makePipeline(g_rtgi_contact, sizeof(g_rtgi_contact));
    state->reflect = makePipeline(g_rtgi_reflect, sizeof(g_rtgi_reflect));      /* optional too: the cube maps stay */
    D3D12_QUERY_HEAP_DESC queries = {};
    queries.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    queries.Count = kStamps * kBanks;
    if (SUCCEEDED(device->CreateQueryHeap(&queries, IID_PPV_ARGS(&state->queries))))
    {
        state->queryResults = makeBuffer(kStamps * kBanks * sizeof(UINT64), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                                         D3D12_RESOURCE_FLAG_NONE, L"rtgi times");
        if (!state->queryResults)
        {
            state->queries.Reset();
        }
    }
    state->started = true;
    return 1;
}

extern "C" ID3D12Resource* rsx_rtgi_corners(void)
{
    return state ? state->corners.Get() : nullptr;
}

extern "C" ID3D12Resource* rsx_rtgi_picture(uint32_t index)
{
    return state && index < 3 ? state->pictures[index].Get() : nullptr;
}

extern "C" int rsx_rtgi_run(const rsx_rtgi_frame* frame)
{
    if (!state || !state->started || frame->bank >= kBanks)
    {
        return 0;
    }
    state->stands = false;
    state->cellsLit = false;
    const uint32_t bank = frame->bank;
    if (bank != state->lastBank || frame->number != state->lastNumber)
    {
        state->lastBank = bank;
        state->lastNumber = frame->number;
        state->runsInBank[bank] = 0;
        readTimes(bank);
        for (size_t index = 0; index < state->retired.size();)
        {
            if (state->runs - state->retired[index].run > 2 * kBanks * kRunsPerBank)
            {
                state->retired.erase(state->retired.begin() + (ptrdiff_t)index);
            }
            else
            {
                index++;
            }
        }
    }
    if (state->runsInBank[bank] >= kRunsPerBank || frame->keptCount > RSX_RTGI_MAX_PIECES ||
        frame->movingCount > RSX_RTGI_MAX_PIECES || (!frame->keptCount && !frame->movingCount))
    {
        return 0;
    }
    ComPtr<ID3D12GraphicsCommandList4> list;
    if (FAILED(frame->list->QueryInterface(IID_PPV_ARGS(&list))))
    {
        return 0;
    }
    const uint32_t run = state->runsInBank[bank]++;
    const bool timing = run == 0;
    const UINT64 uploadAt = ((UINT64)bank * kRunsPerBank + run) * kUploadRun;
    uint8_t* upload = state->mapped + uploadAt;
    const D3D12_GPU_VIRTUAL_ADDRESS uploadAddress = state->upload->GetGPUVirtualAddress() + uploadAt;
    state->runs++;

    Constants constants = {};
    std::memcpy(constants.clipToWorld, frame->clipToWorld, sizeof(constants.clipToWorld));
    for (UINT axis = 0; axis < 3; axis++)
    {
        constants.eye[axis] = frame->clipToWorld[axis][3];
        constants.ambient[axis] = frame->ambient[axis];
    }
    constants.farthest = 2000.0f;
    constants.brightest = 2.0f;         /* the PS3's scene ends there; what is brighter nobody has seen */
    constants.size[0] = (float)frame->width;
    constants.size[1] = (float)frame->height;
    constants.pixelSize[0] = 1.0f / (float)frame->width;
    constants.pixelSize[1] = 1.0f / (float)frame->height;
    constants.clipScale[0] = frame->transform[0];
    constants.clipScale[1] = frame->transform[1];
    constants.clipOffset[0] = frame->transform[4];
    constants.clipOffset[1] = frame->transform[5];
    constants.depthToDistance[0] = frame->depthToDistance[0];
    constants.depthToDistance[1] = frame->depthToDistance[1];
    constants.view = frame->view;
    constants.turn = frame->turn;
    std::memcpy(constants.sun, frame->sun, sizeof(constants.sun));
    constants.sunReach = frame->sunReach;
    constants.sunWidth = frame->sunWidth;
    constants.sunRays = frame->sunRays;
    constants.noisy = frame->noisy && frame->noise ? 1u : 0u;
    constants.number = frame->number;
    std::memcpy(constants.plantSun, frame->plantSun, sizeof(constants.plantSun));
    std::memcpy(constants.plantAnswer, frame->plantAnswer, sizeof(constants.plantAnswer));
    std::memcpy(upload, &constants, sizeof(constants));
    uint8_t* pieces = upload + kUploadPieces;
    for (uint32_t index = 0; index < frame->keptCount; index++)
    {
        const uint32_t words[4] = {frame->kept[index].first, frame->kept[index].flags, 0, 0};
        std::memcpy(pieces + (size_t)index * kPieceBytes, words, sizeof(words));
    }
    for (uint32_t index = 0; index < frame->movingCount; index++)
    {
        const uint32_t words[4] = {frame->moving[index].first, frame->moving[index].flags, 0, 0};
        std::memcpy(pieces + (size_t)(RSX_RTGI_MAX_PIECES + index) * kPieceBytes, words, sizeof(words));
    }

    /* The structure. What stands still is put together again only when there
     * is more or less of it. */
    allWritten(list.Get());             /* an earlier scene's rays are through with the last one */
    stamp(list.Get(), timing, bank, 0);
    if (frame->keptChanged || (frame->keptCount && !state->keptBuilt))
    {
        state->keptBuilt =
            frame->keptCount && buildBottom(list.Get(), state->kept, frame->kept, frame->keptCount, false, L"rtgi kept");
    }
    const bool movingBuilt = frame->movingCount && buildBottom(list.Get(), state->moving, frame->moving,
                                                               frame->movingCount, true, L"rtgi moving");
    allWritten(list.Get());
    D3D12_RAYTRACING_INSTANCE_DESC instances[2] = {};
    for (UINT index = 0; index < 2; index++)
    {
        instances[index].Transform[0][0] = 1.0f;
        instances[index].Transform[1][1] = 1.0f;
        instances[index].Transform[2][2] = 1.0f;
        instances[index].InstanceID = index;
        instances[index].InstanceMask = index ? RSX_RTGI_MOVING_INSTANCE : RSX_RTGI_KEPT_INSTANCE;
    }
    instances[0].AccelerationStructure =
        state->keptBuilt && frame->keptCount ? state->kept.buffer->GetGPUVirtualAddress() : 0;
    instances[1].AccelerationStructure = movingBuilt ? state->moving.buffer->GetGPUVirtualAddress() : 0;
    const UINT64 instancesAt = (uploadAddress + kUploadInstances + 63) & ~63ull;
    std::memcpy(upload + (size_t)(instancesAt - uploadAddress), instances, sizeof(instances));
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC top = {};
    top.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    top.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    top.Inputs.NumDescs = 2;
    top.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    top.Inputs.InstanceDescs = instancesAt;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
    state->device->GetRaytracingAccelerationStructurePrebuildInfo(&top.Inputs, &info);
    if (!room(state->top, info.ResultDataMaxSizeInBytes, info.ScratchDataSizeInBytes, L"rtgi top"))
    {
        return 0;
    }
    top.DestAccelerationStructureData = state->top.buffer->GetGPUVirtualAddress();
    top.ScratchAccelerationStructureData = state->top.scratch->GetGPUVirtualAddress();
    list->BuildRaytracingAccelerationStructure(&top, 0, nullptr);
    allWritten(list.Get());
    stamp(list.Get(), timing, bank, 1);
    state->stands = true;
    state->lastWidth = frame->width;
    state->lastHeight = frame->height;
    state->lastRun = run;
    state->lastUpload = uploadAddress;
    if (timing && state->queries)
    {
        state->timedLight[bank] = frame->light != 0;
    }
    if (!frame->light)
    {
        state->volumesCleared = false;  /* what the probes know will be old when they are asked again */
        if (timing && state->queries)
        {
            list->ResolveQueryData(state->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, bank * kStamps, 2, state->queryResults.Get(),
                                   bank * kStamps * sizeof(UINT64));
            state->timed[bank] = true;
        }
        return 1;
    }

    /* The rays. */
    ID3D12DescriptorHeap* heaps[] = {state->heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    moveVolumes(frame);
    rtxgi::DDGIVolumeDescGPUPacked packed[2 * kVolumes];
    bool scrolled[kVolumes] = {};
    for (UINT index = 0; index < kVolumes; index++)
    {
        packed[index] = state->volumes[index].GetDescGPUPacked();
        packed[kVolumes + index] = packed[index];
        scrolled[index] = (packed[index].packed4 & kClearPlanes) != 0u;
        packed[kVolumes + index].packed4 &= ~kClearPlanes;
    }
    std::memcpy(upload + kUploadVolumes, packed, sizeof(packed));
    list->CopyBufferRegion(state->volumeConstants.Get(), 0, state->upload.Get(), uploadAt + kUploadVolumes, sizeof(packed));
    turn(list.Get(), state->volumeConstants.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    const auto bind = [&](ID3D12PipelineState* pipeline)
    {
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(state->signature.Get());
        list->SetPipelineState(pipeline);
        list->SetComputeRootConstantBufferView(0, uploadAddress);
        list->SetComputeRootShaderResourceView(2, state->top.buffer->GetGPUVirtualAddress());
        list->SetComputeRootShaderResourceView(3, state->volumeConstants->GetGPUVirtualAddress());
        list->SetComputeRootShaderResourceView(4, uploadAddress + kUploadPieces);
        list->SetComputeRootShaderResourceView(5, state->corners->GetGPUVirtualAddress());
        list->SetComputeRootDescriptorTable(6, table(0));
    };
    /* What the probes know of the light on the triangles, for the rays that meet them. */
    const auto lightCells = [&]
    {
        uint32_t keptEnd = 0;
        uint32_t movingEnd = RSX_RTGI_KEPT_CELLS;
        for (uint32_t index = 0; index < frame->keptCount; index++)
        {
            keptEnd = std::max(keptEnd, frame->kept[index].first + frame->kept[index].count);
        }
        for (uint32_t index = 0; index < frame->movingCount; index++)
        {
            movingEnd = std::max(movingEnd, frame->moving[index].first + frame->moving[index].count);
        }
        turn(list.Get(), state->cellsAround.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        bind(state->cells.Get());
        list->SetComputeRootDescriptorTable(7, table(kCells + 1));
        const uint32_t ranges[2][2] = {{0, keptEnd}, {RSX_RTGI_KEPT_CELLS, movingEnd}};
        for (const uint32_t (&range)[2] : ranges)
        {
            const uint32_t rows = (range[1] - range[0] + RSX_RTGI_CELLS_ACROSS - 1) / RSX_RTGI_CELLS_ACROSS;
            if (rows)
            {
                const uint32_t pass[2] = {range[0] / RSX_RTGI_CELLS_ACROSS, range[1]};
                list->SetComputeRoot32BitConstants(1, 2, pass, 0);
                list->Dispatch(RSX_RTGI_CELLS_ACROSS * RSX_RTGI_CELL / 8, (rows * RSX_RTGI_CELL + 7) / 8, 1);
            }
        }
        turn(list.Get(), state->cellsAround.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    };
    lightCells();
    state->cellsLit = true;
    bind(state->trace.Get());
    rtxgi::d3d12::DDGIVolume* volumes[kVolumes];
    for (UINT index = 0; index < kVolumes; index++)
    {
        volumes[index] = &state->volumes[index];
        uint32_t across = 0;
        uint32_t down = 0;
        uint32_t deep = 0;
        volumes[index]->GetRayDispatchDimensions(across, down, deep);
        /* It has just started over, or did in the last frame. */
        const uint32_t pass[3] = {index, state->age[index] == 1u ? 1u : 0u, state->age[index] == 2u ? 1u : 0u};
        list->SetComputeRoot32BitConstants(1, 3, pass, 0);
        list->SetComputeRootDescriptorTable(7, table(kFirstVolume + index * kVolumeDescriptors));
        list->Dispatch((across + 7) / 8, (down + 7) / 8, deep);
    }
    allWritten(list.Get());
    stamp(list.Get(), timing, bank, 2);

    /* The probes. */
    for (rtxgi::d3d12::DDGIVolume* volume : volumes)
    {
        volume->TransitionResources(list.Get(), rtxgi::d3d12::EDDGIExecutionStage::POST_PROBE_TRACE);
    }
    rtxgi::d3d12::UpdateDDGIVolumeProbes(list.Get(), kVolumes, volumes);
    rtxgi::d3d12::RelocateDDGIVolumeProbes(list.Get(), kVolumes, volumes);
    rtxgi::d3d12::ClassifyDDGIVolumeProbes(list.Get(), kVolumes, volumes);
    for (UINT index = 0; index < kVolumes; index++)
    {
        if (scrolled[index] || state->age[index] <= 2u)
        {
            /* RTXGI leaves a plane that has come in black for a frame, and
             * after starting over every probe that was out of use before; this
             * fills them from the rays that were just sent. Once more in the
             * frame after a start: those that stood in the ground have been
             * moved out of it, and all they know is how dark it was in there. */
            volumes[index]->SetIndex(kVolumes + index);
            rtxgi::d3d12::UpdateDDGIVolumeProbes(list.Get(), 1, &volumes[index]);
            volumes[index]->SetIndex(index);
        }
    }
    for (rtxgi::d3d12::DDGIVolume* volume : volumes)
    {
        volume->TransitionResources(list.Get(), rtxgi::d3d12::EDDGIExecutionStage::PRE_GATHER_CS);
    }
    if (std::any_of(state->age, state->age + kVolumes, [](uint32_t age) { return age <= 2u; }))
    {
        lightCells();                       /* before, they knew nothing */
    }
    stamp(list.Get(), timing, bank, 3);

    /* The scene. */
    const UINT runAt = kRunFirst + (bank * kRunsPerBank + run) * kRunDescriptors;
    ID3D12Resource* inputs[5] = {frame->depth, frame->scene, frame->response, frame->normals, frame->sunlight};
    for (UINT index = 0; index < 5; index++)
    {
        state->device->CreateShaderResourceView(inputs[index], nullptr, descriptor(runAt + index));
    }
    state->device->CreateUnorderedAccessView(frame->output, nullptr, nullptr, descriptor(runAt + 5));
    state->device->CreateUnorderedAccessView(frame->own, nullptr, nullptr, descriptor(runAt + 6));
    D3D12_UNORDERED_ACCESS_VIEW_DESC nowhere = {};
    nowhere.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    nowhere.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    state->device->CreateUnorderedAccessView(frame->noise, nullptr, frame->noise ? nullptr : &nowhere, descriptor(runAt + 7));
    bind(state->light.Get());
    list->SetComputeRootDescriptorTable(8, table(runAt));
    list->Dispatch((frame->width + 7) / 8, (frame->height + 7) / 8, 1);
    turn(list.Get(), state->volumeConstants.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
         D3D12_RESOURCE_STATE_COMMON);          /* as the next copy into it expects it, also in this list */
    if (timing && state->queries)
    {
        stamp(list.Get(), timing, bank, 4);
        list->ResolveQueryData(state->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, bank * kStamps, 5, state->queryResults.Get(),
                               bank * kStamps * sizeof(UINT64));
        state->timed[bank] = true;
    }
    return 2;
}

extern "C" int rsx_rtgi_occlude(const rsx_rtgi_occlusion* occlusion)
{
    if (!state || !state->stands)
    {
        return 0;
    }
    ID3D12GraphicsCommandList* list = occlusion->list;
    const uint32_t bank = state->lastBank;
    const bool timing = state->lastRun == 0;
    const UINT at = kRunFirst + (bank * kRunsPerBank + state->lastRun) * kRunDescriptors + kLightDescriptors;
    ID3D12Resource* inputs[5] = {occlusion->depth, occlusion->solid, occlusion->normals, occlusion->own, nullptr};
    D3D12_SHADER_RESOURCE_VIEW_DESC none = {};
    none.Format = DXGI_FORMAT_R32_FLOAT;
    none.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    none.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    none.Texture2D.MipLevels = 1;
    for (UINT index = 0; index < 5; index++)
    {
        state->device->CreateShaderResourceView(inputs[index], inputs[index] ? nullptr : &none, descriptor(at + index));
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC nowhere = {};
    nowhere.Format = DXGI_FORMAT_R32_FLOAT;
    nowhere.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    state->device->CreateUnorderedAccessView(occlusion->term, nullptr, nullptr, descriptor(at + 5));
    state->device->CreateUnorderedAccessView(nullptr, nullptr, &nowhere, descriptor(at + 6));
    state->device->CreateUnorderedAccessView(nullptr, nullptr, &nowhere, descriptor(at + 7));
    ID3D12DescriptorHeap* heaps[] = {state->heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(state->signature.Get());
    list->SetPipelineState(state->occlude.Get());
    list->SetComputeRootConstantBufferView(0, state->lastUpload);
    struct
    {
        float reach, full;
        uint32_t rays, squeeze;
        float beyond;
    } pass = {occlusion->reach, occlusion->full, occlusion->rays, occlusion->squeeze, occlusion->beyond};
    list->SetComputeRoot32BitConstants(1, 5, &pass, 0);
    list->SetComputeRootShaderResourceView(2, state->top.buffer->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(4, state->lastUpload + kUploadPieces);
    list->SetComputeRootShaderResourceView(5, state->corners->GetGPUVirtualAddress());
    list->SetComputeRootDescriptorTable(6, table(0));
    list->SetComputeRootDescriptorTable(8, table(at));
    stamp(list, timing, bank, 5);
    list->Dispatch((occlusion->width + 7) / 8, (occlusion->height + 7) / 8, 1);
    stamp(list, timing, bank, 6);
    if (timing && state->queries)
    {
        list->ResolveQueryData(state->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, bank * kStamps + 5, 2, state->queryResults.Get(),
                               (bank * kStamps + 5) * sizeof(UINT64));
        state->timedOcclusion[bank] = true;
    }
    return 1;
}

extern "C" int rsx_rtgi_contact_shadows(const rsx_rtgi_contact* contact)
{
    if (!state || !state->stands || !state->contact || !contact->lightCount || !contact->width || !contact->height)
    {
        return 0;
    }
    /* Its own block of descriptors: the occlusion's are read from the same run. */
    ID3D12Resource* const inputs[4] = {contact->depth, contact->marks, contact->response, contact->blockers};
    if (state->contactRun == state->runs && std::memcmp(state->contactInputs, inputs, sizeof(inputs)) != 0)
    {
        return 0;
    }
    state->contactRun = state->runs;
    std::memcpy(state->contactInputs, inputs, sizeof(inputs));
    ID3D12GraphicsCommandList* list = contact->list;
    const UINT at =
        kRunFirst + (state->lastBank * kRunsPerBank + state->lastRun) * kRunDescriptors + 2 * kLightDescriptors;
    D3D12_SHADER_RESOURCE_VIEW_DESC none = {};
    none.Format = DXGI_FORMAT_R32_FLOAT;
    none.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    none.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    none.Texture2D.MipLevels = 1;
    for (UINT index = 0; index < 5; index++)
    {
        ID3D12Resource* input = index < 3 ? inputs[index] : nullptr;
        state->device->CreateShaderResourceView(input, input ? nullptr : &none, descriptor(at + index));
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC nowhere = {};
    nowhere.Format = DXGI_FORMAT_R32_FLOAT;
    nowhere.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    state->device->CreateUnorderedAccessView(contact->blockers, nullptr, nullptr, descriptor(at + 5));
    state->device->CreateUnorderedAccessView(nullptr, nullptr, &nowhere, descriptor(at + 6));
    state->device->CreateUnorderedAccessView(nullptr, nullptr, &nowhere, descriptor(at + 7));
    ID3D12DescriptorHeap* heaps[] = {state->heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(state->signature.Get());
    list->SetPipelineState(state->contact.Get());
    list->SetComputeRootConstantBufferView(0, state->lastUpload);
    struct
    {
        float lights[4][4];
        uint32_t lightCount;
        float reach, discRadius, rayStart;
        uint32_t instances;
    } pass = {};
    std::memcpy(pass.lights, contact->lights, sizeof(pass.lights));
    pass.lightCount = std::min(contact->lightCount, 4u);
    pass.reach = contact->reach;
    pass.discRadius = contact->discRadius;
    pass.rayStart = contact->rayStart;
    pass.instances = contact->instances;
    static_assert(sizeof(pass) == 21 * 4, "the root constants of the contact pass");
    list->SetComputeRoot32BitConstants(1, 21, &pass, 0);
    list->SetComputeRootShaderResourceView(2, state->top.buffer->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(4, state->lastUpload + kUploadPieces);
    list->SetComputeRootShaderResourceView(5, state->corners->GetGPUVirtualAddress());
    list->SetComputeRootDescriptorTable(6, table(0));
    list->SetComputeRootDescriptorTable(8, table(at));
    list->Dispatch(((contact->width + 3) / 4 + 7) / 8, ((contact->height + 3) / 4 + 7) / 8, 1);
    return 1;
}

extern "C" int rsx_rtgi_reflect(const rsx_rtgi_reflection* reflection)
{
    if (!state || !state->stands || !state->reflect || reflection->width != state->lastWidth ||
        reflection->height != state->lastHeight)
    {
        return 0;
    }
    if (state->reflectRun != state->runs)
    {
        state->reflectRun = state->runs;
        state->reflections = 0;
    }
    if (state->reflections >= kReflections)
    {
        return 0;
    }
    /* Its own block of descriptors each time: the card has yet to read the ones written before. */
    const uint32_t pass = state->reflections++;
    const uint32_t bank = state->lastBank;
    const UINT at = kRunFirst + (bank * kRunsPerBank + state->lastRun) * kRunDescriptors + (3 + pass) * kLightDescriptors;
    ID3D12Resource* const inputs[5] = {reflection->depth, reflection->scene, reflection->share, reflection->records,
                                       reflection->taken};
    for (UINT index = 0; index < 5; index++)
    {
        state->device->CreateShaderResourceView(inputs[index], nullptr, descriptor(at + index));
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC nowhere = {};
    nowhere.Format = DXGI_FORMAT_R32_FLOAT;
    nowhere.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    state->device->CreateUnorderedAccessView(reflection->output, nullptr, nullptr, descriptor(at + 5));
    state->device->CreateUnorderedAccessView(nullptr, nullptr, &nowhere, descriptor(at + 6));
    state->device->CreateUnorderedAccessView(nullptr, nullptr, &nowhere, descriptor(at + 7));
    ID3D12GraphicsCommandList* list = reflection->list;
    ID3D12DescriptorHeap* heaps[] = {state->heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(state->signature.Get());
    list->SetPipelineState(state->reflect.Get());
    list->SetComputeRootConstantBufferView(0, state->lastUpload);
    struct
    {
        float reach, full;
        uint32_t cellsLit, show;
    } numbers = {reflection->reach, reflection->full, state->cellsLit ? 1u : 0u, reflection->show};
    list->SetComputeRoot32BitConstants(1, sizeof(numbers) / 4, &numbers, 0);
    list->SetComputeRootShaderResourceView(2, state->top.buffer->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(4, state->lastUpload + kUploadPieces);
    list->SetComputeRootShaderResourceView(5, state->corners->GetGPUVirtualAddress());
    list->SetComputeRootDescriptorTable(6, table(0));
    list->SetComputeRootDescriptorTable(8, table(at));
    const bool timing = state->lastRun == 0;
    const UINT first = kReflectionStamps + 2 * pass;
    stamp(list, timing, bank, first);
    list->Dispatch((reflection->width + 7) / 8, (reflection->height + 7) / 8, 1);
    stamp(list, timing, bank, first + 1);
    if (timing && state->queries)
    {
        list->ResolveQueryData(state->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, bank * kStamps + first, 2,
                               state->queryResults.Get(), (UINT64)(bank * kStamps + first) * sizeof(UINT64));
        state->timedReflections[bank] = pass + 1;
    }
    return 1;
}

extern "C" void rsx_rtgi_clock(uint64_t ticksPerSecond)
{
    if (state)
    {
        state->ticksPerMillisecond = (double)ticksPerSecond / 1000.0;
    }
}

extern "C" void rsx_rtgi_times(float milliseconds[RSX_RTGI_TIMES])
{
    for (UINT index = 0; index < RSX_RTGI_TIMES; index++)
    {
        milliseconds[index] =
            state && state->timesRead ? (float)(state->milliseconds[index] / (double)state->timesRead) : 0.0f;
        if (state)
        {
            state->milliseconds[index] = 0.0;
        }
    }
    if (state)
    {
        state->timesRead = 0;
    }
}

extern "C" void rsx_rtgi_stop(void)
{
    if (!state)
    {
        return;
    }
    if (state->volumesMade)
    {
        for (rtxgi::d3d12::DDGIVolume& volume : state->volumes)
        {
            volume.Destroy();
        }
    }
    if (state->mapped)
    {
        state->upload->Unmap(0, nullptr);
    }
    delete state;
    state = nullptr;
}

#else

extern "C" int rsx_rtgi_possible(struct ID3D12Device*, char* reason, uint32_t reasonSize)
{
    if (reason && reasonSize)
    {
        std::snprintf(reason, reasonSize, "this build has no RTXGI");
    }
    return 0;
}
extern "C" int rsx_rtgi_start(struct ID3D12Device* device, struct ID3D12GraphicsCommandList*, char* reason, uint32_t reasonSize)
{
    return rsx_rtgi_possible(device, reason, reasonSize);
}
extern "C" struct ID3D12Resource* rsx_rtgi_corners(void) { return nullptr; }
extern "C" struct ID3D12Resource* rsx_rtgi_picture(uint32_t) { return nullptr; }
extern "C" int rsx_rtgi_run(const rsx_rtgi_frame*) { return 0; }
extern "C" int rsx_rtgi_occlude(const rsx_rtgi_occlusion*) { return 0; }
extern "C" int rsx_rtgi_contact_shadows(const rsx_rtgi_contact*) { return 0; }
extern "C" int rsx_rtgi_reflect(const rsx_rtgi_reflection*) { return 0; }
extern "C" void rsx_rtgi_clock(uint64_t) {}
extern "C" void rsx_rtgi_times(float milliseconds[RSX_RTGI_TIMES])
{
    std::memset(milliseconds, 0, RSX_RTGI_TIMES * sizeof(float));
}
extern "C" void rsx_rtgi_stop(void) {}

#endif
