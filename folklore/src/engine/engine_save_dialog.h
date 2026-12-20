/*
 * engine_save_dialog.h -- the list of saves, shown in the game.
 *
 * A PS3 game does not show its saves itself: it hands them to the console,
 * and the console's own screen has the player choose one (or a new one), asks
 * before it loads or overwrites, and says how it went. This is that screen,
 * drawn by the port over the game and arranged like the console's
 * (engine_save_dialog.cpp). The runtime calls it for the game's "List Load"
 * and "List Save" (cellSaveData_set_host_list), unless a save slot was chosen
 * in the launcher (EngineSettings::saveList).
 *
 * Two threads take part: the game's own waits for the player's choice, and
 * meanwhile reads the saves' pictures; the present thread draws the screen
 * and reads the controller, through the calls below (engine_menu.cpp).
 */
#pragma once

#ifdef _WIN32

#include "imgui.h"

class OverlayPictures;

/* What is held down, on the controller or the keyboard. */
struct SaveDialogInput
{
    bool up = false;
    bool down = false;
    bool left = false;
    bool right = false;
    bool pageUp = false;        /* L1 */
    bool pageDown = false;      /* R1 */
    bool confirm = false;       /* Cross */
    bool back = false;          /* Circle */
    bool remove = false;        /* Triangle */
};

/* The screen's letters, at the sizes it is drawn with (virtual pixels of a
 * 1080 lines high screen, times the display's). */
struct SaveDialogFonts
{
    static constexpr float kHeadingSize = 36.0f;
    static constexpr float kBodySize = 27.0f;
    static constexpr float kNoteSize = 23.0f;
    ImFont* heading = nullptr;
    ImFont* body = nullptr;
    ImFont* note = nullptr;
};

/* Once a frame. `held` is needed while engineSaveDialogHoldsInput;
 * `listening`: it is for this screen (another menu is not open over it);
 * `inFront`: the game's window is the one in front. True when there is
 * something to draw. */
bool engineSaveDialogUpdate(const SaveDialogInput& held, bool listening, bool inFront, double seconds);

/* The screen is up, or the button that closed it is still held: the game
 * should not see the controller. */
bool engineSaveDialogHoldsInput();

/* The screen is up and says itself when a save is done. */
bool engineSaveDialogOpen();

/* Draws it behind ImGui's windows. After ImGui::NewFrame. */
void engineSaveDialogDraw(OverlayPictures& pictures, const SaveDialogFonts& fonts, float width, float height);

/* The overlay could not be set up: no list can be shown in this run. */
void engineSaveDialogCannotDraw();

#endif /* _WIN32 */
