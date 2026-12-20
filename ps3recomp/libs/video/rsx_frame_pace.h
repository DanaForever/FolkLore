/*
 * rsx_frame_pace.h -- keeps the game in step with the display while NVIDIA
 * Reflex limits its frame rate (rsx_live_draw_framegen.h): with one picture for
 * each of its frames, or with several that frame generation makes. Plain
 * arithmetic: times go in, one interval comes out.
 *
 * The display takes one picture a refresh, in the order they were presented.
 * So a frame of the game has to start every so many refreshes, and its first
 * picture has to be presented in time for its refresh, but not long before:
 * a picture that waits in the display's queue is only older when it is seen.
 * The limiter (rsx_reflex.h) keeps the rate. This watches how long the
 * pictures wait, and has frames start a little further apart while that is
 * too long and a little closer together when it gets tight. How early a
 * picture must come is not assumed but learned from the ones that came too
 * late: next to nothing when Windows hands pictures straight to the display,
 * more than a refresh when it composes them.
 *
 * All that is for a display that refreshes at a fixed rate. One that follows
 * the pictures (G-SYNC) takes each when it comes, so there it is for the
 * times of presenting to be even: rsx_free_pace, at the end.
 */
#ifndef RSX_FRAME_PACE_H
#define RSX_FRAME_PACE_H

#include <stdint.h>
#include <string.h>

#define RSX_PACE_KEPT 64u                  /* presents remembered */
#define RSX_PACE_WINDOW 8u                 /* frames looked at before each decision */
#define RSX_PACE_SPARE 0.004               /* seconds a picture should be early */
#define RSX_PACE_CLOSE_ENOUGH 0.0015
#define RSX_PACE_FORGET 120.0              /* seconds after which it tries again whether less will do */

typedef struct rsx_pace_present
{
    uint32_t id;
    uint32_t frame;                        /* which of the game's frames it shows, counted here */
    uint32_t due;                          /* refreshes from the beginning until it should go up */
    uint32_t firstDue;                     /* ... and its frame's first picture */
    double firstPresented;                 /* when that one was presented */
    int onPace;                            /* ... about as long after the last frame's as it should be */
} rsx_pace_present;

typedef struct rsx_frame_pace
{
    double refresh;                        /* seconds between two refreshes of the display */
    uint32_t hold;                         /* refreshes each picture stays */
    uint32_t pictures;                     /* pictures for each frame of the game */

    rsx_pace_present presents[RSX_PACE_KEPT];
    rsx_pace_present last;

    /* The newest picture known to have been on the display. */
    uint32_t seenId;
    uint32_t seenFrame;
    uint32_t seenDue;
    uint32_t seenRefresh;
    double tooLate;                        /* this early was not early enough */
    double tooLateAt;

    double least;                          /* the shortest wait in this window */
    uint32_t looked;
    uint32_t slow;                         /* ... of these frames, how many came off pace */
    double offset;                         /* seconds added to the time between frames */

    /* For a log: since they were last cleared. */
    uint32_t shown;                        /* refreshes the pictures seen were due for */
    uint32_t repeated;                     /* refreshes that showed the one before again */
    double waited;                         /* the last window's least */
} rsx_frame_pace;

/* Starts over: another display mode, another window, another rate. The
 * refresh rate has to be the exact one. (Worked out from the statistics below
 * it came out up to 4 % too low while the PC was busy: not every refresh is
 * counted then.) */
static inline void rsx_pace_begin(rsx_frame_pace* pace, double refreshSeconds, uint32_t hold, uint32_t pictures)
{
    memset(pace, 0, sizeof(*pace));
    pace->refresh = refreshSeconds;
    pace->hold = hold;
    pace->pictures = pictures;
    pace->least = 1.0;
}

/* A picture is being presented as number `id`, `interval` refreshes after the
 * one before it. `first`: it is the first one of a frame of the game. A frame
 * shown as one picture has the interval of them all, and goes up where its
 * last one would. One that stays longer than one present can say is presented
 * again for the rest. */
static inline void rsx_pace_presented(rsx_frame_pace* pace, uint32_t id, uint32_t interval, int first, double time)
{
    rsx_pace_present* present = &pace->last;
    if (first)
    {
        const double wanted = pace->refresh * (double)(pace->hold * pace->pictures);
        const double apart = time - present->firstPresented;
        present->frame++;
        present->firstDue = present->due + (interval < pace->hold ? interval : pace->hold);
        present->firstPresented = time;
        present->onPace = apart > 0.8 * wanted && apart < 1.2 * wanted;
    }
    present->id = id;
    present->due += interval;
    pace->presents[id % RSX_PACE_KEPT] = *present;
}

/* Pictures go up that are not at this pace: what they say about the display
 * does not count, and the next ones that are start a new stretch. */
static inline void rsx_pace_pause(rsx_frame_pace* pace)
{
    pace->seenId = 0;
    pace->looked = 0;
    pace->slow = 0;
    pace->least = 1.0;
    pace->last.firstPresented = 0.0;
}

/* The display says: present `id` went up at refresh number `refresh`, and
 * refresh number `syncRefresh` was at `syncTime` (DXGI_FRAME_STATISTICS).
 * Returns 1 when the time between frames should change (rsx_pace_interval). */
static inline int rsx_pace_seen(rsx_frame_pace* pace, uint32_t id, uint32_t refresh, uint32_t syncRefresh, double syncTime)
{
    const rsx_pace_present* present = &pace->presents[id % RSX_PACE_KEPT];
    if (id == pace->seenId || present->id != id || !(syncTime > 0.0))
    {
        return 0;
    }
    /* How long its frame's first picture waited (for a later one of the same
     * frame: would have, at the interval between them). */
    const double wentUp = syncTime - (double)(int32_t)(syncRefresh - refresh) * pace->refresh;
    const double wait = wentUp - (double)(present->due - present->firstDue) * pace->refresh - present->firstPresented;
    const uint32_t due = present->due - pace->seenDue;
    const uint32_t passed = refresh - pace->seenRefresh;
    const uint32_t frames = present->frame - pace->seenFrame;
    if (pace->seenId && due < RSX_PACE_KEPT && passed < RSX_PACE_KEPT * 2u)
    {
        pace->shown += due;
        if (passed > due)
        {
            pace->repeated += passed - due;
            /* It was there before the refresh it missed: being that early is
             * not enough here. Only the first picture of a frame can be late,
             * the others are presented right after it. */
            const double early = wait - pace->refresh;
            if (present->onPace && frames == 1u && passed == due + 1u && early > pace->tooLate &&
                early < 1.5 * pace->refresh)
            {
                pace->tooLate = early + 0.0005;
                pace->tooLateAt = syncTime;
            }
        }
    }
    pace->seenId = id;
    pace->seenFrame = present->frame;
    pace->seenDue = present->due;
    pace->seenRefresh = refresh;
    if (pace->tooLate > 0.0 && syncTime - pace->tooLateAt > RSX_PACE_FORGET)
    {
        pace->tooLate = 0.0;
    }
    pace->least = wait < pace->least ? wait : pace->least;
    if (!frames)
    {
        return 0;                          /* another picture of the same frame */
    }
    pace->slow += !present->onPace;
    if (++pace->looked < RSX_PACE_WINDOW)
    {
        return 0;
    }
    /* Half of what is off goes over the next window: the frames already on
     * their way cannot be changed any more. While the game cannot keep up
     * there is nothing to hold back. */
    const double off = pace->least - pace->tooLate - RSX_PACE_SPARE;
    double offset = 0.0;
    if (pace->slow * 4u < RSX_PACE_WINDOW && (off > RSX_PACE_CLOSE_ENOUGH || off < -RSX_PACE_CLOSE_ENOUGH))
    {
        offset = off * 0.5 / (double)RSX_PACE_WINDOW;
        offset = offset > 0.0006 ? 0.0006 : (offset < -0.0003 ? -0.0003 : offset);
    }
    pace->waited = pace->least;
    pace->looked = 0;
    pace->slow = 0;
    pace->least = 1.0;
    const int changed = offset != pace->offset;
    pace->offset = offset;
    return changed;
}

/* How far apart the game's frames should start now, in seconds. */
static inline double rsx_pace_interval(const rsx_frame_pace* pace)
{
    return pace->refresh * (double)(pace->hold * pace->pictures) + pace->offset;
}

/* ---------------------------------------------------------------------------
 * A display that follows the pictures
 * -----------------------------------------------------------------------*/

/* How long a picture has to stay at least, for `pictures` of them from each of
 * `frames` frames a second (0: as many as the display takes). Right at the
 * display's highest rate pictures would wait for it again, as without variable
 * refresh, and be older when they are seen: so each stays 1/3600 s longer than
 * a refresh. That is the limit NVIDIA's own low latency mode keeps with G-SYNC
 * (116 a second for 120 Hz, 138 for 144, 225 for 240). */
static inline double rsx_free_apart(double refreshSeconds, int32_t frames, uint32_t pictures)
{
    const double shortest = refreshSeconds + 1.0 / 3600.0;
    const double asked = frames > 0 ? 1.0 / (double)((uint32_t)frames * pictures) : 0.0;
    return asked > shortest ? asked : shortest;
}

#define RSX_FREE_KEPT 9u                   /* frames looked back on */

typedef struct rsx_free_pace
{
    double shortest;                       /* seconds a picture has to stay at the very least */
    double apart;                          /* ... and should (rsx_free_apart) */
    uint32_t pictures;                     /* pictures for each frame of the game: 1 or 2 */
    double ownAt;                          /* when the last frame's own picture went up */
    double readyAt;                        /* when that frame was there to be shown */
    double took[RSX_FREE_KEPT];            /* seconds between the last frames */
    uint32_t frames;
    double step;                           /* ... and what they are taken to be now */
} rsx_free_pace;

static inline void rsx_free_begin(rsx_free_pace* pace, double refreshSeconds, double apart, uint32_t pictures)
{
    memset(pace, 0, sizeof(*pace));
    pace->shortest = refreshSeconds + 0.00005;
    pace->apart = apart;
    pace->pictures = pictures;
    pace->step = (double)pictures * apart;
}

/* How far apart the game's frames should start: no closer than that. */
static inline double rsx_free_interval(const rsx_free_pace* pace)
{
    return (double)pace->pictures * pace->apart;
}

/* How far apart the frames are of late: the middle one of the last few, so that
 * a single long one does not slow down those after it. No less than the limiter
 * keeps them. */
static inline double rsx_free_step(const rsx_free_pace* pace)
{
    const double least = rsx_free_interval(pace);
    if (pace->frames < RSX_FREE_KEPT)
    {
        return least;
    }
    double sorted[RSX_FREE_KEPT];
    for (uint32_t index = 0; index < RSX_FREE_KEPT; index++)
    {
        uint32_t place = index;
        for (; place > 0 && sorted[place - 1u] > pace->took[index]; place--)
        {
            sorted[place] = sorted[place - 1u];
        }
        sorted[place] = pace->took[index];
    }
    const double middle = sorted[RSX_FREE_KEPT / 2u];
    return middle > least ? middle : least;
}

/* A frame is finished, at `ready`, and the one before it has been shown.
 * Returns when its own picture should go up, and in `madeAt` when the made one
 * before it, or 0 when there is no time for that: the next frame is finished
 * as well (`behind`). `made`: there is one.
 *
 * Frames are not finished quite evenly. Showing each as it comes would show
 * that, so they go up one step after the other. A late one moves all that
 * follow back, and from there they come a little faster than the game makes
 * them until nothing waits longer than it has to. */
static inline double rsx_free_next(rsx_free_pace* pace, double ready, int made, int behind, double* madeAt)
{
    pace->took[pace->frames++ % RSX_FREE_KEPT] = ready - pace->readyAt;
    pace->readyAt = ready;
    pace->step = rsx_free_step(pace);
    const double step = pace->step;
    double own = 0.0;
    *madeAt = 0.0;
    if (behind)
    {
        own = pace->ownAt + pace->shortest;
        own = own > ready ? own : ready;
    }
    else
    {
        const double earliest = made ? ready + 0.5 * step : ready;
        const double even = pace->ownAt + step;
        own = earliest;
        if (even > earliest)
        {
            double faster = (even - earliest) * 0.125;
            const double most = step - (double)pace->pictures * pace->shortest;
            faster = faster < most ? faster : most;
            own = even - faster;
            /* After a stretch of slow frames the step is still a long one. */
            if (pace->pictures == 1u && own > ready + pace->apart)
            {
                own = ready + pace->apart;
                own = own > pace->ownAt + pace->shortest ? own : pace->ownAt + pace->shortest;
            }
        }
        if (made)
        {
            *madeAt = own - 0.5 * step;
            if (*madeAt < pace->ownAt + pace->shortest)
            {
                *madeAt = pace->ownAt + pace->shortest;
            }
        }
    }
    pace->ownAt = own;
    return own;
}

#endif
