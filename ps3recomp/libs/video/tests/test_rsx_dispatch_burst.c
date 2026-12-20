/*
 * ps3recomp - rsx_dispatch_burst does what rsx_dispatch_method does
 *
 * rsx_dispatch_burst takes all data words of a FIFO header at once and has
 * short ways for constants, programs, inline vertices and plain registers.
 * The same random headers go through it and, word by word, through
 * rsx_dispatch_method: registers, program, constants, inline vertices, the
 * counters and every call to the renderer have to be the same after each.
 *
 * Build (standalone):
 *   cc -std=c11 -O2 -I include -I libs/video libs/video/tests/test_rsx_dispatch_burst.c \
 *      libs/video/rsx_dispatch.c -o /tmp/test_rsx_dispatch_burst
 */
#include "rsx_dispatch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The calls one dispatcher made to its renderer, folded into a number. */
typedef struct {
    unsigned long long sum;
    u32 calls;
} heard;

static void hear(void* user, u32 what, u32 a, u32 b)
{
    heard* h = (heard*)user;
    h->sum = (h->sum ^ what) * 1099511628211ull;
    h->sum = (h->sum ^ a) * 1099511628211ull;
    h->sum = (h->sum ^ b) * 1099511628211ull;
    h->calls++;
}

/* What a renderer would read at that moment counts as well. */
static u32 look(const rsx_dispatch* rsx)
{
    u32 sum = rsx->state_generation * 31u + rsx->in_begin_end;
    for (u32 index = 0; index < RSX_DSP_NUM_CONSTANTS * 4u; index++)
    {
        sum = sum * 16777619u ^ rsx->constants[index >> 2][index & 3];
    }
    return sum;
}

static void on_clear(void* u, const rsx_dispatch* r, u32 mask) { hear(u, 1, mask, look(r)); }
static void on_begin(void* u, const rsx_dispatch* r, u32 prim) { hear(u, 2, prim, look(r)); }
static void on_end(void* u, const rsx_dispatch* r) { hear(u, 3, r->inline_len, look(r)); }
static void on_arrays(void* u, const rsx_dispatch* r, u32 first, u32 count) { hear(u, 4, first, count); (void)r; }
static void on_index(void* u, const rsx_dispatch* r, u32 first, u32 count) { hear(u, 5, first, count); (void)r; }
static void on_vertex(void* u, const rsx_dispatch* r) { hear(u, 6, r->regs[0x1C0C >> 2], look(r)); }
static void on_inline(void* u, const rsx_dispatch* r, const u8* data, u32 bytes)
{
    u32 sum = 0;
    for (u32 index = 0; index < bytes; index++)
    {
        sum = sum * 16777619u ^ data[index];
    }
    hear(u, 7, bytes, sum);
    (void)r;
}

static unsigned long long g_random = 88172645463325252ull;
static u32 pick(u32 limit)
{
    g_random ^= g_random << 13;
    g_random ^= g_random >> 7;
    g_random ^= g_random << 17;
    return (u32)(g_random >> 20) % limit;
}

static rsx_dispatch* start(heard* h)
{
    rsx_dispatch* rsx = (rsx_dispatch*)calloc(1, sizeof(*rsx));
    rsx_dispatch_sink sink;
    memset(&sink, 0, sizeof(sink));
    sink.user = h;
    sink.clear = on_clear;
    sink.begin = on_begin;
    sink.end = on_end;
    sink.draw_arrays = on_arrays;
    sink.draw_index_array = on_index;
    sink.inline_array = on_inline;
    sink.immediate_vertex = on_vertex;
    rsx_dispatch_init(rsx, &sink);
    return rsx;
}

int main(int argc, char** argv)
{
    const u32 rounds = argc > 1 ? (u32)strtoul(argv[1], NULL, 0) : 200000u;
    heard first = {14695981039346656037ull, 0}, second = first;
    rsx_dispatch* whole = start(&first);
    rsx_dispatch* single = start(&second);
    /* The places where something happens, and their neighbours. */
    static const u32 places[] = {0x0000, 0x0050, 0x0060, 0x0200, 0x0A70, 0x0A80, 0x0AF0, 0x0B70, 0x0B80, 0x0BF0, 0x14F0, 0x1500,
                                 0x1508, 0x15F0, 0x1680, 0x1740, 0x1800, 0x1808, 0x1814, 0x1818, 0x1824, 0x1880, 0x1900, 0x1940,
                                 0x19F0, 0x1A00, 0x1C00, 0x1C0C, 0x1D90, 0x1D94, 0x1E40, 0x1E70, 0x1E98, 0x1E9C, 0x1EFC, 0x1F00,
                                 0x1F70, 0x1F80, 0x1FF0, 0x1FFC, 0x3F00, 0xE920, 0xE944};
    static u8 bytes[2048 * 4 + 16];
    u32 failed = 0;
    for (u32 round = 0; round < rounds && !failed; round++)
    {
        u32 method = places[pick(sizeof(places) / sizeof(*places))];
        int increasing = pick(4) != 0;
        u32 count = 1u + pick(pick(8) ? 40u : 1500u);
        const u32 kind = pick(16);
        if (kind < 4)
        {
            method = 0x1EFC;                /* constants, as a title sends them */
            increasing = 1;
            count = 1u + 4u * (1u + pick(8));
        }
        else if (kind == 4)
        {
            method = 0x1818;                /* vertices in the pushbuffer */
            increasing = 0;
            count = 1u + pick(2047);
        }
        else if (kind == 5)
        {
            method = 0x1808;                /* begin, end */
            count = 1;
        }
        else if (kind == 6)
        {
            method += pick(64) * 4u;
        }
        u32* words = (u32*)bytes;
        for (u32 index = 0; index < count; index++)
        {
            /* Small numbers, so that values repeat and load pointers stay in and just out of range. */
            u32 value = pick(3) ? pick(600) : (u32)g_random;
            if (kind == 5 && pick(2))
            {
                value = 0;
            }
            bytes[index * 4u] = (u8)(value >> 24);
            bytes[index * 4u + 1u] = (u8)(value >> 16);
            bytes[index * 4u + 2u] = (u8)(value >> 8);
            bytes[index * 4u + 3u] = (u8)value;
        }
        rsx_dispatch_burst(whole, method, increasing, words, count);
        for (u32 index = 0; index < count; index++)
        {
            const u8* b = bytes + index * 4u;
            rsx_dispatch_method(single, increasing ? method + index * 4u : method,
                                ((u32)b[0] << 24) | ((u32)b[1] << 16) | ((u32)b[2] << 8) | b[3]);
        }
        failed = memcmp(whole->regs, single->regs, sizeof(whole->regs)) != 0 ? 1u
               : memcmp(whole->vp, single->vp, sizeof(whole->vp)) != 0 ? 2u
               : memcmp(whole->constants, single->constants, sizeof(whole->constants)) != 0 ? 3u
               : memcmp(whole->seen, single->seen, sizeof(whole->seen)) != 0 ? 4u
               : whole->inline_len != single->inline_len || whole->inline_dropped != single->inline_dropped ||
                         memcmp(whole->inline_data, single->inline_data, sizeof(whole->inline_data)) != 0 ? 5u
               : whole->state_generation != single->state_generation || whole->vp_generation != single->vp_generation ? 6u
               : whole->in_begin_end != single->in_begin_end || whole->current_primitive != single->current_primitive ? 7u
               : first.sum != second.sum || first.calls != second.calls ? 8u : 0u;
        if (failed)
        {
            printf("[FAIL] round %u: method 0x%04X, %s, %u words: difference %u\n", round, method,
                   increasing ? "increasing" : "not increasing", count, failed);
        }
    }
    if (!failed)
    {
        printf("[PASS] %u headers, %u calls to the renderer, %u state changes, %u program changes\n", rounds, first.calls,
               whole->state_generation, whole->vp_generation);
    }
    free(whole);
    free(single);
    return failed != 0;
}
