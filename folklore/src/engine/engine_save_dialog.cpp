/*
 * engine_save_dialog.cpp -- see engine_save_dialog.h.
 *
 * The screen is laid out on 1920 x 1080, in the middle of a wider display,
 * and drawn with plain shapes, Windows' own letters and the pictures the game
 * keeps in each save (ICON0.PNG, and PIC1.PNG behind the list when loading,
 * where the game itself shows nothing but black).
 */
#include "engine_save_dialog.h"

#ifdef _WIN32

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

#include "cellSaveData.h"
#include "stb_image.h"

#include "engine_overlay_pictures.h"
#include "engine_save_slots.h"
#include "engine_settings.h"

namespace
{
    /* ---- What the two threads tell each other --------------------------- */

    struct Entry
    {
        int index = 0;                      /* in the runtime's list */
        bool isNew = false;
        int slot = -1;                      /* the save slot it is, or -1 */
        std::string directoryName;
        std::string heading;                /* who and where; a new one: the game's name for it */
        std::vector<std::string> details;   /* both chapters, the play time */
        std::string written;                /* when, and how large */
        std::string iconPath;
        std::string backgroundPath;
    };

    struct PictureRequest
    {
        int entry = 0;                      /* Entry::index */
        bool background = false;
        std::string path;
    };

    struct ReadPicture
    {
        int entry = 0;
        bool background = false;
        int width = 0;
        int height = 0;
        std::vector<uint8_t> pixels;        /* RGBA; empty when it could not be read */
    };

    struct Shared
    {
        std::mutex lock;
        std::condition_variable wake;       /* for the game's thread */
        bool busy = false;                  /* the game's thread is in here */
        bool canDraw = true;
        unsigned long long visits = 0;      /* the present thread's */

        /* From the game's thread. */
        bool opening = false;
        bool isSave = false;
        int focused = 0;
        std::vector<Entry> entries;
        std::vector<ReadPicture> pictures;
        bool deletionDone = false;
        std::string deletionProblem;
        bool finished = false;              /* saved or loaded, or not: */
        bool quiet = false;
        std::string problem;
        bool abandoned = false;             /* nothing was drawn: it did not wait */

        /* From the present thread. */
        bool answered = false;
        int answer = -1;
        std::vector<PictureRequest> wanted;
        int deletion = -1;                  /* Entry::index */
        bool dismissed = false;             /* the last message has been read */
    };

    /* Never destroyed: the game's thread may be waiting in it as the program
     * ends. */
    Shared& shared()
    {
        static Shared* const state = new Shared;
        return *state;
    }

    /* ---- The game's thread ------------------------------------------------ */

    /* How long the game's thread waits for the first frame to be drawn. */
    constexpr unsigned long long kFirstFrameMs = 10000;

    std::string toUtf8(const wchar_t* text)
    {
        char buffer[160] = {};
        WideCharToMultiByte(CP_UTF8, 0, text, -1, buffer, (int)sizeof(buffer) - 1, nullptr, nullptr);
        return buffer;
    }

    /* The screen has Latin letters only (addSaveDialogFonts). The narrow space
     * some languages put before AM and PM becomes an ordinary one. */
    bool hasLettersFor(wchar_t* text)
    {
        for (; *text; text++)
        {
            if (*text == 0x202F)
            {
                *text = L' ';
            }
            if (*text >= 0x0180 && !(*text >= 0x2010 && *text <= 0x2027))
            {
                return false;
            }
        }
        return true;
    }

    /* A date and a time the way Windows is set to write them, or in plain
     * numbers where that takes other letters. */
    std::string dateAndTime(const SYSTEMTIME& clock)
    {
        wchar_t date[80] = {};
        wchar_t time[80] = {};
        if (!GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &clock, nullptr, date, 80, nullptr) ||
            !GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &clock, nullptr, time, 80) ||
            !hasLettersFor(date) || !hasLettersFor(time))
        {
            GetDateFormatEx(LOCALE_NAME_INVARIANT, 0, &clock, L"yyyy-MM-dd", date, 80, nullptr);
            GetTimeFormatEx(LOCALE_NAME_INVARIANT, 0, &clock, L"HH:mm", time, 80);
        }
        return toUtf8(date) + "   " + toUtf8(time);
    }

    std::string localDateAndTime(long long unixSeconds)
    {
        ULARGE_INTEGER ticks;
        ticks.QuadPart = (ULONGLONG)(unixSeconds + 11644473600ll) * 10000000ull;
        FILETIME written;
        written.dwLowDateTime = ticks.LowPart;
        written.dwHighDateTime = ticks.HighPart;
        SYSTEMTIME universal;
        SYSTEMTIME clock;
        if (!FileTimeToSystemTime(&written, &universal) ||
            !SystemTimeToTzSpecificLocalTime(nullptr, &universal, &clock))
        {
            return std::string();
        }
        return dateAndTime(clock);
    }

    long long folderKilobytes(const std::string& folder)
    {
        WIN32_FIND_DATAA found;
        const HANDLE search = FindFirstFileA((folder + "\\*").c_str(), &found);
        if (search == INVALID_HANDLE_VALUE)
        {
            return 0;
        }
        long long bytes = 0;
        do
        {
            if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            {
                bytes += ((long long)found.nFileSizeHigh << 32) | (long long)found.nFileSizeLow;
            }
        } while (FindNextFileA(search, &found));
        FindClose(search);
        return (bytes + 1023) / 1024;
    }

    std::string withThousands(long long value)
    {
        std::string digits = std::to_string(value);
        for (int place = (int)digits.size() - 3; place > 0; place -= 3)
        {
            digits.insert((size_t)place, ",");
        }
        return digits;
    }

    std::vector<Entry> describe(const CellSaveDataHostList& list)
    {
        engineSaveSlotUseFolder(list.saveRoot);
        std::vector<Entry> entries;
        for (u32 index = 0; index < list.entryCount; index++)
        {
            const CellSaveDataHostEntry& given = list.entries[index];
            Entry entry;
            entry.index = (int)index;
            entry.isNew = given.isNew != 0;
            entry.directoryName = given.dirName;
            if (entry.isNew)
            {
                entry.heading = given.newTitle && given.newTitle[0] ? given.newTitle : "New data";
            }
            else
            {
                const SaveSlot save = engineSaveSlotReadDirectory(entry.directoryName);
                /* Only under the name that slot has: deleting goes by it. */
                entry.slot = save.number >= 0 && engineSaveSlotDirectoryName(save.number) == entry.directoryName
                                 ? save.number
                                 : -1;
                entry.heading = save.subtitle.empty() ? entry.directoryName : save.subtitle;
                entry.details = save.detailLines;
                if (!save.otherRelease.empty())
                {
                    entry.details.push_back("From the " + save.otherRelease + " release: it may not load");
                }
                if (save.savedAtSeconds)
                {
                    entry.written = localDateAndTime(save.savedAtSeconds) + "      ";
                }
                entry.written += withThousands(folderKilobytes(save.folder)) + " KB";
                entry.iconPath = save.iconPath;
                entry.backgroundPath = save.folder + "\\PIC1.PNG";
            }
            entries.push_back(entry);
        }
        return entries;
    }

    ReadPicture readPicture(const PictureRequest& request)
    {
        /* As large as the PS3 takes them, with some room. */
        constexpr int kLargestSide = 2048;
        constexpr std::streamsize kLargestFile = 16 * 1024 * 1024;
        ReadPicture picture;
        picture.entry = request.entry;
        picture.background = request.background;
        std::ifstream stream(request.path, std::ios::binary | std::ios::ate);
        if (!stream || stream.tellg() <= 0 || stream.tellg() > kLargestFile)
        {
            return picture;
        }
        std::vector<unsigned char> file((size_t)stream.tellg());
        stream.seekg(0);
        if (!stream.read((char*)file.data(), (std::streamsize)file.size()))
        {
            return picture;
        }
        int width = 0;
        int height = 0;
        int channels = 0;
        if (!stbi_info_from_memory(file.data(), (int)file.size(), &width, &height, &channels) || width <= 0 ||
            height <= 0 || width > kLargestSide || height > kLargestSide)
        {
            return picture;
        }
        stbi_uc* const pixels = stbi_load_from_memory(file.data(), (int)file.size(), &width, &height, &channels, 4);
        if (!pixels)
        {
            return picture;
        }
        picture.width = width;
        picture.height = height;
        picture.pixels.assign(pixels, pixels + (size_t)width * (size_t)height * 4u);
        stbi_image_free(pixels);
        return picture;
    }

    /* Without the screen: the save slot of the settings, as when the list is
     * turned off. */
    int chooseWithoutScreen(const CellSaveDataHostList& list)
    {
        const std::string wanted = engineSaveSlotDirectoryName(engineSettings().saveSlot);
        int newEntry = -1;
        for (u32 index = 0; index < list.entryCount; index++)
        {
            if (wanted == list.entries[index].dirName)
            {
                return (int)index;
            }
            if (list.entries[index].isNew)
            {
                newEntry = (int)index;
            }
        }
        return newEntry;
    }

    /* The runtime's list, on the game's thread: shows it and waits for the
     * player. CellSaveDataHostPick. */
    int pickSave(const CellSaveDataHostList* list)
    {
        std::vector<Entry> entries = describe(*list);
        std::vector<int> slots;
        for (const Entry& entry : entries)
        {
            slots.push_back(entry.slot);
        }
        Shared& common = shared();
        std::unique_lock<std::mutex> guard(common.lock);
        if (!common.canDraw)
        {
            const int chosen = chooseWithoutScreen(*list);
            std::fprintf(stderr, "[saves] the list cannot be shown: %s\n",
                         chosen >= 0 ? list->entries[chosen].dirName : "nothing chosen");
            return chosen;
        }
        if (common.busy)
        {
            std::fprintf(stderr, "[saves] a list is open already\n");
            return -1;
        }
        common.busy = true;
        common.opening = true;
        common.isSave = list->isSave != 0;
        common.focused = (int)list->focused;
        common.entries = std::move(entries);
        common.pictures.clear();
        common.deletionDone = false;
        common.finished = false;
        common.abandoned = false;
        common.answered = false;
        common.wanted.clear();
        common.deletion = -1;
        common.dismissed = false;
        std::fprintf(stderr, "[saves] the list to %s: %u entries\n", common.isSave ? "save" : "load",
                     list->entryCount);

        const unsigned long long openedAt = GetTickCount64();
        const unsigned long long visitsBefore = common.visits;
        while (!common.answered)
        {
            common.wake.wait_for(guard, std::chrono::milliseconds(200), [&common]()
                                 { return common.answered || common.deletion >= 0 || !common.wanted.empty(); });
            if (common.answered)
            {
                break;
            }
            if (!common.canDraw ||
                (common.visits == visitsBefore && GetTickCount64() - openedAt > kFirstFrameMs))
            {
                std::fprintf(stderr, "[saves] the list was not drawn: going back\n");
                common.abandoned = !common.opening;     /* nothing to close when it never came up */
                common.opening = false;
                common.busy = false;
                return -1;
            }
            if (common.deletion >= 0)
            {
                const int deletion = common.deletion;
                common.deletion = -1;
                guard.unlock();
                const int slot = deletion < (int)slots.size() ? slots[(size_t)deletion] : -1;
                std::string problem = "It is not one of this game's saves.";
                if (slot >= 0)
                {
                    problem = engineSaveSlotDelete(slot);
                    if (!engineSaveSlotRead(slot).exists)
                    {
                        problem.clear();
                    }
                }
                guard.lock();
                common.deletionDone = true;
                common.deletionProblem = problem;
                continue;
            }
            if (!common.wanted.empty())
            {
                const PictureRequest request = common.wanted.front();
                common.wanted.erase(common.wanted.begin());
                guard.unlock();
                ReadPicture picture = readPicture(request);
                guard.lock();
                common.pictures.push_back(std::move(picture));
            }
        }
        const int answer = common.answer;
        common.wanted.clear();
        if (answer < 0)
        {
            common.busy = false;
        }
        return answer;
    }

    std::string reasonFor(bool isSave, s32 result)
    {
        switch (result)
        {
        case CELL_SAVEDATA_ERROR_CBRESULT:
        case CELL_SAVEDATA_ERROR_BROKEN:
            return isSave ? "The game stopped it." : "The game did not take the data: it may be damaged.";
        case CELL_SAVEDATA_ERROR_ACCESS_ERROR:
            return isSave ? "A file could not be written." : "A file could not be read.";
        case CELL_SAVEDATA_ERROR_NOSPACE:
            return "There is not enough free space.";
        case CELL_SAVEDATA_ERROR_NODATA:
            return "There is nothing in it.";
        default:
        {
            char text[48];
            std::snprintf(text, sizeof(text), "Error 0x%08X.", (unsigned)result);
            return text;
        }
        }
    }

    /* The chosen save has been written or read, on the game's thread. A load
     * that went well goes on at once; anything else is said first.
     * CellSaveDataHostDone. */
    void saveDone(int isSave, s32 result, int quiet)
    {
        Shared& common = shared();
        std::unique_lock<std::mutex> guard(common.lock);
        if (!common.busy)
        {
            return;
        }
        common.finished = true;
        common.quiet = quiet != 0 || !isSave;
        common.problem = result == CELL_OK ? std::string() : reasonFor(isSave != 0, result);
        if (common.problem.empty() && common.quiet)
        {
            common.busy = false;
            return;
        }
        unsigned long long visitsBefore = common.visits;
        unsigned long long visitedAt = GetTickCount64();
        while (!common.dismissed && common.canDraw)
        {
            common.wake.wait_for(guard, std::chrono::milliseconds(200), [&common]() { return common.dismissed; });
            if (common.visits != visitsBefore)
            {
                visitsBefore = common.visits;
                visitedAt = GetTickCount64();
            }
            else if (GetTickCount64() - visitedAt > kFirstFrameMs)
            {
                break;      /* no frames any more: nobody can read it */
            }
        }
        common.busy = false;
    }

    /* ---- The screen, on the present thread -------------------------------- */

    enum class Stage
    {
        Closed,
        List,
        Question,
        Working,        /* loading, saving or deleting */
        Message,
        Closing
    };

    enum class Ask
    {
        Load,
        Overwrite,
        SaveNew,
        Delete
    };

    struct ShownPicture
    {
        bool wanted = false;        /* asked for */
        ImTextureID name = 0;
        float width = 0.0f;
        float height = 0.0f;
        float shown = 0.0f;         /* 0 to 1: it fades in */
    };

    struct Row
    {
        Entry entry;
        ShownPicture icon;
    };

    struct Background
    {
        ShownPicture picture;
        int entry = -1;
    };

    /* A direction that is held: once at first, then again and again. */
    struct Repeat
    {
        bool held = false;
        double next = 0.0;
        double since = 0.0;
    };

    struct Screen
    {
        Stage stage = Stage::Closed;
        bool isSave = false;
        std::vector<Row> rows;
        int focused = 0;
        double position = 0.0;          /* of the list, in rows: follows `focused` */
        double restingSince = 0.0;      /* when the focus last moved */
        double clock = 0.0;             /* seconds since it opened */
        double stageSince = 0.0;
        Ask ask = Ask::Load;
        bool yes = true;
        bool inFront = true;            /* the game's window */
        int chosen = 0;                 /* the row asked about */
        std::string message;
        std::string reason;
        bool trouble = false;
        SaveDialogInput before;
        Repeat upRepeat;
        Repeat downRepeat;
        Repeat pageUpRepeat;
        Repeat pageDownRepeat;
        bool waitForRelease = false;
        /* How much of each part is there, 0 to 1. */
        float all = 0.0f;
        float list = 0.0f;
        float question = 0.0f;
        float working = 0.0f;
        float messageShown = 0.0f;
        Background background;
        Background backgroundBefore;
        std::vector<ReadPicture> read;  /* to be made into textures */
        std::vector<ImTextureID> leftOver;
        OverlayPictures* pictures = nullptr;
    };

    Screen screen;

    constexpr double kWorkingSeconds = 0.6;     /* "Saving..." can be read */
    constexpr double kMessageSeconds = 1.4;     /* "Save completed." goes by itself */
    constexpr float kFadeSeconds = 0.18f;

    void enter(Stage stage)
    {
        screen.stage = stage;
        screen.stageSince = screen.clock;
    }

    /* Back to the list. A direction held on the way there does not move it. */
    void enterList()
    {
        screen.upRepeat = Repeat();
        screen.downRepeat = Repeat();
        screen.pageUpRepeat = Repeat();
        screen.pageDownRepeat = Repeat();
        screen.restingSince = screen.clock;
        enter(Stage::List);
    }

    void letGo(ShownPicture& picture)
    {
        if (picture.name)
        {
            screen.leftOver.push_back(picture.name);
        }
        picture = ShownPicture();
    }

    void letAllGo()
    {
        for (Row& row : screen.rows)
        {
            letGo(row.icon);
        }
        screen.rows.clear();
        screen.read.clear();
        letGo(screen.background.picture);
        letGo(screen.backgroundBefore.picture);
        screen.background = Background();
        screen.backgroundBefore = Background();
    }

    void moveTowards(float& value, bool there, double seconds)
    {
        const float step = (float)seconds / kFadeSeconds;
        value = there ? std::min(1.0f, value + step) : std::max(0.0f, value - step);
    }

    /* True when `held` counts as a press now: as it goes down, and then again
     * the longer it is held the faster. */
    bool repeats(Repeat& repeat, bool held, bool pressed, double now)
    {
        if (pressed)
        {
            repeat.held = true;
            repeat.since = now;
            repeat.next = now + 0.38;
            return true;
        }
        if (!held)
        {
            repeat.held = false;
        }
        if (!repeat.held || now < repeat.next)
        {
            return false;
        }
        repeat.next = now + (now - repeat.since > 1.6 ? 0.055 : 0.11);
        return true;
    }

    void moveFocus(int rows)
    {
        const int last = (int)screen.rows.size() - 1;
        const int focused = std::clamp(screen.focused + rows, 0, std::max(last, 0));
        if (focused != screen.focused)
        {
            screen.focused = focused;
            screen.restingSince = screen.clock;
        }
    }

    void answer(Shared& common, int index)
    {
        common.answered = true;
        common.answer = index;
        common.wake.notify_all();
    }

    void startQuestion(Ask ask)
    {
        screen.ask = ask;
        screen.yes = ask != Ask::Delete;
        screen.chosen = screen.focused;
        enter(Stage::Question);
    }

    void updateList(Shared& common, const SaveDialogInput& held, const SaveDialogInput& pressed)
    {
        if (repeats(screen.upRepeat, held.up, pressed.up, screen.clock))
        {
            moveFocus(-1);
        }
        if (repeats(screen.downRepeat, held.down, pressed.down, screen.clock))
        {
            moveFocus(1);
        }
        if (repeats(screen.pageUpRepeat, held.pageUp, pressed.pageUp, screen.clock))
        {
            moveFocus(-5);
        }
        if (repeats(screen.pageDownRepeat, held.pageDown, pressed.pageDown, screen.clock))
        {
            moveFocus(5);
        }
        if (pressed.back)
        {
            answer(common, -1);
            enter(Stage::Closing);
        }
        else if (screen.rows.empty())
        {
            return;
        }
        else if (pressed.confirm)
        {
            const Entry& entry = screen.rows[(size_t)screen.focused].entry;
            startQuestion(!screen.isSave ? Ask::Load : entry.isNew ? Ask::SaveNew : Ask::Overwrite);
        }
        else if (pressed.remove && screen.rows[(size_t)screen.focused].entry.slot >= 0)
        {
            startQuestion(Ask::Delete);
        }
    }

    void updateQuestion(Shared& common, const SaveDialogInput& pressed)
    {
        if (pressed.left || pressed.up)
        {
            screen.yes = true;
        }
        if (pressed.right || pressed.down)
        {
            screen.yes = false;
        }
        if (pressed.back || (pressed.confirm && !screen.yes))
        {
            enterList();
        }
        /* Yes not before the question can be read, and not with another window
         * in front: the controller reaches the game there too, and may be meant
         * for the other. */
        else if (pressed.confirm && screen.question >= 0.5f && screen.inFront)
        {
            const int index = screen.rows[(size_t)screen.chosen].entry.index;
            if (screen.ask == Ask::Delete)
            {
                common.deletion = index;
                common.wake.notify_all();
            }
            else
            {
                answer(common, index);
            }
            enter(Stage::Working);
        }
    }

    void showMessage(const std::string& message, const std::string& reason)
    {
        screen.message = message;
        screen.reason = reason;
        screen.trouble = !reason.empty();
        enter(Stage::Message);
    }

    void updateWorking(Shared& common)
    {
        if (screen.clock - screen.stageSince < kWorkingSeconds)
        {
            return;
        }
        if (screen.ask == Ask::Delete)
        {
            if (!common.deletionDone)
            {
                return;
            }
            common.deletionDone = false;
            if (!common.deletionProblem.empty())
            {
                showMessage("The saved data could not be deleted.", common.deletionProblem);
                return;
            }
            letGo(screen.rows[(size_t)screen.chosen].icon);
            screen.rows.erase(screen.rows.begin() + screen.chosen);
            screen.focused = std::clamp(screen.chosen, 0, std::max((int)screen.rows.size() - 1, 0));
            screen.position = screen.focused;
            enterList();
            return;
        }
        if (!common.finished)
        {
            return;
        }
        if (!common.problem.empty())
        {
            showMessage(screen.isSave ? "The data could not be saved." : "The data could not be loaded.",
                        common.problem);
        }
        else if (common.quiet)
        {
            enter(Stage::Closing);
        }
        else
        {
            showMessage("Save completed.", "");
        }
    }

    void updateMessage(Shared& common, const SaveDialogInput& pressed)
    {
        const bool read = pressed.confirm || pressed.back ||
                          (!screen.trouble && screen.clock - screen.stageSince > kMessageSeconds);
        if (!read)
        {
            return;
        }
        if (screen.ask == Ask::Delete)
        {
            enterList();
            return;
        }
        common.dismissed = true;
        common.wake.notify_all();
        enter(Stage::Closing);
    }

    void open(Shared& common)
    {
        letAllGo();
        const float stillThere = screen.all;
        OverlayPictures* const pictures = screen.pictures;
        std::vector<ImTextureID> leftOver = std::move(screen.leftOver);
        screen = Screen();
        screen.all = stillThere;
        screen.pictures = pictures;
        screen.leftOver = std::move(leftOver);
        screen.isSave = common.isSave;
        for (Entry& entry : common.entries)
        {
            Row row;
            row.entry = std::move(entry);
            screen.rows.push_back(std::move(row));
        }
        common.entries.clear();
        common.opening = false;
        screen.focused = std::clamp(common.focused, 0, std::max((int)screen.rows.size() - 1, 0));
        screen.position = screen.focused;
        enter(Stage::List);
    }

    /* Ask for the pictures around the focus, the nearest first, and for the
     * background of a save the focus rests on. */
    void askForPictures(Shared& common)
    {
        constexpr int kRowsAround = 6;
        bool asked = false;
        for (int distance = 0; distance <= kRowsAround; distance++)
        {
            for (int side = -1; side <= 1; side += 2)
            {
                const int number = screen.focused + side * distance;
                if (number < 0 || number >= (int)screen.rows.size())
                {
                    continue;
                }
                Row& row = screen.rows[(size_t)number];
                if (!row.icon.wanted && !row.entry.iconPath.empty())
                {
                    row.icon.wanted = true;
                    common.wanted.push_back({row.entry.index, false, row.entry.iconPath});
                    asked = true;
                }
            }
        }
        if (!screen.isSave && !screen.rows.empty() && screen.stage == Stage::List &&
            (screen.background.entry < 0 || screen.clock - screen.restingSince > 0.35))
        {
            const Entry& entry = screen.rows[(size_t)screen.focused].entry;
            if (entry.index != screen.background.entry && !entry.backgroundPath.empty())
            {
                if (screen.background.picture.name)     /* else the one before it is still to be seen */
                {
                    letGo(screen.backgroundBefore.picture);
                    screen.backgroundBefore = screen.background;
                }
                screen.background = Background();
                screen.background.entry = entry.index;
                screen.background.picture.wanted = true;
                common.wanted.push_back({entry.index, true, entry.backgroundPath});
                asked = true;
            }
        }
        if (asked)
        {
            common.wake.notify_all();
        }
    }

    /* Rows far from the focus give their pictures up again. */
    void letFarPicturesGo()
    {
        constexpr int kRowsKept = 12;
        for (int number = 0; number < (int)screen.rows.size(); number++)
        {
            if (screen.rows[(size_t)number].icon.name && std::abs(number - screen.focused) > kRowsKept)
            {
                letGo(screen.rows[(size_t)number].icon);
            }
        }
    }

    /* ---- Drawing ---------------------------------------------------------- */

    struct Rgb
    {
        float red;
        float green;
        float blue;
    };

    constexpr Rgb kWhite = {1.0f, 1.0f, 1.0f};
    constexpr Rgb kBlack = {0.0f, 0.0f, 0.0f};
    constexpr Rgb kSoft = {0.86f, 0.87f, 0.90f};
    constexpr Rgb kDim = {0.66f, 0.68f, 0.73f};

    enum class Align
    {
        Left,
        Centre,
        Right
    };

    /* The display, as 1920 x 1080 in its middle. */
    struct Painter
    {
        ImDrawList* list = nullptr;
        const SaveDialogFonts* fonts = nullptr;
        float width = 0.0f;         /* the display's, in its own pixels */
        float height = 0.0f;
        float scale = 1.0f;
        float left = 0.0f;
        float top = 0.0f;
        float part = 1.0f;          /* how much of what is drawn now is there */

        ImVec2 at(float x, float y) const
        {
            return ImVec2(left + x * scale, top + y * scale);
        }

        ImU32 colour(const Rgb& rgb, float alpha) const
        {
            return ImGui::ColorConvertFloat4ToU32(
                ImVec4(rgb.red, rgb.green, rgb.blue, std::clamp(alpha * part, 0.0f, 1.0f)));
        }

        float textWidth(ImFont* font, float size, const std::string& text) const
        {
            return font->CalcTextSizeA(size * scale, FLT_MAX, 0.0f, text.c_str()).x / scale;
        }

        /* One line; `y` is its middle. Narrower letters when it is wider than
         * `widest`. */
        void text(ImFont* font, float size, float x, float y, const Rgb& rgb, float alpha, const std::string& line,
                  Align align = Align::Left, float widest = 0.0f) const
        {
            if (line.empty() || alpha * part <= 0.0f)
            {
                return;
            }
            float lineWidth = textWidth(font, size, line);
            if (widest > 0.0f && lineWidth > widest)
            {
                size *= widest / lineWidth;
                lineWidth = widest;
            }
            if (align == Align::Centre)
            {
                x -= lineWidth * 0.5f;
            }
            else if (align == Align::Right)
            {
                x -= lineWidth;
            }
            const ImVec2 corner = at(x, y - size * 0.5f);
            const float shadow = std::max(1.0f, 1.5f * scale);
            list->AddText(font, size * scale, ImVec2(corner.x + shadow, corner.y + shadow), colour(kBlack, alpha * 0.6f),
                          line.c_str());
            list->AddText(font, size * scale, corner, colour(rgb, alpha), line.c_str());
        }

        /* Across the whole display, fading out towards both sides. */
        void line(float y, float alpha) const
        {
            const float middle = width * 0.5f;
            const float reach = std::min(width * 0.5f, 960.0f * scale);
            const float thickness = std::max(1.0f, 1.5f * scale);
            const float from = std::round(top + y * scale);
            const ImU32 full = colour(kWhite, alpha);
            const ImU32 gone = colour(kWhite, 0.0f);
            list->AddRectFilledMultiColor(ImVec2(middle - reach, from), ImVec2(middle, from + thickness), gone, full,
                                          full, gone);
            list->AddRectFilledMultiColor(ImVec2(middle, from), ImVec2(middle + reach, from + thickness), full, gone,
                                          gone, full);
        }

        /* Light around a box. */
        void glow(const ImVec2& from, const ImVec2& to, float rounding, float reach, float alpha) const
        {
            const float step = std::max(1.0f, 1.5f * scale);
            const int steps = std::max(1, (int)(reach * scale / step));
            for (int index = 0; index < steps; index++)
            {
                const float out = ((float)index + 0.5f) * step;
                const float left_ = 1.0f - ((float)index + 0.5f) / (float)steps;
                list->AddRect(ImVec2(from.x - out, from.y - out), ImVec2(to.x + out, to.y + out),
                              colour(kWhite, alpha * left_ * left_), rounding * scale + out, 0, step + 0.5f);
            }
        }
    };

    enum class Symbol
    {
        Cross,
        Circle,
        Triangle
    };

    void drawSymbol(const Painter& painter, Symbol symbol, float x, float y, float alpha)
    {
        constexpr float kRadius = 15.0f;
        const ImVec2 middle = painter.at(x, y);
        const float scale = painter.scale;
        const float thickness = 2.4f * scale;
        painter.list->AddCircleFilled(middle, kRadius * scale, painter.colour({0.10f, 0.11f, 0.14f}, 0.85f * alpha), 40);
        painter.list->AddCircle(middle, kRadius * scale, painter.colour(kWhite, 0.45f * alpha), 40,
                                std::max(1.0f, 1.2f * scale));
        if (symbol == Symbol::Cross)
        {
            const float arm = 5.6f * scale;
            const ImU32 blue = painter.colour({0.56f, 0.74f, 0.95f}, alpha);
            painter.list->AddLine(ImVec2(middle.x - arm, middle.y - arm), ImVec2(middle.x + arm, middle.y + arm), blue,
                                  thickness);
            painter.list->AddLine(ImVec2(middle.x + arm, middle.y - arm), ImVec2(middle.x - arm, middle.y + arm), blue,
                                  thickness);
        }
        else if (symbol == Symbol::Circle)
        {
            painter.list->AddCircle(middle, 6.6f * scale, painter.colour({0.97f, 0.47f, 0.46f}, alpha), 32, thickness);
        }
        else
        {
            const float size = 7.6f * scale;
            painter.list->AddTriangle(ImVec2(middle.x, middle.y - size),
                                      ImVec2(middle.x + size * 0.92f, middle.y + size * 0.58f),
                                      ImVec2(middle.x - size * 0.92f, middle.y + size * 0.58f),
                                      painter.colour({0.40f, 0.86f, 0.70f}, alpha), thickness);
        }
    }

    struct Prompt
    {
        Symbol symbol;
        const char* text;
    };

    /* What the buttons do, below the lower line. */
    void drawPrompts(const Painter& painter, const std::vector<Prompt>& prompts, float alpha)
    {
        constexpr float kSymbolWidth = 46.0f;
        constexpr float kGap = 64.0f;
        ImFont* const font = painter.fonts->note;
        float whole = -kGap;
        for (const Prompt& prompt : prompts)
        {
            whole += kSymbolWidth + painter.textWidth(font, SaveDialogFonts::kNoteSize, prompt.text) + kGap;
        }
        float x = 960.0f - whole * 0.5f;
        for (const Prompt& prompt : prompts)
        {
            drawSymbol(painter, prompt.symbol, x + 15.0f, 992.0f, alpha);
            painter.text(font, SaveDialogFonts::kNoteSize, x + kSymbolWidth, 992.0f, kSoft, alpha, prompt.text);
            x += kSymbolWidth + painter.textWidth(font, SaveDialogFonts::kNoteSize, prompt.text) + kGap;
        }
    }

    /* A card with an arrow: out of it to load, into it to save. */
    void drawHeaderPicture(const Painter& painter, float x, float y, bool isSave)
    {
        const float scale = painter.scale;
        const float thickness = 2.2f * scale;
        const ImU32 white = painter.colour(kWhite, 0.95f);
        const ImVec2 outline[] = {painter.at(x - 15.0f, y - 19.0f), painter.at(x + 7.0f, y - 19.0f),
                                  painter.at(x + 15.0f, y - 11.0f), painter.at(x + 15.0f, y + 19.0f),
                                  painter.at(x - 15.0f, y + 19.0f)};
        painter.list->AddConvexPolyFilled(outline, 5, painter.colour(kWhite, 0.14f));
        painter.list->AddPolyline(outline, 5, white, ImDrawFlags_Closed, thickness);
        const float tip = isSave ? y + 11.0f : y - 9.0f;
        const float tail = isSave ? y - 9.0f : y + 11.0f;
        const float back = isSave ? -7.0f : 7.0f;
        painter.list->AddLine(painter.at(x, tail), painter.at(x, tip), white, thickness);
        painter.list->AddLine(painter.at(x - 6.5f, tip + back), painter.at(x, tip), white, thickness);
        painter.list->AddLine(painter.at(x + 6.5f, tip + back), painter.at(x, tip), white, thickness);
    }

    float smooth(float value)
    {
        const float t = std::clamp(value, 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }

    float blend(float from, float to, float amount)
    {
        return from + (to - from) * amount;
    }

    /* A save's picture in a box, or what stands for it: a plus for a new one,
     * an empty box while it is read or when there is none. */
    void drawIcon(const Painter& painter, const Row& row, const ImVec2& from, const ImVec2& to, float alpha)
    {
        const float rounding = 5.0f * painter.scale;
        const float shown = row.icon.name ? row.icon.shown : 0.0f;
        if (shown < 1.0f)
        {
            painter.list->AddRectFilled(from, to, painter.colour({0.13f, 0.14f, 0.19f}, 0.80f * alpha), rounding);
            painter.list->AddRect(from, to, painter.colour(kWhite, 0.30f * alpha), rounding, 0,
                                  std::max(1.0f, 1.2f * painter.scale));
        }
        if (row.entry.isNew)
        {
            const ImVec2 middle((from.x + to.x) * 0.5f, (from.y + to.y) * 0.5f);
            const float arm = (to.y - from.y) * 0.17f;
            const float thickness = std::max(2.0f, (to.y - from.y) * 0.035f);
            painter.list->AddLine(ImVec2(middle.x - arm, middle.y), ImVec2(middle.x + arm, middle.y),
                                  painter.colour(kWhite, 0.85f * alpha), thickness);
            painter.list->AddLine(ImVec2(middle.x, middle.y - arm), ImVec2(middle.x, middle.y + arm),
                                  painter.colour(kWhite, 0.85f * alpha), thickness);
        }
        else if (shown > 0.0f)
        {
            painter.list->AddImageRounded(row.icon.name, from, to, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                                          painter.colour(kWhite, shown * alpha), rounding);
        }
    }

    constexpr float kUpperLine = 132.0f;
    constexpr float kLowerLine = 944.0f;
    constexpr float kFocusY = 498.0f;
    constexpr float kIconX = 462.0f;        /* the pictures' middle */
    constexpr float kIconWidth = 352.0f;
    constexpr float kSmallIconWidth = 208.0f;
    constexpr float kIconShape = 176.0f / 320.0f;
    constexpr float kFirstStep = 196.0f;    /* from the focused row to the next */
    constexpr float kStep = 136.0f;         /* from there on */

    void drawRow(const Painter& painter, const Row& row, float distance)
    {
        const float nearness = smooth(1.0f - std::fabs(distance));
        const float away = std::fabs(distance);
        const float offset = std::min(away, 1.0f) * kFirstStep + std::max(away - 1.0f, 0.0f) * kStep;
        const float y = kFocusY + (distance < 0.0f ? -offset : offset);
        const float edge = std::min(y - kUpperLine, kLowerLine - y);
        const float there = smooth((edge - 18.0f) / 66.0f) * blend(0.62f, 1.0f, nearness);
        if (there <= 0.0f)
        {
            return;
        }
        const float width = blend(kSmallIconWidth, kIconWidth, nearness);
        const float height = width * kIconShape;
        const ImVec2 from = painter.at(kIconX - width * 0.5f, y - height * 0.5f);
        const ImVec2 to = painter.at(kIconX + width * 0.5f, y + height * 0.5f);
        if (nearness > 0.0f)
        {
            const float pulse = 0.5f + 0.5f * (float)std::cos(screen.clock * 2.6);
            painter.glow(from, to, 5.0f, 26.0f, nearness * there * (0.10f + 0.12f * pulse));
        }
        drawIcon(painter, row, from, to, there);
        if (nearness > 0.0f)
        {
            painter.list->AddRect(from, to, painter.colour(kWhite, 0.90f * nearness * there), 5.0f * painter.scale, 0,
                                  2.0f * painter.scale);
        }

        const SaveDialogFonts& fonts = *painter.fonts;
        const float x = kIconX + width * 0.5f + blend(34.0f, 46.0f, nearness);
        const float widest = 1800.0f - x;
        const float brief = smooth(1.0f - 2.0f * nearness) * there;
        if (brief > 0.0f)
        {
            const float half = row.entry.written.empty() ? 0.0f : 18.0f;
            painter.text(fonts.body, SaveDialogFonts::kBodySize, x, y - half, kWhite, brief, row.entry.heading,
                         Align::Left, widest);
            painter.text(fonts.note, SaveDialogFonts::kNoteSize, x, y + 18.0f, kDim, brief, row.entry.written,
                         Align::Left, widest);
        }
        const float full = smooth(2.0f * nearness - 1.0f) * there;
        if (full > 0.0f)
        {
            constexpr float kHeadingLine = 52.0f;
            constexpr float kDetailLine = 36.0f;
            const float lines = (float)row.entry.details.size();
            const float block = kHeadingLine + lines * kDetailLine + (row.entry.written.empty() ? 0.0f : kDetailLine);
            float lineY = y - block * 0.5f + kHeadingLine * 0.5f;
            painter.text(fonts.heading, SaveDialogFonts::kHeadingSize, x, lineY, kWhite, full, row.entry.heading,
                         Align::Left, widest);
            lineY += (kHeadingLine + kDetailLine) * 0.5f;
            for (const std::string& detail : row.entry.details)
            {
                painter.text(fonts.body, SaveDialogFonts::kBodySize, x, lineY, kSoft, full, detail, Align::Left,
                             widest);
                lineY += kDetailLine;
            }
            painter.text(fonts.note, SaveDialogFonts::kNoteSize, x, lineY, kDim, full, row.entry.written,
                         Align::Left, widest);
        }
    }

    void drawList(const Painter& painter)
    {
        if (screen.rows.empty())
        {
            painter.text(painter.fonts->heading, 34.0f, 960.0f, (kUpperLine + kLowerLine) * 0.5f, kWhite, 1.0f,
                         "There is no saved data.", Align::Centre);
            return;
        }
        painter.list->PushClipRect(ImVec2(0.0f, painter.at(0.0f, kUpperLine + 2.0f).y),
                                   ImVec2(painter.width, painter.at(0.0f, kLowerLine).y), true);
        for (size_t number = 0; number < screen.rows.size(); number++)
        {
            const float distance = (float)((double)number - screen.position);
            if (std::fabs(distance) < 5.0f)
            {
                drawRow(painter, screen.rows[number], distance);
            }
        }
        painter.list->PopClipRect();

        /* More above, more below; not while the list moves past. */
        const float resting = std::max(0.0f, 1.0f - 5.0f * (float)std::fabs((double)screen.focused - screen.position));
        const float blink = (0.55f + 0.35f * (float)std::cos(screen.clock * 4.0)) * resting;
        const float half = kIconWidth * kIconShape * 0.5f;
        if (screen.focused > 0)
        {
            const float y = kFocusY - half - 20.0f;
            painter.list->AddTriangleFilled(painter.at(kIconX, y - 6.0f), painter.at(kIconX + 11.0f, y + 5.0f),
                                            painter.at(kIconX - 11.0f, y + 5.0f), painter.colour(kWhite, blink));
        }
        if (screen.focused + 1 < (int)screen.rows.size())
        {
            const float y = kFocusY + half + 20.0f;
            painter.list->AddTriangleFilled(painter.at(kIconX, y + 6.0f), painter.at(kIconX - 11.0f, y - 5.0f),
                                            painter.at(kIconX + 11.0f, y - 5.0f), painter.colour(kWhite, blink));
        }
    }

    void drawQuestion(const Painter& painter)
    {
        const char* text = "Do you want to load this saved data?";
        const char* note = "";
        if (screen.ask == Ask::Overwrite)
        {
            text = "Do you want to overwrite this saved data?";
        }
        else if (screen.ask == Ask::SaveNew)
        {
            text = "Do you want to save the data?";
        }
        else if (screen.ask == Ask::Delete)
        {
            text = "Do you want to delete this saved data?";
            note = "It is moved to the folder deleted_saves.";
        }
        if (!screen.inFront)
        {
            note = "Another window is in front. Click the game first.";
        }
        const SaveDialogFonts& fonts = *painter.fonts;
        if (screen.chosen < (int)screen.rows.size())
        {
            const Row& row = screen.rows[(size_t)screen.chosen];
            constexpr float kWidth = 320.0f;
            const ImVec2 from = painter.at(960.0f - kWidth * 0.5f, 350.0f - kWidth * kIconShape * 0.5f);
            const ImVec2 to = painter.at(960.0f + kWidth * 0.5f, 350.0f + kWidth * kIconShape * 0.5f);
            drawIcon(painter, row, from, to, 1.0f);
            painter.text(fonts.body, SaveDialogFonts::kBodySize, 960.0f, 472.0f, kSoft, 1.0f, row.entry.heading,
                         Align::Centre, 1500.0f);
            painter.text(fonts.note, SaveDialogFonts::kNoteSize, 960.0f, 506.0f, kDim, 1.0f, row.entry.written,
                         Align::Centre, 1500.0f);
        }
        painter.text(fonts.heading, SaveDialogFonts::kHeadingSize, 960.0f, 600.0f, kWhite, 1.0f, text, Align::Centre,
                     1700.0f);
        painter.text(fonts.note, SaveDialogFonts::kNoteSize, 960.0f, 644.0f, kDim, 1.0f, note, Align::Centre);
        const float pulse = 0.5f + 0.5f * (float)std::cos(screen.clock * 2.6);
        for (int choice = 0; choice < 2; choice++)
        {
            const bool focused = screen.yes == (choice == 0);
            const float x = choice == 0 ? 840.0f : 1080.0f;
            constexpr float kY = 722.0f;
            if (focused)
            {
                const ImVec2 from = painter.at(x - 82.0f, kY - 29.0f);
                const ImVec2 to = painter.at(x + 82.0f, kY + 29.0f);
                painter.glow(from, to, 8.0f, 16.0f, 0.08f + 0.08f * pulse);
                painter.list->AddRectFilled(from, to, painter.colour(kWhite, 0.10f + 0.07f * pulse),
                                            8.0f * painter.scale);
                painter.list->AddRect(from, to, painter.colour(kWhite, 0.75f), 8.0f * painter.scale, 0,
                                      std::max(1.0f, 1.5f * painter.scale));
            }
            painter.text(fonts.body, 30.0f, x, kY, focused ? kWhite : kDim, 1.0f, choice == 0 ? "Yes" : "No",
                         Align::Centre);
        }
    }

    void drawWorking(const Painter& painter)
    {
        const SaveDialogFonts& fonts = *painter.fonts;
        const char* text = screen.ask == Ask::Delete ? "Deleting..." : screen.isSave ? "Saving..." : "Loading...";
        const ImVec2 middle = painter.at(960.0f, 476.0f);
        constexpr int kDots = 12;
        const double turn = screen.clock * 1.15;
        for (int dot = 0; dot < kDots; dot++)
        {
            const float angle = (float)dot / (float)kDots * 6.2831853f;
            const double behind = turn - (double)dot / (double)kDots;
            const float age = (float)(behind - std::floor(behind));
            const float radius = 34.0f * painter.scale;
            painter.list->AddCircleFilled(
                ImVec2(middle.x + std::sin(angle) * radius, middle.y - std::cos(angle) * radius), 4.6f * painter.scale,
                painter.colour(kWhite, 0.95f - 0.80f * age), 20);
        }
        painter.text(fonts.heading, SaveDialogFonts::kHeadingSize, 960.0f, 578.0f, kWhite, 1.0f, text, Align::Centre);
        if (screen.isSave && screen.ask != Ask::Delete)
        {
            painter.text(fonts.note, SaveDialogFonts::kNoteSize, 960.0f, 626.0f, kDim, 1.0f, "Do not close the game.",
                         Align::Centre);
        }
    }

    void drawMessage(const Painter& painter)
    {
        const SaveDialogFonts& fonts = *painter.fonts;
        const float y = screen.reason.empty() ? 534.0f : 508.0f;
        painter.text(fonts.heading, SaveDialogFonts::kHeadingSize, 960.0f, y, kWhite, 1.0f, screen.message, Align::Centre,
                     1700.0f);
        painter.text(fonts.body, 25.0f, 960.0f, y + 54.0f, kSoft, 1.0f, screen.reason, Align::Centre, 1700.0f);
    }

    /* The picture over the whole display, as large as it takes. */
    void drawBackground(const Painter& painter, const ShownPicture& picture)
    {
        if (!picture.name || picture.shown <= 0.0f)
        {
            return;
        }
        const float wider = (painter.width / painter.height) / (picture.width / picture.height);
        const float cropX = wider < 1.0f ? (1.0f - wider) * 0.5f : 0.0f;
        const float cropY = wider > 1.0f ? (1.0f - 1.0f / wider) * 0.5f : 0.0f;
        constexpr Rgb kShade = {0.46f, 0.46f, 0.46f};
        painter.list->AddImage(picture.name, ImVec2(0.0f, 0.0f), ImVec2(painter.width, painter.height),
                               ImVec2(cropX, cropY), ImVec2(1.0f - cropX, 1.0f - cropY),
                               painter.colour(kShade, smooth(picture.shown)));
    }

    std::string clockText()
    {
        SYSTEMTIME clock;
        GetLocalTime(&clock);
        return dateAndTime(clock);
    }

    const struct Registrar
    {
        Registrar()
        {
            cellSaveData_set_host_list(&pickSave, &saveDone);
        }
    } registrar;
}

bool engineSaveDialogUpdate(const SaveDialogInput& held, bool listening, bool inFront, double seconds)
{
    Shared& common = shared();
    std::lock_guard<std::mutex> guard(common.lock);
    common.visits++;
    const bool justOpened = common.opening;
    if (justOpened)
    {
        open(common);
    }
    SaveDialogInput pressed;
    if (listening && !justOpened)
    {
        pressed.up = held.up && !screen.before.up;
        pressed.down = held.down && !screen.before.down;
        pressed.left = held.left && !screen.before.left;
        pressed.right = held.right && !screen.before.right;
        pressed.pageUp = held.pageUp && !screen.before.pageUp;
        pressed.pageDown = held.pageDown && !screen.before.pageDown;
        pressed.confirm = held.confirm && !screen.before.confirm;
        pressed.back = held.back && !screen.before.back;
        pressed.remove = held.remove && !screen.before.remove;
    }
    screen.before = held;
    if (justOpened)
    {
        /* Whatever may be held was pressed before, and counts from when it is
         * pressed again. */
        screen.before = {true, true, true, true, true, true, true, true, true};
    }
    if (screen.stage == Stage::Closed)
    {
        screen.waitForRelease = screen.waitForRelease && (held.confirm || held.back || held.remove);
        return false;
    }

    const double step = std::clamp(seconds, 0.0, 0.1);
    screen.clock += step;
    screen.inFront = inFront;
    if (common.abandoned)
    {
        common.abandoned = false;
        enter(Stage::Closing);
    }
    switch (screen.stage)
    {
    case Stage::List:
        updateList(common, listening ? held : SaveDialogInput(), pressed);
        break;
    case Stage::Question:
        updateQuestion(common, pressed);
        break;
    case Stage::Working:
        updateWorking(common);
        break;
    case Stage::Message:
        updateMessage(common, pressed);
        break;
    default:
        break;
    }

    if (screen.stage != Stage::Closing)
    {
        askForPictures(common);
        letFarPicturesGo();
    }
    for (ReadPicture& picture : common.pictures)
    {
        screen.read.push_back(std::move(picture));
    }
    common.pictures.clear();

    screen.position += ((double)screen.focused - screen.position) * (1.0 - std::exp(-step * 15.0));
    if (std::fabs((double)screen.focused - screen.position) < 0.002)
    {
        screen.position = screen.focused;
    }
    moveTowards(screen.all, screen.stage != Stage::Closing, step);
    const Stage stage = screen.stage;
    if (stage != Stage::Closing)        /* what is there fades out with the rest */
    {
        /* One part leaves before the next one comes. */
        const struct
        {
            float& shown;
            Stage stage;
        } parts[] = {{screen.list, Stage::List},
                     {screen.question, Stage::Question},
                     {screen.working, Stage::Working},
                     {screen.messageShown, Stage::Message}};
        float others = 0.0f;
        for (const auto& part : parts)
        {
            if (part.stage != stage)
            {
                moveTowards(part.shown, false, step);
                others = std::max(others, part.shown);
            }
        }
        for (const auto& part : parts)
        {
            if (part.stage == stage && others < 0.3f)
            {
                moveTowards(part.shown, true, step);
            }
        }
    }
    for (Row& row : screen.rows)
    {
        if (row.icon.name)
        {
            moveTowards(row.icon.shown, true, step);
        }
    }
    if (screen.background.picture.name)
    {
        moveTowards(screen.background.picture.shown, true, step * 0.5);
    }
    if (screen.stage == Stage::Closing && screen.all <= 0.0f)
    {
        letAllGo();
        screen.waitForRelease = true;
        screen.stage = Stage::Closed;
        if (screen.pictures)
        {
            for (const ImTextureID picture : screen.leftOver)
            {
                screen.pictures->release(picture);
            }
        }
        screen.leftOver.clear();
        return false;
    }
    return true;
}

bool engineSaveDialogHoldsInput()
{
    return screen.stage != Stage::Closed || screen.waitForRelease;
}

bool engineSaveDialogOpen()
{
    return screen.stage != Stage::Closed;
}

void engineSaveDialogDraw(OverlayPictures& pictures, const SaveDialogFonts& fonts, float width, float height)
{
    screen.pictures = &pictures;
    for (const ImTextureID picture : screen.leftOver)
    {
        pictures.release(picture);
    }
    screen.leftOver.clear();
    for (const ReadPicture& read : screen.read)
    {
        ShownPicture* place = nullptr;
        if (read.background)
        {
            place = read.entry == screen.background.entry ? &screen.background.picture : nullptr;
        }
        else
        {
            for (Row& row : screen.rows)
            {
                if (row.entry.index == read.entry)
                {
                    place = &row.icon;
                }
            }
        }
        if (!place || read.pixels.empty())
        {
            continue;
        }
        if (place->name)
        {
            pictures.release(place->name);
        }
        place->name = pictures.create(read.pixels.data(), read.width, read.height);
        place->width = (float)read.width;
        place->height = (float)read.height;
        place->shown = 0.0f;
    }
    screen.read.clear();

    Painter painter;
    painter.list = ImGui::GetBackgroundDrawList();
    painter.fonts = &fonts;
    painter.width = width;
    painter.height = height;
    painter.scale = std::min(width / 1920.0f, height / 1080.0f);
    painter.left = (width - 1920.0f * painter.scale) * 0.5f;
    painter.top = (height - 1080.0f * painter.scale) * 0.5f;
    const float all = smooth(screen.all);
    painter.part = all;

    const ImVec2 corner(0.0f, 0.0f);
    const ImVec2 opposite(width, height);
    if (screen.isSave)
    {
        /* The game turns its own picture down to a fifth while it saves: it
         * was made to have this screen in front. */
        painter.list->AddRectFilled(corner, opposite, painter.colour(kBlack, 0.20f));
    }
    else
    {
        painter.list->AddRectFilled(corner, opposite, painter.colour(kBlack, 1.0f));
        drawBackground(painter, screen.backgroundBefore.picture);
        drawBackground(painter, screen.background.picture);
    }
    /* Darker towards the top and the bottom, where the lines are. */
    const ImU32 dark = painter.colour(kBlack, 0.55f);
    const ImU32 clear = painter.colour(kBlack, 0.0f);
    const float upper = painter.at(0.0f, 250.0f).y;
    const float lower = painter.at(0.0f, 830.0f).y;
    painter.list->AddRectFilledMultiColor(corner, ImVec2(width, upper), dark, dark, clear, clear);
    painter.list->AddRectFilledMultiColor(ImVec2(0.0f, lower), opposite, clear, clear, dark, dark);

    painter.line(kUpperLine, 0.75f);
    painter.line(kLowerLine, 0.75f);
    drawHeaderPicture(painter, 122.0f, 88.0f, screen.isSave);
    painter.text(fonts.heading, SaveDialogFonts::kHeadingSize, 160.0f, 86.0f, kWhite, 1.0f,
                 screen.isSave ? "Save" : "Load");
    painter.text(fonts.note, SaveDialogFonts::kNoteSize, 1818.0f, 88.0f, kSoft, 1.0f, clockText(), Align::Right);

    if (screen.list > 0.0f)
    {
        const bool some = !screen.rows.empty();
        painter.part = all * smooth(screen.list);
        drawList(painter);
        std::vector<Prompt> prompts;
        if (some)
        {
            prompts.push_back({Symbol::Cross, "Enter"});
        }
        prompts.push_back({Symbol::Circle, "Back"});
        if (some && screen.rows[(size_t)screen.focused].entry.slot >= 0)
        {
            prompts.push_back({Symbol::Triangle, "Delete"});
        }
        drawPrompts(painter, prompts, 1.0f);
    }
    if (screen.question > 0.0f)
    {
        painter.part = all * smooth(screen.question);
        drawQuestion(painter);
        drawPrompts(painter, {{Symbol::Cross, "Enter"}, {Symbol::Circle, "Back"}}, 1.0f);
    }
    if (screen.working > 0.0f)
    {
        painter.part = all * smooth(screen.working);
        drawWorking(painter);
    }
    if (screen.messageShown > 0.0f)
    {
        painter.part = all * smooth(screen.messageShown);
        drawMessage(painter);
        drawPrompts(painter, {{Symbol::Circle, "Back"}}, 1.0f);
    }
}

void engineSaveDialogCannotDraw()
{
    Shared& common = shared();
    std::lock_guard<std::mutex> guard(common.lock);
    common.canDraw = false;
    common.wake.notify_all();
}

#endif /* _WIN32 */
