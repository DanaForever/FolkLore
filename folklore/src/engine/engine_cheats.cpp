/*
 * engine_cheats.cpp -- cheats for the engine menu.
 *
 * What the game keeps (US 1.00; folklore/docs/STATUS.md 145). The whole
 * block is what a save holds, so whatever is changed here is saved with the
 * next save:
 *
 *   0x100D1A14                       start of the block
 *     + (character - 700) * 0x600    one record a character, 128 words for
 *       + 0x200 / 0x400              Keats and 128 for Ellen (func_0006BA4C):
 *         word 0x82                  Karma still locked, bits 1-5
 *         word 0x83                  Karma released, bits 1-5
 *         word 0x89                  how many of this Folk were absorbed
 *     + 0x75800 / 0x75D00            items of Keats / Ellen, one word each
 *                                    (func_00170B68)
 *
 * Keats is character 403 (and 404, 405 transformed), Ellen 450 (LMonP.bi5
 * has their names); Keats's data comes first everywhere.
 *
 * Cloaks are items 121 (Sidhe, always there) to 127 (the Midnight Sun). A
 * portal offers the change as soon as one of 122-127 is held
 * (func_00166488), and the list shows those that are: giving the item is all
 * the story does too.
 *
 * Karma is released by the game's own func_0008BF44, the one all its
 * conditions end in. It sets the bit, unlocks what waits for it and applies
 * the ability to the Folk's loaded data. On loading a save the game reloads
 * that data and applies the released bits again (func_0008C7A8), so nothing
 * is applied twice. It works for the character being played, so that is set
 * for the call, as the game does itself for its PSP exchange
 * (func_0026E218).
 *
 * MC recovery (STATUS.md 147): while no Folk is attacking, func_000F2630 gives
 * Ellen one MC back every 1/rate seconds. The rate is one byte of the record
 * her form has in LMonP.bi5: 20 for the Cloak of the Midnight Sun, 12 for all
 * others, and that byte is all there is to "Shortens MC recovery time". The
 * game reads it from the loaded file every frame, so the cheat writes the
 * Midnight Sun's rate into the Cloak of Twilight's record in memory. The game
 * reads the file again whenever it comes to the title screen, and on two
 * other ways of loading (func_00252CF8, func_00260FEC), so this is looked
 * after all the time; nothing of it is in a save.
 *
 * The menu is drawn on the present thread; the game's functions are called
 * from cellSysutilCheckCallback, when it is the game's main thread that calls
 * it (src/hle/folklore_hle.cpp).
 *
 * FOLKLORE_CHEATS_TEST=1: once a game is loaded, releases all Karma and gives
 * every cloak by itself, and logs the state before and after (for test runs
 * without a hand on the menu).
 */
#include "engine_cheats.h"
#include "engine_region.h"
#include "engine_settings.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#if FOLKLORE_GAME_VERSION == 100 && !defined(FOLKLORE_REGION_EU)
#define FOLKLORE_CHEATS_SUPPORTED 1
#else
#define FOLKLORE_CHEATS_SUPPORTED 0
#endif

extern "C"
{
    extern uint8_t* vm_base;
    uint64_t ppu_guest_call(uint32_t descriptor, uint64_t argument0, uint64_t argument1, uint64_t argument2,
                            uint64_t argument3, uint64_t argument4, uint64_t argument5, uint64_t argument6,
                            uint64_t argument7);
}

namespace
{
    constexpr uint32_t kStateBlock = 0x100D1A14u;
    constexpr uint32_t kEllensItems = kStateBlock + 0x75D00u;
    constexpr uint32_t kFirstRecord = 700u;
    constexpr uint32_t kRecordBytes = 0x600u;
    constexpr uint32_t kWordLocked = 0x82u;
    constexpr uint32_t kWordReleased = 0x83u;
    constexpr uint32_t kWordAbsorbed = 0x89u;

    constexpr uint32_t kMap = 0x102F9918u;                        /* 0 on the title screen */
    constexpr uint32_t kPlayedCharacter = 0x1014AC24u;
    constexpr uint32_t kPlayerCharacters[2] = {0x193u, 0x1C2u};   /* Keats, Ellen */
    constexpr uint32_t kKarmaObject = 0x101482CCu;

    /* Function descriptors. */
    constexpr uint32_t kReleaseKarma = 0x005501E0u;       /* func_0008BF44 */
    constexpr uint32_t kGetMonsterRecord = 0x00550228u;   /* func_0008D0CC, LMonP.bi5 */

    /* The range the game itself goes through (func_0008C7A8): the disc's
     * Folks are 800-909, the downloadable ones 910, 911 and 930-934. */
    constexpr uint32_t kFirstFolk = 800u;
    constexpr uint32_t kLastFolk = 999u;
    constexpr uint32_t kKarmaPerFolk = 5u;
    constexpr uint32_t kKarmaEntryBytes = 16u;
    constexpr uint32_t kKarmaEntryCondition = 3u;         /* 0: no such Karma */

    constexpr uint32_t kFirstCloakItem = 122u;
    const char* const kCloakNames[kCheatCloakCount] = {
        "Faery Cloak", "Battlefield Cloak", "Cloak of the Deep",
        "Cloak of Dawn", "Cloak of Twilight", "Cloak of the Midnight Sun",
    };

    /* LMonP.bi5 as the game has it loaded: its library 15 (func_0014FE3C). */
    constexpr uint32_t kMonsterFileState = 0x100331BCu;     /* bit 0: loaded */
    constexpr uint32_t kMonsterFileAddress = 0x100331C0u;
    constexpr uint32_t kMonsterFileEntries = 1000u;
    constexpr uint32_t kMonsterFileMaximumBytes = 0x100000u;        /* it has 0x3DDC0 */
    constexpr uint32_t kRecordNameOffset = 0x10u;
    constexpr uint32_t kRecordRecoveryRateOffset = 0x3A8u;  /* MC a second */
    constexpr uint32_t kTwilightForm = 485u;
    constexpr uint32_t kMidnightSunForm = 490u;

    std::mutex requestMutex;
    bool statusWanted = false;
    bool releaseWanted = false;
    bool cloakWanted[kCheatCloakCount] = {};
    CheatStatus latestStatus;

    uint32_t readGuest32(uint32_t guestAddress)
    {
        const uint8_t* bytes = vm_base + guestAddress;
        return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) | ((uint32_t)bytes[2] << 8) |
               (uint32_t)bytes[3];
    }

    void writeGuest32(uint32_t guestAddress, uint32_t value)
    {
        uint8_t* bytes = vm_base + guestAddress;
        bytes[0] = (uint8_t)(value >> 24);
        bytes[1] = (uint8_t)(value >> 16);
        bytes[2] = (uint8_t)(value >> 8);
        bytes[3] = (uint8_t)value;
    }

    uint32_t folkWord(uint32_t folk, uint32_t player, uint32_t word)
    {
        return kStateBlock + (folk - kFirstRecord) * kRecordBytes + ((player + 1u) * 128u + word - 128u) * 4u;
    }

    /* The five Karma entries of a Folk for one player; 0 when it has no data. */
    uint32_t karmaEntries(uint32_t folk, uint32_t player)
    {
        const uint32_t record = (uint32_t)ppu_guest_call(kGetMonsterRecord, folk, 0, 0, 0, 0, 0, 0, 0);
        if (!record)
        {
            return 0;
        }
        return record + readGuest32(record + 8u) + 4u + player * kKarmaPerFolk * kKarmaEntryBytes;
    }

    /* Where the loaded LMonP.bi5 has the MC recovery rate of one of Ellen's
     * forms, or 0. The game reads the file again into the same place without
     * taking the loaded mark back, so everything is checked on the way. */
    uint32_t recoveryRateAddress(uint32_t form, const char* formName)
    {
        if (!(readGuest32(kMonsterFileState) & 1u))
        {
            return 0;
        }
        const uint32_t file = readGuest32(kMonsterFileAddress);
        if (!file)
        {
            return 0;
        }
        const uint32_t fileBytes = readGuest32(file);
        const uint32_t recordTable = readGuest32(file + 8u);
        if (fileBytes > kMonsterFileMaximumBytes || readGuest32(file + 4u) != kMonsterFileEntries ||
            recordTable > fileBytes || fileBytes - recordTable < kMonsterFileEntries * 4u)
        {
            return 0;
        }
        const uint32_t record = readGuest32(file + recordTable + form * 4u);
        if (record > fileBytes || fileBytes - record <= kRecordRecoveryRateOffset ||
            std::strcmp((const char*)vm_base + file + record + kRecordNameOffset, formName) != 0)
        {
            return 0;
        }
        return file + record + kRecordRecoveryRateOffset;
    }

    /* Keeps the Cloak of Twilight's recovery rate as the setting wants it. */
    void applyTwilightMcRecovery()
    {
        static bool changedByUs = false;
        static uint8_t ownRate = 0;
        const bool wanted = engineSettings().twilightMcRecovery;
        if (!wanted && !changedByUs)
        {
            return;
        }
        const uint32_t twilightRate = recoveryRateAddress(kTwilightForm, "Ellen-hell");
        const uint32_t midnightSunRate = recoveryRateAddress(kMidnightSunForm, "Ellen-realmCenter");
        if (!twilightRate || !midnightSunRate)
        {
            return;
        }
        const uint8_t shorterRate = vm_base[midnightSunRate];
        const uint8_t currentRate = vm_base[twilightRate];
        if (wanted && currentRate != shorterRate)
        {
            ownRate = currentRate;
            vm_base[twilightRate] = shorterRate;
            changedByUs = true;
            std::fprintf(stderr, "[cheats] Cloak of Twilight: MC recovery %u -> %u a second\n", currentRate, shorterRate);
            std::fflush(stderr);
        }
        else if (!wanted)
        {
            /* If the game has read the file again since, its own rate is
             * there already. */
            if (currentRate == shorterRate)
            {
                vm_base[twilightRate] = ownRate;
                std::fprintf(stderr, "[cheats] Cloak of Twilight: MC recovery back to %u a second\n", ownRate);
                std::fflush(stderr);
            }
            changedByUs = false;
        }
    }

    void releaseKarma(uint32_t folk, uint32_t player, uint32_t entries)
    {
        for (uint32_t index = 1; index <= kKarmaPerFolk; index++)
        {
            const uint32_t entry = entries + (index - 1u) * kKarmaEntryBytes;
            const uint32_t bit = 1u << index;
            if (!vm_base[entry + kKarmaEntryCondition] || (readGuest32(folkWord(folk, player, kWordReleased)) & bit))
            {
                continue;
            }
            /* The last argument would show the game's notice for each one. */
            ppu_guest_call(kReleaseKarma, kKarmaObject, entry, index, folk, 0, 0, 0, 0);
            const uint32_t locked = folkWord(folk, player, kWordLocked);
            writeGuest32(locked, readGuest32(locked) & ~bit);
        }
    }

    /* The title screen has a game's data as well (with the downloadable
     * packs Keats holds a Folk there), but loading a save replaces it all. */
    bool gameIsPlayed()
    {
        return readGuest32(kMap) != 0;
    }

    void updateStatus(bool releaseAll)
    {
        CheatStatus status;
        const uint32_t playedBefore = readGuest32(kPlayedCharacter);
        for (uint32_t player = 0; player < 2; player++)
        {
            for (uint32_t folk = kFirstFolk; folk <= kLastFolk; folk++)
            {
                if ((int32_t)readGuest32(folkWord(folk, player, kWordAbsorbed)) <= 0)
                {
                    continue;
                }
                const uint32_t entries = karmaEntries(folk, player);
                if (!entries)
                {
                    continue;
                }
                status.folksHeld[player]++;
                const uint32_t releasedBefore = readGuest32(folkWord(folk, player, kWordReleased));
                if (releaseAll)
                {
                    writeGuest32(kPlayedCharacter, kPlayerCharacters[player]);
                    releaseKarma(folk, player, entries);
                    writeGuest32(kPlayedCharacter, playedBefore);
                }
                const uint32_t released = readGuest32(folkWord(folk, player, kWordReleased));
                if (released != releasedBefore)
                {
                    std::fprintf(stderr, "[cheats] %s's Folk %u: Karma released 0x%02X -> 0x%02X\n",
                                 player ? "Ellen" : "Keats", folk, releasedBefore, released);
                }
                for (uint32_t index = 1; index <= kKarmaPerFolk; index++)
                {
                    if (vm_base[entries + (index - 1u) * kKarmaEntryBytes + kKarmaEntryCondition])
                    {
                        status.karmaTotal[player]++;
                        status.karmaReleased[player] += (released >> index) & 1u;
                    }
                }
            }
        }
        status.gameLoaded = gameIsPlayed();
        for (int cloakIndex = 0; cloakIndex < kCheatCloakCount; cloakIndex++)
        {
            status.hasCloak[cloakIndex] =
                (int32_t)readGuest32(kEllensItems + (kFirstCloakItem + (uint32_t)cloakIndex) * 4u) > 0;
        }
        std::lock_guard<std::mutex> lock(requestMutex);
        latestStatus = status;
    }
}

bool engineCheatsAvailable()
{
    return FOLKLORE_CHEATS_SUPPORTED != 0;
}

const char* engineCheatsCloakName(int cloakIndex)
{
    return kCloakNames[cloakIndex];
}

void engineCheatsRequestStatus()
{
    std::lock_guard<std::mutex> lock(requestMutex);
    statusWanted = true;
}

void engineCheatsRequestCloak(int cloakIndex)
{
    std::lock_guard<std::mutex> lock(requestMutex);
    cloakWanted[cloakIndex] = true;
    statusWanted = true;
}

void engineCheatsRequestReleaseKarma()
{
    std::lock_guard<std::mutex> lock(requestMutex);
    releaseWanted = true;
    statusWanted = true;
}

CheatStatus engineCheatsStatus()
{
    std::lock_guard<std::mutex> lock(requestMutex);
    return latestStatus;
}

/* FOLKLORE_CHEATS_TEST (see the top). */
static void runTest()
{
    static const bool testWanted = std::getenv("FOLKLORE_CHEATS_TEST") != nullptr;
    static int testStep = 0;
    static int callCount = 0;
    if (!testWanted || testStep > 2 || ++callCount % 60)
    {
        return;
    }
    const CheatStatus status = engineCheatsStatus();
    if (status.gameLoaded)
    {
        std::fprintf(stderr, "[cheats] test step %d: Keats %d Folks %d/%d, Ellen %d Folks %d/%d, cloaks", testStep,
                     status.folksHeld[0], status.karmaReleased[0], status.karmaTotal[0], status.folksHeld[1],
                     status.karmaReleased[1], status.karmaTotal[1]);
        for (int cloakIndex = 0; cloakIndex < kCheatCloakCount; cloakIndex++)
        {
            std::fprintf(stderr, " %d", status.hasCloak[cloakIndex] ? 1 : 0);
        }
        std::fprintf(stderr, "\n");
        std::fflush(stderr);
        if (testStep == 0)
        {
            engineCheatsRequestReleaseKarma();
            for (int cloakIndex = 0; cloakIndex < kCheatCloakCount; cloakIndex++)
            {
                engineCheatsRequestCloak(cloakIndex);
            }
        }
        testStep++;
    }
    engineCheatsRequestStatus();
}

void engineCheatsRunOnMainThread()
{
    if (!engineCheatsAvailable() || !vm_base)
    {
        return;
    }
    runTest();
    applyTwilightMcRecovery();
    bool release = false;
    bool cloaks[kCheatCloakCount];
    {
        std::lock_guard<std::mutex> lock(requestMutex);
        if (!statusWanted)
        {
            return;
        }
        const bool played = gameIsPlayed();
        release = releaseWanted && played;
        for (int cloakIndex = 0; cloakIndex < kCheatCloakCount; cloakIndex++)
        {
            cloaks[cloakIndex] = cloakWanted[cloakIndex] && played;
            cloakWanted[cloakIndex] = false;
        }
        statusWanted = false;
        releaseWanted = false;
    }
    for (int cloakIndex = 0; cloakIndex < kCheatCloakCount; cloakIndex++)
    {
        const uint32_t item = kEllensItems + (kFirstCloakItem + (uint32_t)cloakIndex) * 4u;
        if (cloaks[cloakIndex] && (int32_t)readGuest32(item) <= 0)
        {
            writeGuest32(item, 1u);
            std::fprintf(stderr, "[cheats] gave Ellen the %s\n", kCloakNames[cloakIndex]);
        }
    }
    updateStatus(release);
    std::fflush(stderr);
}
