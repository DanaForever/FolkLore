/* rsx_reflex.cpp -- see rsx_reflex.h. */
#include "rsx_reflex.h"

#if defined(_WIN32)

#include <windows.h>
#include <d3d12.h>

#include <atomic>
#include <cstdio>
#include <cstring>

/* The few entry points and structures used, as NVIDIA's public NVAPI header
 * (github.com/NVIDIA/nvapi, MIT) declares them, so that building the port
 * needs nothing more.
 *
 * NVAPI can also be told about a second queue that only presents
 * (NvAPI_D3D12_NotifyOutOfBandCommandQueue). With the game's own queue not
 * presenting at all, that turned low latency mode off altogether (driver
 * 621.47), so the display queue is left as the one Reflex sees. */
namespace
{
    typedef int Status;                     /* 0: done */
    constexpr Status kOk = 0;

    enum EntryPoint : uint32_t
    {
        kInitialize = 0x0150e828u,
        kGetSleepStatus = 0xaef96ca1u,
        kSetSleepMode = 0xac1ca9e0u,
        kSleep = 0x852cd1d2u,
        kGetLatency = 0x1a587f9cu,
        kSetLatencyMarker = 0xd9984c05u,
    };

    struct SleepMode
    {
        uint32_t version;
        uint8_t lowLatencyMode;
        uint8_t lowLatencyBoost;
        uint32_t minimumIntervalUs;
        uint8_t useMarkersToOptimize;
        uint8_t useMinQueueTime;
        uint8_t reserved[30];
    };

    struct SleepStatus
    {
        uint32_t version;
        uint8_t lowLatencyMode;
        uint8_t fullscreenVrr;
        uint8_t controlPanelVsyncOn;
        uint32_t sleepIntervalUs;
        uint8_t useGameSleep;
        uint8_t fullscreenIndependentFlip;
        uint8_t frameGenerationMultiplier;
        uint8_t dynamicFrameGeneration;
        uint32_t dynamicFrameTimeTargetUs;
        uint8_t reserved[114];
    };

    struct LatencyMarker
    {
        uint32_t version;
        uint64_t frameId;
        int32_t markerType;
        uint64_t reserved0;
        uint8_t reserved[56];
    };

    struct FrameReport
    {
        uint64_t frameId;
        uint64_t inputSampleTime;
        uint64_t simulationStartTime;
        uint64_t simulationEndTime;
        uint64_t renderSubmitStartTime;
        uint64_t renderSubmitEndTime;
        uint64_t presentStartTime;
        uint64_t presentEndTime;
        uint64_t driverStartTime;
        uint64_t driverEndTime;
        uint64_t osRenderQueueStartTime;
        uint64_t osRenderQueueEndTime;
        uint64_t gpuRenderStartTime;
        uint64_t gpuRenderEndTime;
        uint32_t gpuActiveRenderTimeUs;
        uint32_t gpuFrameTimeUs;
        uint64_t cameraConstructedTime;
        uint32_t crossAdapterCopyTimeUs;
        uint32_t aiFrameTimeUs;
        uint8_t reserved[104];
    };

    struct LatencyResult
    {
        uint32_t version;
        FrameReport reports[64];            /* the newest last */
        uint8_t reserved[32];
    };

    template <typename Structure>
    constexpr uint32_t versionOf(uint32_t number)
    {
        return (uint32_t)sizeof(Structure) | (number << 16);
    }

    typedef void* (*QueryInterfaceFunction)(uint32_t);
    Status (*setSleepMode)(IUnknown*, SleepMode*) = nullptr;
    Status (*getSleepStatus)(IUnknown*, SleepStatus*) = nullptr;
    Status (*sleepUntilStart)(IUnknown*) = nullptr;
    Status (*setLatencyMarker)(IUnknown*, LatencyMarker*) = nullptr;
    Status (*getLatency)(IUnknown*, LatencyResult*) = nullptr;

    /* Null while Reflex is not in use; the calls come from several threads. */
    std::atomic<ID3D12Device*> activeDevice{nullptr};

    template <typename Function>
    bool find(QueryInterfaceFunction query, EntryPoint id, Function& function)
    {
        function = reinterpret_cast<Function>(query(id));
        return function != nullptr;
    }

    void noteFailure(const char* what, Status status)
    {
        static std::atomic<int> logged{0};
        if (status != kOk && logged.fetch_add(1) < 8)
        {
            std::fprintf(stderr, "[reflex] %s failed (NVAPI %d)\n", what, status);
        }
    }
}

extern "C" int rsx_reflex_start(ID3D12Device* device)
{
    if (activeDevice.load())
    {
        return 1;
    }
    /* From System32 only: the driver puts it there. */
    HMODULE library = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const QueryInterfaceFunction query =
        library ? reinterpret_cast<QueryInterfaceFunction>(GetProcAddress(library, "nvapi_QueryInterface")) : nullptr;
    Status (*initialize)() = nullptr;
    if (!device || !query || !find(query, kInitialize, initialize) || initialize() != kOk ||
        !find(query, kSetSleepMode, setSleepMode) || !find(query, kGetSleepStatus, getSleepStatus) ||
        !find(query, kSleep, sleepUntilStart) || !find(query, kSetLatencyMarker, setLatencyMarker) ||
        !find(query, kGetLatency, getLatency))
    {
        std::fprintf(stderr, "[reflex] not available: no NVIDIA driver that has it\n");
        return 0;
    }
    /* The driver may be there for another card than the one that draws. */
    SleepMode mode = {};
    mode.version = versionOf<SleepMode>(1);
    SleepStatus status = {};
    status.version = versionOf<SleepStatus>(1);
    const Status set = setSleepMode(device, &mode);
    const Status asked = getSleepStatus(device, &status);
    if (set != kOk || asked != kOk)
    {
        std::fprintf(stderr, "[reflex] not available: not for the card in use (NVAPI %d, %d)\n", set, asked);
        return 0;
    }
    device->AddRef();
    activeDevice.store(device);
    return 1;
}

extern "C" void rsx_reflex_stop(void)
{
    ID3D12Device* const device = activeDevice.load();
    if (device)
    {
        rsx_reflex_set(0, 0);
        activeDevice.store(nullptr);
        device->Release();
    }
}

extern "C" void rsx_reflex_set(int on, uint32_t shortestFrame)
{
    ID3D12Device* const device = activeDevice.load();
    if (!device)
    {
        return;
    }
    SleepMode mode = {};
    mode.version = versionOf<SleepMode>(1);
    mode.lowLatencyMode = on ? 1 : 0;
    mode.minimumIntervalUs = on ? shortestFrame : 0u;
    mode.useMarkersToOptimize = on ? 1 : 0;
    noteFailure("setting it", setSleepMode(device, &mode));
}

extern "C" void rsx_reflex_sleep(void)
{
    ID3D12Device* const device = activeDevice.load();
    if (device)
    {
        noteFailure("its wait", sleepUntilStart(device));
    }
}

extern "C" void rsx_reflex_mark(uint64_t frame, rsx_reflex_marker marker)
{
    ID3D12Device* const device = activeDevice.load();
    if (!device)
    {
        return;
    }
    LatencyMarker mark = {};
    mark.version = versionOf<LatencyMarker>(1);
    mark.frameId = frame;
    mark.markerType = (int32_t)marker;
    noteFailure("a mark", setLatencyMarker(device, &mark));
}

extern "C" int rsx_reflex_look(rsx_reflex_display* display)
{
    std::memset(display, 0, sizeof(*display));
    ID3D12Device* const device = activeDevice.load();
    SleepStatus status = {};
    status.version = versionOf<SleepStatus>(1);
    if (!device || getSleepStatus(device, &status) != kOk)
    {
        return 0;
    }
    display->on = status.lowLatencyMode;
    display->variableRefresh = status.fullscreenVrr;
    display->directFlip = status.fullscreenIndependentFlip;
    return 1;
}

extern "C" int rsx_reflex_measure(rsx_reflex_report* report)
{
    std::memset(report, 0, sizeof(*report));
    ID3D12Device* const device = activeDevice.load();
    if (!device)
    {
        return 0;
    }
    static LatencyResult result;            /* 14 KB; one thread asks */
    std::memset(&result, 0, sizeof(result));
    result.version = versionOf<LatencyResult>(1);
    if (getLatency(device, &result) != kOk)
    {
        return 0;
    }
    double startToFinished = 0.0;
    double between = 0.0;
    double busy = 0.0;
    int count = 0;
    for (const FrameReport& frame : result.reports)
    {
        if (frame.simulationStartTime && frame.gpuRenderEndTime > frame.simulationStartTime)
        {
            startToFinished += (double)(frame.gpuRenderEndTime - frame.simulationStartTime);
            between += (double)frame.gpuFrameTimeUs;
            busy += (double)frame.gpuActiveRenderTimeUs;
            count++;
        }
    }
    if (!count)
    {
        return 0;
    }
    report->startToFinished = (float)(startToFinished / count / 1000.0);
    report->betweenFrames = (float)(between / count / 1000.0);
    report->cardBusy = (float)(busy / count / 1000.0);
    return 1;
}

#else

extern "C" int rsx_reflex_start(ID3D12Device*) { return 0; }
extern "C" void rsx_reflex_stop(void) {}
extern "C" void rsx_reflex_set(int, uint32_t) {}
extern "C" void rsx_reflex_sleep(void) {}
extern "C" void rsx_reflex_mark(uint64_t, rsx_reflex_marker) {}
extern "C" int rsx_reflex_look(rsx_reflex_display*) { return 0; }
extern "C" int rsx_reflex_measure(rsx_reflex_report*) { return 0; }

#endif
