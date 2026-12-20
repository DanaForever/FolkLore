/*
 * rsx_live_draw_camera.h -- what a title's own code can tell the live renderer
 * about the camera the player turns: where it stands in its turn, and where
 * that goes from here. The renderer sees a camera only as matrices of the
 * frame it draws; with this it knows the angles the next frames will have, and
 * turns a finished picture there before it is shown (rsx_live_draw_warp.h).
 */
#ifndef RSX_LIVE_DRAW_CAMERA_H
#define RSX_LIVE_DRAW_CAMERA_H

#ifdef __cplusplus
extern "C" {
#endif

/* A camera that turns around a place (`pivot`). Its angles go on like this:
 * `rate` is added to `rest` every second, and `fedOut` of the rest, each
 * second, to the angle. Angles in radians. A larger yaw turns it to the
 * right, a larger pitch up. */
typedef struct rsx_live_camera
{
    int byPlayer;                 /* ... as long as it is the player who turns it; 0: the angles and rates say nothing */
    float yaw, pitch;
    float restYaw, restPitch;
    float rateYaw, ratePitch;
    float fedOut;
    float lowestPitch, highestPitch;
    float pivot[3];
    float worldToClip[4][4];      /* the rows x, y, z, w a point of the world is multiplied by, z from -w to w */
} rsx_live_camera;

/* Asked on the title's thread at every flip, with the camera of the frame that
 * ends there. Returns 0 when nothing is known of it, not even its place: the
 * pictures are left as they are then. */
typedef int (*rsx_live_camera_source)(rsx_live_camera* camera);
void rsx_live_draw_set_camera_source(rsx_live_camera_source source);

#ifdef __cplusplus
}
#endif
#endif
