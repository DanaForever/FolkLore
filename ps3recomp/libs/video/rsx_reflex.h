/*
 * rsx_reflex.h -- NVIDIA Reflex for the D3D12 renderer (rsx_live_draw.c): the
 * frame limiter that goes with frame generation, and by itself where it is
 * chosen. It holds the game back right
 * before it reads the controller, for as long as a finished frame would only
 * have waited for the display. Through the driver's own nvapi64.dll; on a PC
 * without one every call does nothing.
 */
#ifndef RSX_REFLEX_H
#define RSX_REFLEX_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ID3D12Device;

/* What happens to a frame, in this order. */
typedef enum rsx_reflex_marker
{
    RSX_REFLEX_GAME_START = 0,    /* right after rsx_reflex_sleep */
    RSX_REFLEX_GAME_END = 1,      /* the game has issued its flip */
    RSX_REFLEX_DRAW_START = 2,    /* before its first Direct3D call */
    RSX_REFLEX_DRAW_END = 3,      /* submitted */
    RSX_REFLEX_PRESENT_START = 4, /* around handing it over for the display */
    RSX_REFLEX_PRESENT_END = 5,
} rsx_reflex_marker;

/* 1 when the driver has Reflex for this device. */
int rsx_reflex_start(struct ID3D12Device* device);
void rsx_reflex_stop(void);

/* On: the driver keeps frames from queueing up, and starts them no closer
 * together than `shortestFrame` microseconds (0: no limit). Not every frame:
 * the setting stays. */
void rsx_reflex_set(int on, uint32_t shortestFrame);

/* Once a frame, at its very start, on the game's thread. Returns when the
 * driver says the frame should begin. */
void rsx_reflex_sleep(void);

/* `frame` counts up by one from frame to frame. Any thread. */
void rsx_reflex_mark(uint64_t frame, rsx_reflex_marker marker);

/* How the display shows the frames now. Cheap enough to ask a few times a
 * second. Returns 0 when the driver does not say. */
typedef struct rsx_reflex_display
{
    int on;                /* the driver has low latency mode on */
    int variableRefresh;   /* it follows the frames (G-SYNC); only while the window is in front */
    int directFlip;        /* Windows hands the frames straight to it */
} rsx_reflex_display;
int rsx_reflex_look(rsx_reflex_display* display);

/* What the driver measured over the last frames, in milliseconds on average:
 * from the game's start of a frame to its picture finished on the card, and
 * between two of them. 0 when it has nothing yet. */
typedef struct rsx_reflex_report
{
    float startToFinished;
    float betweenFrames;
    float cardBusy;
} rsx_reflex_report;
int rsx_reflex_measure(rsx_reflex_report* report);

#ifdef __cplusplus
}
#endif
#endif
