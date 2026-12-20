/* One ray from a probe: what light comes from there, and how far it is. Where a
 * ray goes and where its answer belongs is RTXGI's to say (its ProbeTraceRGS
 * sample shows the order of things). */
#include "rsx_rtgi_shared.hlsli"

cbuffer RtgiPass : register(b1)
{
    uint volumeIndex;
    uint startsOver;                /* the volume is somewhere else since this frame */
    uint startedOver;               /* ... since the last one */
};
RWTexture2DArray<float4> rays : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const DDGIVolumeDescGPU volume = UnpackDDGIVolumeDescGPU(volumes[volumeIndex]);
    const int rayIndex = (int)id.x;
    const int inPlane = DDGIGetProbesPerPlane(volume.probeCounts);
    if (rayIndex >= volume.probeNumRays || (int)id.y >= inPlane ||
        (int)id.z * inPlane >= volume.probeCounts.x * volume.probeCounts.y * volume.probeCounts.z)
    {
        return;
    }
    const int3 place = DDGIGetProbeCoords((int)id.z * inPlane + (int)id.y, volume);
    const int slot = DDGIGetScrollingProbeIndex(place, volume);
    const uint3 texel = DDGIGetRayDataTexelCoords(rayIndex, slot, volume);
    const bool fixedRay =
        (volume.probeRelocationEnabled || volume.probeClassificationEnabled) && rayIndex < RTXGI_DDGI_NUM_FIXED_RAYS;
    /* Probes that have just come in still have the state of the ones that left,
     * and when some have, rsx_rtgi.cpp uses these rays for all of them. */
    const bool fresh = startsOver || startedOver || volume.probeScrollClear[0] || volume.probeScrollClear[1] ||
                       volume.probeScrollClear[2];
    float state;
    float3 from;
    if (volumeIndex == 0)
    {
        state = DDGILoadProbeState(slot, data0, volume);
        from = DDGIGetProbeWorldPosition(place, volume, data0);
    }
    else if (volumeIndex == 1)
    {
        state = DDGILoadProbeState(slot, data1, volume);
        from = DDGIGetProbeWorldPosition(place, volume, data1);
    }
    else
    {
        state = DDGILoadProbeState(slot, data2, volume);
        from = DDGIGetProbeWorldPosition(place, volume, data2);
    }
    if (state == RTXGI_DDGI_PROBE_STATE_INACTIVE && !fixedRay && !fresh)
    {
        return;
    }
    if (startsOver)
    {
        from = DDGIGetProbeWorldPosition(place, volume);    /* what it was moved by there says nothing here */
    }
    const float3 direction = DDGIGetProbeRayDirection(rayIndex, volume);
    Hit hit;
    if (!castRay(from, direction, farthest, hit))
    {
        DDGIStoreProbeRayMiss(rays, texel, volume, toLight(ambient));
    }
    else if (!hit.front)
    {
        DDGIStoreProbeRayBackfaceHit(rays, texel, volume, hit.distance);
    }
    else if (fixedRay)
    {
        DDGIStoreProbeRayFrontfaceHit(rays, texel, volume, hit.distance);
    }
    else
    {
        DDGIStoreProbeRayFrontfaceHit(rays, texel, volume, leaving(hit, from, direction), hit.distance);
    }
}
