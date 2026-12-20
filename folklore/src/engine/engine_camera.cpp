/*
 * engine_camera.cpp -- tells the renderer where the game's camera goes next
 * (rsx_live_draw_set_camera_source), for the frame warp that comes with
 * "NVIDIA Reflex + Frame Warp" (ps3recomp/libs/video/rsx_live_draw_warp.h).
 *
 * In the Netherworld the right stick turns the camera around the player
 * (US 1.00; func_00085C1C, worked out from the lifted code and checked
 * against recorded turns, folklore/docs/STATUS.md 151). Every frame, with
 * `dt` the frame's seconds and `v` = 128 - the stick's byte:
 *
 *     if |v| <= 79: v = 0
 *     rest += dt * -v / 128 * 80 degrees
 *     step  = 4 * dt * rest;  angle += step;  rest -= step
 *
 * so the stick asks for up to 80 degrees a second, and the turn is fed out
 * over a quarter of a second. In the human world the stick turns nothing: the
 * camera follows the player by itself there, and nothing is said about it.
 * Where a script locks the controls, the game stops this camera or runs it
 * with no time (func_00070CE0), with what was left to turn still in it; and
 * where its menus or scripts take the pad, it takes the stick as centred.
 *
 * Called on the game's thread at every flip, when the frame's camera is done
 * and the next one's not begun.
 */
#include "engine_region.h"
#include "engine_settings.h"

#include <cmath>
#include <cstdint>
#include <cstring>

#include "rsx_live_draw_camera.h"

#if FOLKLORE_CAMERA_KNOWN

extern "C" uint8_t* vm_base;

namespace
{
    constexpr uint32_t kNetherworld = 0x10149B88u;          /* 0: another camera is at work */
    constexpr uint32_t kCameras = 0x100D1A00u;              /* their addresses, */
    constexpr uint32_t kCameraIndex = 0x100D19FCu;          /* ... and which one counts */
    constexpr uint32_t kMode = 0x200u;                      /* 1-8: the stick's */
    constexpr uint32_t kPitch = 0x6180u;                    /* the yaw follows it, in radians */
    constexpr uint32_t kRest = 0x61A0u;                     /* what is still to be turned, pitch and yaw */
    constexpr uint32_t kFollowed = 0x60D0u;                 /* the place it turns around */
    constexpr uint32_t kRanges = 0x10149F7Cu;               /* the pitch's limits, 0xA0 bytes for each kind of place */
    constexpr uint32_t kRangeIndex = 0x100D19F8u;
    constexpr uint32_t kWorldToClip = 0x100BC2D0u;          /* 4 x 4, a point is a row in front of it */
    constexpr uint32_t kStickX = 0x10149AF4u;               /* a byte; y follows it */
    constexpr uint32_t kInvertedY = 0x10149F71u;            /* a byte; x follows it */
    constexpr uint32_t kStopped = 0x101482CFu;              /* two bytes: the camera is not run, or with no time */
    constexpr uint32_t kPadTaken = 0x1014ED4Cu;             /* a byte: the sticks count as centred */
    constexpr uint32_t kPlayer = 0x10149ED0u;               /* what the player is doing: bit 27 of any of three */
    constexpr uint32_t kPlayerState = 0xA4u;                /* ... words there: the camera's stick is not asked */

    constexpr int kDeadzone = 79;
    constexpr float kFullSpeed = 1.396263f;                 /* 80 degrees, a second */
    constexpr float kFedOut = 4.0f;                         /* of the rest, a second */

    uint32_t word(uint32_t guestAddress)
    {
        const uint8_t* bytes = vm_base + guestAddress;
        return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) | ((uint32_t)bytes[2] << 8) | (uint32_t)bytes[3];
    }

    float number(uint32_t guestAddress)
    {
        const uint32_t bits = word(guestAddress);
        float value;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

    bool inMemory(uint32_t guestAddress)
    {
        return guestAddress >= 0x10000000u && guestAddress < 0x50000000u && (guestAddress & 3u) == 0;
    }

    bool stickCounts()
    {
        const uint32_t player = word(kPlayer);
        if (vm_base[kPadTaken] != 0)
        {
            return false;
        }
        return !inMemory(player) || ((word(player + kPlayerState) | word(player + kPlayerState + 4u) |
                                      word(player + kPlayerState + 8u)) & 0x08000000u) == 0;
    }

    float askedFor(uint32_t stick, uint32_t inverted)
    {
        const int away = 128 - (int)vm_base[stick];
        const float speed = away > kDeadzone || away < -kDeadzone ? -(float)away / 128.0f * kFullSpeed : 0.0f;
        return vm_base[inverted] ? -speed : speed;
    }
}

extern "C" int folklore_camera(rsx_live_camera* camera)
{
    const uint32_t index = word(kCameraIndex);
    if (!word(kNetherworld) || index >= 64u)
    {
        return 0;
    }
    const uint32_t at = word(kCameras + 4u * index);
    if (!inMemory(at))
    {
        return 0;
    }
    const uint32_t mode = word(at + kMode);
    camera->byPlayer = mode >= 1u && mode <= 8u && vm_base[kStopped] == 0 && vm_base[kStopped + 1u] == 0;
    camera->pitch = number(at + kPitch);
    camera->yaw = number(at + kPitch + 4u);
    camera->restPitch = camera->byPlayer ? number(at + kRest) : 0.0f;
    camera->restYaw = camera->byPlayer ? number(at + kRest + 4u) : 0.0f;
    const bool asked = camera->byPlayer && stickCounts();
    camera->ratePitch = asked ? askedFor(kStickX + 1u, kInvertedY) : 0.0f;
    camera->rateYaw = asked ? askedFor(kStickX, kInvertedY + 1u) : 0.0f;
    camera->fedOut = kFedOut;
    for (uint32_t axis = 0; axis < 3u; axis++)
    {
        camera->pivot[axis] = number(at + kFollowed + 4u * axis);
    }
    for (uint32_t row = 0; row < 4u; row++)
    {
        for (uint32_t column = 0; column < 4u; column++)
        {
            camera->worldToClip[row][column] = number(kWorldToClip + 16u * column + 4u * row);
        }
    }
    camera->lowestPitch = -1.5f;
    camera->highestPitch = 1.5f;
    const uint32_t ranges = word(kRanges);
    const uint32_t range = word(kRangeIndex);
    if (inMemory(ranges) && range < 256u)
    {
        constexpr float kRadians = 3.14159265f / 180.0f;
        const float one = number(ranges + 0xA0u * range + 0x30u) * kRadians;
        const float other = number(ranges + 0xA0u * range + 0x90u) * kRadians;
        if (std::isfinite(one) && std::isfinite(other) && one != other)
        {
            camera->lowestPitch = one < other ? one : other;
            camera->highestPitch = one < other ? other : one;
        }
    }
    const float all[] = {camera->pitch, camera->yaw, camera->restPitch, camera->restYaw,
                         camera->pivot[0], camera->pivot[1], camera->pivot[2]};
    for (const float value : all)
    {
        if (!std::isfinite(value) || value > 1.0e6f || value < -1.0e6f)
        {
            return 0;
        }
    }
    return 1;
}

void engineCameraApply()
{
    rsx_live_draw_set_camera_source(folklore_camera);
}

#else

void engineCameraApply()
{
}

#endif
