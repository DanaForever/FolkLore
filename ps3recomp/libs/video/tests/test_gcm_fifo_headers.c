/* The FIFO walk reads plain method headers whole (gcm_fifo_plain_headers);
 * that must do exactly what reading them word by word does.
 *
 * Random command streams are walked in two processes, one of them with
 * GCM_FIFO_FAST=0: plain headers of both kinds and every length, headers that
 * reach from one page of the IO table into the next (the pages lie apart in
 * guest memory here), headers that run over the references, reports and
 * clears, jumps, calls and returns, semaphores, inline transfers, user
 * commands, other subchannels, flip words and words that are no command. Every
 * word the renderer gets and when, what rsx_process_method still has to see,
 * every fence, what the guest is told of the drain's position, and where the
 * walk stands after each pass must be the same. And where the live renderer
 * does not run, rsx_process_method must get every word.
 *
 * clang-cl /O2 /Gy /I include /I libs/video
 *   libs/video/tests/test_gcm_fifo_headers.c /link /OPT:REF
 * gcc -std=gnu17 -O2 -I include -I libs/video
 *   libs/video/tests/test_gcm_fifo_headers.c -ffunction-sections
 *   -fdata-sections -Wl,--gc-sections -pthread -o /tmp/test_gcm_fifo_headers
 *   (clang on macOS: -Wl,-dead_strip)
 */
#include "../cellGcmSys.c"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define popen _popen
#define pclose _pclose
#endif

uint8_t* vm_base;
uint32_t ppu_vm_size;
int vm_inline_ok = 1;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
ps3_guest_caller_fn g_ps3_guest_caller;
PPU_THREAD_LOCAL ppu_context* g_active_ctx;
u32 g_rsx_last_reference;
void (*g_spu_put_hook)(uint32_t ea, uint32_t size);
void ppu_dump_bctrl_ring(uint32_t n, const char* why) { (void)n; (void)why; }
void ppu_dump_guest_stack(ppu_context* c, const char* why) { (void)c; (void)why; }
void rsx_state_init(rsx_state* state) { (void)state; }
int  rsx_draw_engine_enabled(void) { return 0; }
void rsx_draw_engine_method(u32 method, u32 arg) { (void)method; (void)arg; }
void rsx_draw_engine_note_flip(u32 buffer_id) { (void)buffer_id; }
void rsx_draw_engine_set_display_buffer(u32 i, u32 l, u32 o, u32 p, u32 w, u32 h)
{ (void)i; (void)l; (void)o; (void)p; (void)w; (void)h; }
int  cellVdec_open_count(void) { return 0; }
void rsx_draw_engine_guest_read(u32 l, u32 o, u32 p, u32 w, u32 h) { (void)l; (void)o; (void)p; (void)w; (void)h; }
void rsx_draw_engine_guest_wrote(u32 l, u32 o, u32 p, u32 w, u32 h) { (void)l; (void)o; (void)p; (void)w; (void)h; }
int  rsx_live_draw_enabled(void) { return 1; }
static int running = 1;
int  rsx_live_draw_running(void) { return running; }
void rsx_live_draw_set_display_buffer(u32 i, u32 l, u32 o, u32 p, u32 w, u32 h)
{ (void)i; (void)l; (void)o; (void)p; (void)w; (void)h; }
int  rsx_live_draw_blit(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f, u32 w, u32 h)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)w; (void)h; return 0; }
void rsx_live_draw_note_resolve(u32 a, u32 b, u32 c, u32 d) { (void)a; (void)b; (void)c; (void)d; }
void rsx_live_draw_frame_ready(u32 flip) { (void)flip; }
void rsx_live_draw_frame_starts(u32 flip) { (void)flip; }
int  rsx_live_draw_flip_paced(u32 flip) { (void)flip; return 0; }
int  rsx_live_draw_resolve_blit(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f, u32 g, u32 h,
                                u32 i, u32 j, u32 k, u32 l)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; (void)i; (void)j; (void)k; (void)l; return 0; }

/* ---- what is compared --------------------------------------------------- */

static u64 seen_words, seen_others;   /* digests */
static unsigned n_words, n_bursts, n_old_decoder;
static u32 transfer_target;           /* guest address an inline transfer writes to */

static void mix(u64* digest, u64 value)
{
    *digest = (*digest ^ value) * 0x100000001B3ull;
    *digest ^= *digest >> 29;
}

/* With the word an inline transfer wrote last, so that the order of the two
 * counts (the renderer reads what such a transfer wrote when it draws), and
 * with where the guest has been told that the drain is. */
void rsx_live_draw_method(u32 method, u32 arg)
{
    mix(&seen_words, method);
    mix(&seen_words, arg);
    mix(&seen_words, vm_read32(transfer_target));
    mix(&seen_words, g_gcm_fifo_drained_ea);
    n_words++;
}

void rsx_live_draw_burst(u32 method, int increasing, const u32* words, u32 count)
{
    n_bursts++;
    for (u32 index = 0; index < count; index++)
    {
        const u8* bytes = (const u8*)&words[index];
        rsx_live_draw_method(increasing ? method + index * 4u : method,
                             ((u32)bytes[0] << 24) | ((u32)bytes[1] << 16) | ((u32)bytes[2] << 8) | bytes[3]);
    }
}

/* While the live renderer draws, only these are still asked for. */
int rsx_process_method(rsx_state* state, u32 method, u32 data)
{
    (void)state;
    n_old_decoder++;
    if (method == 0x50u)
    {
        g_rsx_last_reference = data;
    }
    if (method == 0x50u || (method >= 0x1D6Cu && method <= 0x1D94u))
    {
        mix(&seen_others, method);
        mix(&seen_others, data);
        mix(&seen_others, n_words);
    }
    return 0;
}

void rsx_raise_user_cmd(uint32_t arg)
{
    mix(&seen_others, 0xEB00u);
    mix(&seen_others, arg);
    mix(&seen_others, n_words);
}

/* ---- streams ------------------------------------------------------------ */

#define IO_ADDR    0x00100000u
#define IO_SIZE    0x00400000u
#define CMD_SIZE   0x00010000u
#define SUB_IO     0x00200000u        /* what CALLs go to */
#define TARGET_IO  0x00300000u        /* what inline transfers and reports write to */
#define APART_IO   0x01000000u        /* six pages that lie apart in memory */
#define APART_EA   0x04000000u
#define PAGE       0x00100000u

static uint32_t heap = 0x00800000u;
static u32 host_alloc(u32 size, u32 align)
{
    if (!align) align = 4;
    heap = (heap + align - 1u) & ~(align - 1u);
    u32 r = heap;
    heap += size;
    return r;
}
static void host_w32(u32 ea, u32 v) { vm_write32(ea, v); }

static u64 state = 1;
static u32 any(void)
{
    state ^= state << 13; state ^= state >> 7; state ^= state << 17;
    return (u32)(state >> 16);
}
static u32 below(u32 limit) { return any() % limit; }

static u32 at;                        /* IO offset of the next word */
static void word(u32 value) { vm_write32(gcm_io2ea(at), value); at += 4; }
static void header(u32 type, u32 subchannel, u32 method, u32 count)
{
    word((type << 29) | (count << 18) | (subchannel << 13) | method);
}

static u32 some_count(void)
{
    const u32 pick = below(100);
    return pick < 8 ? 0 : pick < 60 ? 1 + below(4) : pick < 86 ? 1 + below(40) : pick < 97 ? 1 + below(400) : 1 + below(2047);
}

static u32 some_method(void)
{
    static const struct { u32 from, words; } places[] = {
        { 0x1EFC, 33 }, { 0x1EFC, 1 }, { 0x1F00, 32 }, { 0x0B80, 32 }, { 0x1E9C, 4 }, { 0x1800, 12 }, { 0x1D60, 20 },
        { 0x0040, 24 }, { 0x0190, 10 }, { 0x0A80, 64 }, { 0x1FE0, 8 }, { 0x0000, 2048 }, { 0x0000, 2048 },
    };
    const u32 place = below(sizeof(places) / sizeof(*places));
    const u32 method = places[place].from + below(places[place].words) * 4u;
    /* A header that begins at a semaphore method is one; those are made below,
     * with labels that exist. */
    return method >= 0x64u && method <= 0x6Cu ? 0x70u : method;
}

static void plain_header(void)
{
    const u32 count = some_count(), type = below(5) ? 0u : 2u;
    const u32 method = some_method();
    /* Once in a while with the two low bits that hardware ignores. */
    word((type << 29) | (count << 18) | method | (below(60) ? 0u : below(2) ? 1u : 3u));
    for (u32 index = 0; index < count; index++)
    {
        word(any());
    }
}

static unsigned flips;

static void command(int main_path)
{
    const u32 pick = below(100);
    if (pick < 72)
    {
        plain_header();
    }
    else if (pick < 77)                                   /* a fence */
    {
        header(0, 0, 0x50, 1); word(any());
    }
    else if (pick < 81)                                   /* label offset, (acquire,) release */
    {
        const u32 label = below(256) * 0x10u, value = any();
        if (below(2)) { header(0, 0, 0x64, 3); word(label); word(value); word(value); }
        else { header(0, 0, 0x64, 1); word(label); header(0, 0, 0x6C, 1); word(value); }
    }
    else if (pick < 84)                                   /* an inline transfer */
    {
        const u32 words = 1 + below(8);
        header(0, 2, 0x0188, 1); word(0xFEED0001u);
        header(0, 2, 0x0300, 4); word(0xB); word(0x01000100u); word(0); word(TARGET_IO);
        header(0, 5, 0x0304, 3); word(0); word(0x00010000u | words); word(0x00010000u | words);
        header(0, 5, 0x0400, words); for (u32 index = 0; index < words; index++) word(any());
    }
    else if (pick < 86)                                   /* a report into main memory, and one that is not */
    {
        header(0, 0, 0x01A8, 1); word(0xFEED0001u);
        header(0, 0, 0x1800, 1); word(0x01000000u | (TARGET_IO + 0x1000u + below(64) * 16u));
        header(0, 0, 0x01A8, 1); word(0x66626660u);
        header(0, 0, 0x1800, 1); word(0x01000000u | below(64) * 16u);
    }
    else if (pick < 88)                                   /* the 3D object on subchannel 1 */
    {
        const u32 count = 1 + below(6);
        header(0, 1, 0x1A00 + below(64) * 4u, count); for (u32 index = 0; index < count; index++) word(any());
    }
    else if (pick < 90)                                   /* a user command, and a method the 2D objects ignore */
    {
        header(0, 7, 0x0B00, 1); word(any());
        header(0, 2 + below(6), 0x0100, 1); word(any());
    }
    else if (pick < 92)                                   /* no command at all */
    {
        word((0x80000000u | any()) & 0xF7FFFFFCu);
    }
    else if (main_path && pick < 94 && flips < 24)
    {
        flips++;
        s_flips_issued++;
        word(GCM_FLIP_MARKER | ((s_flips_issued & 31u) << 3) | below(8));
    }
    else if (main_path && pick < 97)                      /* a jump over something unread */
    {
        const u32 skip = below(64);
        word(0x20000000u | (at + 4u + skip * 4u));
        for (u32 index = 0; index < skip; index++) word(any());
    }
    else if (main_path)
    {
        word((SUB_IO + below(4) * 0x10000u) | 2u);
    }
}

static void note_state(u64* digest)
{
    const u32 values[] = { s_fifo_getoff, s_fifo_calloff, s_last_ring_off, s_sema_offset, s_report_dma, s_tr_i,
                           s_flip_words_drained, s_flips_drained, s_ring_drain_lap, g_gcm_fifo_drained_ea,
                           vm_read32(GCM_CONTROL_GUEST_ADDR + 4), vm_read32(GCM_CONTROL_GUEST_ADDR + 8) };
    for (u32 index = 0; index < sizeof(values) / sizeof(*values); index++)
    {
        mix(digest, values[index]);
    }
    for (u32 index = 0; index < GCM_TRACE_N; index++)
    {
        mix(digest, s_tr_off[index]);
        mix(digest, s_tr_w[index]);
    }
}

static void walk_streams(unsigned streams)
{
    vm_base = (uint8_t*)calloc(1, ppu_hle_inject_base + 0x10000u);
    if (!vm_base) { puts("D no memory"); return; }
    ppu_vm_size = ppu_hle_inject_base + 0x10000u;
    cellGcmSetupContext(host_alloc(4, 4), CMD_SIZE, IO_SIZE, IO_ADDR, host_alloc, host_w32);
    static const u32 apart[6] = { 3, 0, 5, 1, 4, 2 };
    for (u32 page = 0; page < 6; page++)
    {
        cellGcmMapEaIoAddress(APART_EA + apart[page] * PAGE, APART_IO + page * PAGE, PAGE);
    }
    transfer_target = gcm_io2ea(TARGET_IO);
    u32 last_start = 0;

    for (unsigned stream = 0; stream < streams; stream++)
    {
        state = 0x9E3779B97F4A7C15ull * (stream + 1u);
        for (u32 index = 0; index < 4; index++)           /* what CALLs go to */
        {
            at = SUB_IO + index * 0x10000u;
            for (u32 left = 1 + below(12); left && at < SUB_IO + index * 0x10000u + 0x8000u; left--) command(0);
            word(0x00020000u);
        }
        /* Two stretches, each around the border between two pages. */
        u32 stops[16], n_stops = 0;
        const u32 first = 1 + below(5), second = 1 + (first + below(4)) % 5;
        flips = 0;
        at = APART_IO + first * PAGE - 4u * below(0x4000);
        const u32 start = at;
        for (u32 part = 0; part < 2; part++)
        {
            const u32 border = APART_IO + (part ? second : first) * PAGE;
            for (u32 left = 100 + below(200); left && at < border + 0x60000u; left--)
            {
                command(1);
                if (n_stops < 14 && !below(40)) stops[n_stops++] = at;
            }
            if (!part)
            {
                const u32 there = APART_IO + second * PAGE - 0x10000u - 4u * below(0x4000);
                word(0x20000000u | there);
                at = there;
            }
        }
        stops[n_stops++] = at;

        seen_words = seen_others = 14695981039346656037ull;
        s_fifo_getoff = last_start = start;
        unsigned passes = 0;
        for (u32 index = 0; index < n_stops; index++)
        {
            vm_write32(GCM_CONTROL_GUEST_ADDR + 0, stops[index]);
            for (u32 pass = 0; pass < 64 && s_fifo_getoff != stops[index]; pass++, passes++)
            {
                cellGcm_rsx_process_fifo();
                note_state(&seen_others);
            }
        }
        while (s_ref_qhead != s_ref_qtail)                /* the fences the passes have left */
        {
            gcm_ref_publish_one();
            mix(&seen_others, vm_read32(GCM_CONTROL_GUEST_ADDR + 8));
        }
        for (u32 index = 0; index < 256; index++)
        {
            mix(&seen_others, vm_read32(GCM_LABEL_GUEST_BASE + index * 0x10u));
            mix(&seen_others, s_report_data[index].value);
        }
        printf("D %u %016llx %016llx words %u passes %u %s\n", stream, (unsigned long long)seen_words,
               (unsigned long long)seen_others, n_words, passes, s_fifo_getoff == at ? "through" : "NOT through");
    }
    /* The same stream once more without the live renderer: an older backend
     * draws then, from what rsx_process_method gets. */
    const unsigned bursts = n_bursts, words = n_words, decoded = n_old_decoder;
    running = 0;
    for (u32 pass = 0, end = at; pass < 64 && (!pass || s_fifo_getoff != end); pass++)
    {
        if (!pass) { s_fifo_getoff = last_start; vm_write32(GCM_CONTROL_GUEST_ADDR + 0, end); }
        cellGcm_rsx_process_fifo();
    }
    printf("D without the live renderer: %u words, %u for the older decoder\n", n_words - words, n_old_decoder - decoded);
    printf("B %u\n", n_bursts == bursts ? bursts : 0u);
    free(vm_base);
}

static int next_line(FILE* from, char* line, int size, unsigned* bursts)
{
    while (fgets(line, size, from))
    {
        if (line[0] == 'D') return 1;
        if (line[0] == 'B') *bursts = (unsigned)strtoul(line + 2, NULL, 10);
    }
    return 0;
}

int main(int argc, char** argv)
{
    const unsigned streams = 600;
    if (argc > 1)
    {
#ifdef _WIN32
        _putenv(strcmp(argv[1], "general") ? "GCM_FIFO_FAST=" : "GCM_FIFO_FAST=0");
#else
        if (!strcmp(argv[1], "general")) setenv("GCM_FIFO_FAST", "0", 1); else unsetenv("GCM_FIFO_FAST");
#endif
        walk_streams(streams);
        return 0;
    }
    FILE* walks[2];
    for (int index = 0; index < 2; index++)
    {
        char line[1024];
        snprintf(line, sizeof(line), "\"%s\" %s", argv[0], index ? "general" : "whole");
        walks[index] = popen(line, "r");
        if (!walks[index]) { puts("FAIL: cannot start myself"); return 1; }
    }
    char lines[2][256];
    unsigned bursts[2] = { 0, 0 }, same = 0, different = 0;
    for (;;)
    {
        const int whole = next_line(walks[0], lines[0], sizeof(lines[0]), &bursts[0]);
        const int general = next_line(walks[1], lines[1], sizeof(lines[1]), &bursts[1]);
        if (!whole || !general)
        {
            different += whole != general;
            break;
        }
        if (strcmp(lines[0], lines[1]) || strstr(lines[0], "NOT"))
        {
            if (different++ < 4) printf("[FAIL] whole headers: %s       word by word: %s", lines[0], lines[1]);
        }
        else
        {
            same++;
        }
    }
    pclose(walks[0]);
    pclose(walks[1]);
    const int ok = !different && same == streams + 1u && bursts[0] > streams && !bursts[1];
    printf("[gcm_fifo_headers] %s (%u streams the same, %u not; %u headers read whole, %u in the other walk)\n",
           ok ? "PASS" : "FAIL", same, different, bursts[0], bursts[1]);
    return !ok;
}
