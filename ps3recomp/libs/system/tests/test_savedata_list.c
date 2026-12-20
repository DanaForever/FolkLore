/* The saves a List call is about, in the order the title asked for, and the
 * list a host shows for them (cellSaveData_set_host_list).
 *
 * clang -std=gnu17 -I include -I libs/system libs/system/tests/test_savedata_list.c
 *   -Wl,-dead_strip -o test_savedata_list && ./test_savedata_list
 * (Windows: clang -std=gnu17 -D_CRT_SECURE_NO_WARNINGS -I include -I libs/system
 *   libs/system/tests/test_savedata_list.c -Xlinker /OPT:REF) */
#include "../cellSaveData.c"
#undef NDEBUG
#include <assert.h>
#ifdef _WIN32
#include <process.h>
#include <sys/utime.h>
#define utime _utime
#define utimbuf _utimbuf
#define getpid _getpid
#define rmdir _rmdir
#define setenv(name, value, replace) _putenv_s(name, value)
#define unsetenv(name) _putenv_s(name, "")
#else
#include <utime.h>
#endif

uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
ps3_guest_caller_fn g_ps3_guest_caller;
void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*)) { (void)nid; (void)name; (void)fn; }

/* Guest memory of the pretended title. */
enum { SET_LIST = 0x100, SET_BUF = 0x200, PREFIX = 0x300, NEW_DATA = 0x400, NEW_ICON = 0x420, NEW_TITLE = 0x440,
       NEW_NAME = 0x480, FOCUS_NAME = 0x4C0, DIR_BUF = 0x1000, FUNC_LIST = 0x8000, FUNC_STAT = 0x8010 };

static struct { const char* name; const char* subtitle; int age; } const k_saves[] = {
    { "GAME-0001", "Cave", 300 }, { "GAME-0002", "Attic", 100 }, { "GAME-0003", "Bridge", 200 },
};

/* What the title's list callback answers. */
static u32 t_focus, t_new_position;
static const char* t_new_name;
static const char* t_focus_name;
static s32 t_stat_answer;

/* What it and the host were given. */
static char got_listed[8][32], got_stat[32];
static u32 got_found, got_count, stat_calls;
static int got_new;

static void title(u32 opd, u64 cb, u64 get, u64 set, u64 a, u64 b, u64 c, u64 d, u64 e)
{
    (void)a; (void)b; (void)c; (void)d; (void)e;
    if (opd == FUNC_LIST) {
        got_found = vm_read32((u32)get);
        got_count = vm_read32((u32)get + 4);
        const u32 list = vm_read32((u32)get + 8);
        for (u32 i = 0; i < got_count; i++)
            snprintf(got_listed[i], 32, "%s", (char*)vm_base + list + i * 48);
        vm_write32((u32)set + 0, t_focus);
        vm_write32((u32)set + 4, t_focus_name ? FOCUS_NAME : 0);
        vm_write32((u32)set + 8, got_count);
        vm_write32((u32)set + 12, list);
        if (t_focus_name) strcpy((char*)vm_base + FOCUS_NAME, t_focus_name);
        if (t_new_name) {
            strcpy((char*)vm_base + NEW_NAME, t_new_name);
            strcpy((char*)vm_base + NEW_TITLE, "New data");
            vm_write32(NEW_DATA + 0, t_new_position);
            vm_write32(NEW_DATA + 4, NEW_NAME);
            vm_write32(NEW_DATA + 8, NEW_ICON);
            vm_write32(NEW_ICON + 0, NEW_TITLE);
            vm_write32((u32)set + 16, NEW_DATA);
        }
        return;
    }
    assert(opd == FUNC_STAT);
    stat_calls++;
    got_new = (int)vm_read32((u32)get + 4);
    snprintf(got_stat, sizeof got_stat, "%s", (char*)vm_base + (u32)get + 32);
    vm_write32((u32)cb, (u32)t_stat_answer);
}

/* The host: what it is shown, and what it answers. */
static int h_answer, h_picks, h_dones, h_result, h_quiet, h_save;
static u32 h_count, h_focus;
static CellSaveDataHostEntry h_entries[8];
static char h_title[32];
static int h_meanwhile;      /* a save comes to GAME-0007 while the player chooses */
static int host_pick(const CellSaveDataHostList* list)
{
    if (h_meanwhile) {
        char path[1100];
        CellSaveDataSystemFileParam description = {0};
        build_save_path(path, sizeof path, "GAME-0007"); ensure_dirs(path); write_param_sfo(path, &description);
    }
    h_picks++;
    h_save = list->isSave;
    h_count = list->entryCount;
    h_focus = list->focused;
    assert(strcmp(list->saveRoot, s_save_root) == 0);
    for (u32 i = 0; i < list->entryCount && i < 8; i++) {
        h_entries[i] = list->entries[i];
        if (list->entries[i].isNew) snprintf(h_title, sizeof h_title, "%s", list->entries[i].newTitle);
    }
    return h_answer;
}
static void host_done(int isSave, s32 result, int quiet)
{
    assert(isSave == h_save);
    h_dones++; h_result = result; h_quiet = quiet;
}

static s32 list_load(void)
{
    return cellSaveDataListLoad2(0, (void*)SET_LIST, (void*)SET_BUF, (void*)FUNC_LIST, (void*)FUNC_STAT, NULL, 0, NULL);
}
static s32 list_save(void)
{
    return cellSaveDataListSave2(0, (void*)SET_LIST, (void*)SET_BUF, (void*)FUNC_LIST, (void*)FUNC_STAT, NULL, 0, NULL);
}
static void order(u32 type, u32 direction, u32 room)
{
    vm_write32(SET_LIST + 0, type); vm_write32(SET_LIST + 4, direction); vm_write32(SET_LIST + 8, PREFIX);
    vm_write32(SET_BUF + 0, room); vm_write32(SET_BUF + 32, 8 * 48); vm_write32(SET_BUF + 36, DIR_BUF);
}
static void expect_listed(const char* first, const char* second, const char* third)
{
    h_answer = 0;
    assert(list_load() == CELL_OK);
    assert(got_found == got_count && got_count == 3);
    assert(!strcmp(got_listed[0], first) && !strcmp(got_listed[1], second) && !strcmp(got_listed[2], third));
}

int main(void)
{
    const char* temporary = getenv("TEMP") ? getenv("TEMP") : "/tmp";
    snprintf(s_save_root, sizeof s_save_root, "%s/ps3recomp-savelist-%d", temporary, (int)getpid());
    ensure_dirs(s_save_root);
    unsetenv("PS3_SAVEDATA_SELECT");
    char path[1100];
    const time_t now = time(NULL);
    for (int i = 0; i < 3; i++) {
        CellSaveDataSystemFileParam description = {0};
        strcpy(description.title, "Game"); strcpy(description.subTitle, k_saves[i].subtitle);
        build_save_path(path, sizeof path, k_saves[i].name);
        ensure_dirs(path);
        write_param_sfo(path, &description);                                 /* just now, as when a save was copied */
        strcat(path, "/DATA.BIN");
        FILE* data = fopen(path, "wb"); assert(data); fputs("data", data); fclose(data);
        struct utimbuf times = { now - k_saves[i].age, now - k_saves[i].age };
        assert(utime(path, &times) == 0);
    }
    build_save_path(path, sizeof path, "GAME-0004"); ensure_dirs(path);      /* no PARAM.SFO: not a save */
    build_save_path(path, sizeof path, "OTHER-001"); ensure_dirs(path);

    vm_base = calloc(1, 0x200000); assert(vm_base);
    assert(cellSaveData_set_scratch_region(0x100000, 0x20000) == CELL_OK);
    strcpy((char*)vm_base + PREFIX, "GAME-");
    g_ps3_guest_caller = title;
    t_stat_answer = CELL_SAVEDATA_CBRESULT_OK_LAST;

    /* Without a host: by name, whatever order the title asks for, and the first one is taken. */
    t_focus = CELL_SAVEDATA_FOCUSPOS_LISTHEAD;
    order(CELL_SAVEDATA_SORTTYPE_MODIFIEDTIME, CELL_SAVEDATA_SORTORDER_DESCENT, 8);
    assert(list_load() == CELL_OK && got_count == 4 && !strcmp(got_listed[0], "GAME-0001") && !strcmp(got_stat, "GAME-0001"));
    assert(!got_new && stat_calls == 1);

    /* For the host's list: the title's order, and saves only. */
    cellSaveData_set_host_list(host_pick, host_done);
    expect_listed("GAME-0002", "GAME-0003", "GAME-0001");
    order(CELL_SAVEDATA_SORTTYPE_MODIFIEDTIME, CELL_SAVEDATA_SORTORDER_ASCENT, 8);
    expect_listed("GAME-0001", "GAME-0003", "GAME-0002");
    order(CELL_SAVEDATA_SORTTYPE_SUBTITLE, CELL_SAVEDATA_SORTORDER_ASCENT, 8);
    expect_listed("GAME-0002", "GAME-0003", "GAME-0001");
    order(CELL_SAVEDATA_SORTTYPE_SUBTITLE, CELL_SAVEDATA_SORTORDER_DESCENT, 8);
    expect_listed("GAME-0001", "GAME-0003", "GAME-0002");

    /* Room for two: the newest two. */
    order(CELL_SAVEDATA_SORTTYPE_MODIFIEDTIME, CELL_SAVEDATA_SORTORDER_DESCENT, 2);
    assert(list_load() == CELL_OK && got_count == 2);
    assert(!strcmp(got_listed[0], "GAME-0002") && !strcmp(got_listed[1], "GAME-0003"));
    order(CELL_SAVEDATA_SORTTYPE_MODIFIEDTIME, CELL_SAVEDATA_SORTORDER_DESCENT, 8);

    /* A load: the player's choice, and no new entry. */
    h_answer = 2; h_picks = h_dones = 0;
    assert(list_load() == CELL_OK && h_picks == 1 && h_dones == 1 && h_result == CELL_OK && !h_quiet && !h_save);
    assert(h_count == 3 && h_focus == 0 && !strcmp(got_stat, "GAME-0001"));

    /* Going back: the title hears of it, and nothing is read. */
    stat_calls = 0; h_answer = -1;
    assert(list_load() == CELL_SAVEDATA_RET_CANCEL && h_picks == 2 && h_dones == 1 && stat_calls == 0);
    h_answer = 3;                                                            /* not an entry */
    assert(list_load() == CELL_SAVEDATA_RET_CANCEL && h_dones == 1 && stat_calls == 0);

    /* A save: the new entry first or last, with its name, and the cursor. */
    t_new_name = "GAME-0007"; t_new_position = CELL_SAVEDATA_ICONPOS_HEAD; h_answer = 0;
    t_stat_answer = CELL_SAVEDATA_CBRESULT_OK_LAST_NOCONFIRM;
    assert(list_save() == CELL_OK && h_save && h_count == 4 && h_focus == 0 && h_entries[0].isNew && !h_entries[1].isNew);
    assert(!strcmp(h_title, "New data") && !strcmp(h_entries[0].dirName, "GAME-0007") && !strcmp(got_stat, "GAME-0007"));
    assert(got_new && h_quiet && h_dones == 2);
    t_new_position = CELL_SAVEDATA_ICONPOS_TAIL; h_answer = 1;
    t_stat_answer = CELL_SAVEDATA_CBRESULT_OK_LAST;
    const struct { u32 position, focus; const char* name; } focuses[] = {
        { CELL_SAVEDATA_FOCUSPOS_LISTHEAD, 0, NULL }, { CELL_SAVEDATA_FOCUSPOS_LISTTAIL, 3, NULL },
        { CELL_SAVEDATA_FOCUSPOS_LATEST, 0, NULL },   { CELL_SAVEDATA_FOCUSPOS_OLDEST, 2, NULL },
        { CELL_SAVEDATA_FOCUSPOS_NEWDATA, 3, NULL },  { CELL_SAVEDATA_FOCUSPOS_DIRNAME, 1, "GAME-0003" },
        { CELL_SAVEDATA_FOCUSPOS_DIRNAME, 0, "GAME-0099" },
    };
    for (u32 i = 0; i < sizeof focuses / sizeof focuses[0]; i++) {
        t_focus = focuses[i].position; t_focus_name = focuses[i].name;
        assert(list_save() == CELL_OK && h_count == 4 && h_entries[3].isNew && h_focus == focuses[i].focus);
        assert(!strcmp(got_stat, "GAME-0003") && !got_new && !h_quiet);
    }

    /* "New" where a save is already: it is not offered as new. */
    t_new_name = "GAME-0001"; t_focus = CELL_SAVEDATA_FOCUSPOS_NEWDATA; t_focus_name = NULL;
    assert(list_save() == CELL_OK && h_count == 3 && h_focus == 0);

    /* ... or one comes there while the player chooses: the first free number. */
    t_new_name = "GAME-0007"; t_new_position = CELL_SAVEDATA_ICONPOS_HEAD; h_answer = 0; h_meanwhile = 1;
    assert(list_save() == CELL_OK && h_count == 4 && h_entries[0].isNew && !strcmp(got_stat, "GAME-0000") && got_new);
    h_meanwhile = 0; h_answer = 1;
    build_save_path(path, sizeof path, "GAME-0007/PARAM.SFO"); assert(remove(path) == 0);
    build_save_path(path, sizeof path, "GAME-0007"); assert(rmdir(path) == 0);

    /* The title refuses the data: the host is told. */
    t_stat_answer = CELL_SAVEDATA_CBRESULT_ERR_BROKEN;
    assert(list_load() == CELL_SAVEDATA_ERROR_CBRESULT && h_result == CELL_SAVEDATA_ERROR_CBRESULT);
    t_stat_answer = CELL_SAVEDATA_CBRESULT_OK_LAST;

    /* A save slot has the last word: only that one is listed, nobody is asked. */
    h_picks = h_dones = 0;
    setenv("PS3_SAVEDATA_SELECT", "GAME-0003", 1);
    assert(list_load() == CELL_OK && got_count == 1 && !strcmp(got_stat, "GAME-0003") && !h_picks && !h_dones);
    setenv("PS3_SAVEDATA_SELECT", "GAME-0005", 1);
    t_new_name = "GAME-0001";
    assert(list_save() == CELL_OK && !strcmp(got_stat, "GAME-0005") && got_new && !h_picks && !h_dones);
    unsetenv("PS3_SAVEDATA_SELECT");

    /* Nothing to load: the host says so. */
    strcpy((char*)vm_base + PREFIX, "NONE-"); h_answer = -1;
    assert(list_load() == CELL_SAVEDATA_RET_CANCEL && h_picks == 1 && h_count == 0);

    for (int i = 0; i < 3; i++) {
        build_save_path(path, sizeof path, k_saves[i].name); strcat(path, "/PARAM.SFO"); assert(remove(path) == 0);
        build_save_path(path, sizeof path, k_saves[i].name); strcat(path, "/DATA.BIN"); assert(remove(path) == 0);
        build_save_path(path, sizeof path, k_saves[i].name); assert(rmdir(path) == 0);
    }
    build_save_path(path, sizeof path, "GAME-0004"); assert(rmdir(path) == 0);
    build_save_path(path, sizeof path, "OTHER-001"); assert(rmdir(path) == 0);
    assert(rmdir(s_save_root) == 0);
    free(vm_base);
    puts("The saves' order, the host's list and the player's choice passed");
    return 0;
}
