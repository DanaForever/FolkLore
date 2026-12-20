/*
 * engine_cheats.h -- cheats for the engine menu (engine_cheats.cpp): Ellen's
 * cloaks, the Karma of the Folks the player has, and the Cloak of Twilight
 * with the Midnight Sun's MC recovery.
 */
#pragma once

/* Ellen's cloaks after the Cloak of Sidhe, which she always has. */
constexpr int kCheatCloakCount = 6;

struct CheatStatus
{
    bool gameLoaded = false;        /* a game is being played: not the title screen */
    int folksHeld[2] = {};          /* Keats, Ellen */
    int karmaReleased[2] = {};
    int karmaTotal[2] = {};         /* of the Folks held */
    bool hasCloak[kCheatCloakCount] = {};
};

/* False for a release whose addresses are not known. */
bool engineCheatsAvailable();

const char* engineCheatsCloakName(int cloakIndex);

/* Menu side (any thread): ask for something; the game's main thread does it a
 * frame later. The status is as of the last engineCheatsRequestStatus(). */
void engineCheatsRequestStatus();
void engineCheatsRequestCloak(int cloakIndex);
void engineCheatsRequestReleaseKarma();
CheatStatus engineCheatsStatus();

/* Game side: from cellSysutilCheckCallback, on the game's main thread. Does
 * what was asked for, and keeps EngineSettings::twilightMcRecovery applied. */
void engineCheatsRunOnMainThread();
