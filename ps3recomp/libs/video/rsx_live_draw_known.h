/* rsx_live_draw_known.h -- pipelines of earlier sessions, ready before they are needed.
 *
 * A picture that lacks a draw because its pipeline is still being built is not shown (holdFrame in
 * rsx_live_draw_present). NVIDIA's driver takes tens of milliseconds for each, in every session anew, so the first
 * time anything new came into view the game stood still. Two things against that, both beside the shader cache:
 *
 * - What the driver made of a pipeline (GetCachedBlob) is kept, one file each (S_<hash>.pso), and handed back to it
 *   the next time (ld_finished_*). The hash covers all of the description, so nothing is ever used for another
 *   pipeline; one of another driver or card is refused by Direct3D, made anew and replaced. LD_FINISHED=0: off.
 * - The game's own pipelines are written down (pipelines.known: the names of the two shader texts, which are in the
 *   cache themselves, the render state and the vertex layout). At the start a few threads of low priority build all
 *   of them, the ones used last first, and a new entry of g.psos looks here before it asks for a build
 *   (ld_known_*). LD_KNOWN=0: off. */

#include <io.h>
#include <sys/stat.h>
#include <sys/utime.h>
#include <time.h>

/* ---------------------------------------------------------------------------
 * What the driver made of a pipeline
 * -----------------------------------------------------------------------*/

#define LD_FINISHED_MAGIC   0x4E46444Cu   /* "LDFN" */
#define LD_FINISHED_VERSION 1u
#define LD_FINISHED_MOST    (8u * 1024u * 1024u)
#define LD_HASH_START       1469598103934665603ull
/* With more than this on the disk at the start (they are some 50 KB each) the ones used last are kept. */
#define LD_FINISHED_DISK_MOST (768ull * 1024u * 1024u)
#define LD_FINISHED_DISK_KEPT (512ull * 1024u * 1024u)

typedef struct
{
    u32 magic, version;
    u64 key;
    u64 check;                   /* of the bytes that follow */
    u32 size, unused;
} ld_finished_header;

static u64 g_ld_root_signature_hash = 0;          /* of g.rootsig_x */
static volatile LONG g_ld_finished_used = 0;      /* taken from the disk */
static volatile LONG g_ld_finished_refused = 0;   /* there, but not for this driver or card */
static volatile LONG g_ld_finished_kept = 0;      /* made in this session */

static int ld_finished_on(void)
{
    static volatile LONG on = -1;
    if (on < 0)
    {
        const char* setting = getenv("LD_FINISHED");
        InterlockedExchange(&on, !(setting && *setting == '0') && shader_disk_cache_prepare());
    }
    return on == 1;
}

static u64 ld_finished_hash(const void* data, size_t size, u64 hash)
{
    return fnv1a(data, (u32)size, hash);
}

/* The movement's pipelines (ld_dlss_build_velocity_pso) have a root signature of their own, always the same. */
#define LD_FINISHED_VELOCITY 1u

/* The name of a pipeline: all that the driver is given. `signature` stands for the root signature. */
static u64 ld_finished_key(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* description, u64 signature)
{
    const D3D12_SHADER_BYTECODE* const programs[3] = {&description->VS, &description->PS, &description->GS};
    u64 key = ld_finished_hash(&signature, sizeof(signature), LD_HASH_START);
    for (u32 program = 0; program < 3; program++)
    {
        const u64 length = programs[program]->BytecodeLength;
        key = ld_finished_hash(&length, sizeof(length), key);
        if (length)
        {
            key = ld_finished_hash(programs[program]->pShaderBytecode, (size_t)length, key);
        }
    }
    for (u32 element = 0; element < description->InputLayout.NumElements; element++)
    {
        const D3D12_INPUT_ELEMENT_DESC* input = &description->InputLayout.pInputElementDescs[element];
        const u32 numbers[5] = {input->SemanticIndex, (u32)input->Format, input->InputSlot, input->AlignedByteOffset,
                                (u32)input->InputSlotClass};
        key = ld_finished_hash(numbers, sizeof(numbers), key);
    }
    /* Field by field: between them are bytes that mean nothing. */
    const D3D12_BLEND_DESC* blend = &description->BlendState;
    const D3D12_DEPTH_STENCIL_DESC* depth = &description->DepthStencilState;
    for (u32 target = 0; target < 8; target++)
    {
        const D3D12_RENDER_TARGET_BLEND_DESC* one = &blend->RenderTarget[target];
        const u32 numbers[11] = {(u32)one->BlendEnable, (u32)one->LogicOpEnable, (u32)one->SrcBlend, (u32)one->DestBlend,
                                 (u32)one->BlendOp, (u32)one->SrcBlendAlpha, (u32)one->DestBlendAlpha,
                                 (u32)one->BlendOpAlpha, (u32)one->LogicOp, one->RenderTargetWriteMask,
                                 (u32)description->RTVFormats[target]};
        key = ld_finished_hash(numbers, sizeof(numbers), key);
    }
    const u32 depthNumbers[14] = {(u32)depth->DepthEnable, (u32)depth->DepthWriteMask, (u32)depth->DepthFunc,
                                  (u32)depth->StencilEnable, depth->StencilReadMask, depth->StencilWriteMask,
                                  (u32)depth->FrontFace.StencilFailOp, (u32)depth->FrontFace.StencilDepthFailOp,
                                  (u32)depth->FrontFace.StencilPassOp, (u32)depth->FrontFace.StencilFunc,
                                  (u32)depth->BackFace.StencilFailOp, (u32)depth->BackFace.StencilDepthFailOp,
                                  (u32)depth->BackFace.StencilPassOp, (u32)depth->BackFace.StencilFunc};
    const u32 restNumbers[9] = {(u32)blend->AlphaToCoverageEnable, (u32)blend->IndependentBlendEnable,
                                description->SampleMask, (u32)description->PrimitiveTopologyType,
                                description->NumRenderTargets, (u32)description->DSVFormat, description->SampleDesc.Count,
                                description->SampleDesc.Quality, (u32)description->Flags};
    key = ld_finished_hash(depthNumbers, sizeof(depthNumbers), key);
    key = ld_finished_hash(restNumbers, sizeof(restNumbers), key);
    key = ld_finished_hash(&description->RasterizerState, sizeof(description->RasterizerState), key);   /* all of 32 bits */
    return key ? key : 1u;
}

/* Eight bytes at a time: they are tens of kilobytes. */
static u64 ld_finished_check(const void* data, u32 size)
{
    const u8* bytes = (const u8*)data;
    u64 sum = 0x9E3779B97F4A7C15ull ^ size;
    u32 at = 0;
    for (; at + 8u <= size; at += 8u)
    {
        u64 word;
        memcpy(&word, bytes + at, sizeof(word));
        sum = (sum ^ word) * 0x100000001B3ull;
        sum ^= sum >> 31;
    }
    for (; at < size; at++)
    {
        sum = (sum ^ bytes[at]) * 0x100000001B3ull;
    }
    return sum ^ (sum >> 32);
}

static int ld_finished_path(char path[MAX_PATH], u64 key)
{
    const int length = snprintf(path, MAX_PATH, "%s\\S_%016llX.pso", g_ld_shader_disk_dir, (unsigned long long)key);
    return length > 0 && length < MAX_PATH;
}

/* The bytes kept under `key`, to be given to free(), or NULL. */
static void* ld_finished_load(u64 key, u32* size)
{
    char path[MAX_PATH];
    FILE* file = ld_finished_path(path, key) ? fopen(path, "rb") : NULL;
    if (!file)
    {
        return NULL;
    }
    ld_finished_header header;
    void* data = NULL;
    if (fread(&header, sizeof(header), 1, file) == 1 && header.magic == LD_FINISHED_MAGIC &&
        header.version == LD_FINISHED_VERSION && header.key == key && header.size && header.size <= LD_FINISHED_MOST)
    {
        data = malloc(header.size);
        if (data && (fread(data, 1, header.size, file) != header.size ||
                     ld_finished_check(data, header.size) != header.check))
        {
            free(data);
            data = NULL;
        }
        *size = header.size;
    }
    struct _stat64 times;
    const int old = data && _fstat64(_fileno(file), &times) == 0 && _time64(NULL) - times.st_mtime > 24 * 60 * 60;
    fclose(file);
    if (old)
    {
        _utime64(path, NULL);              /* ld_finished_tidy goes by it */
    }
    return data;
}

/* CreateGraphicsPipelineState, with what the driver made of the same pipeline before. *keepAs: 0, or the name to
 * give to ld_finished_keep once whoever waits for the pipeline has it. */
static HRESULT ld_finished_create(D3D12_GRAPHICS_PIPELINE_STATE_DESC* description, u64 signature,
                                  ID3D12PipelineState** pipeline, u64* keepAs)
{
    *keepAs = 0;
    if (ld_finished_on())
    {
        const u64 key = ld_finished_key(description, signature);
        u32 size = 0;
        void* data = ld_finished_load(key, &size);
        if (data)
        {
            description->CachedPSO.pCachedBlob = data;
            description->CachedPSO.CachedBlobSizeInBytes = size;
            const HRESULT result = g.dev->lpVtbl->CreateGraphicsPipelineState(
                g.dev, description, &IID_ID3D12PipelineState, (void**)pipeline);
            memset(&description->CachedPSO, 0, sizeof(description->CachedPSO));
            free(data);
            if (SUCCEEDED(result))
            {
                InterlockedIncrement(&g_ld_finished_used);
                return result;
            }
            InterlockedIncrement(&g_ld_finished_refused);
            *pipeline = NULL;
        }
        *keepAs = key;
    }
    return g.dev->lpVtbl->CreateGraphicsPipelineState(g.dev, description, &IID_ID3D12PipelineState, (void**)pipeline);
}

static void ld_finished_keep(u64 key, ID3D12PipelineState* pipeline)
{
    ID3DBlob* blob = NULL;
    char path[MAX_PATH];
    char temporary[MAX_PATH];
    if (!key || !pipeline || !ld_finished_path(path, key) ||
        FAILED(pipeline->lpVtbl->GetCachedBlob(pipeline, &blob)) || !blob)
    {
        return;
    }
    const void* data = blob->lpVtbl->GetBufferPointer(blob);
    const size_t size = blob->lpVtbl->GetBufferSize(blob);
    const int length = snprintf(temporary, sizeof(temporary), "%s.tmp.%lu.%lu", path,
                                (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId());
    FILE* file = size && size <= LD_FINISHED_MOST && length > 0 && length < (int)sizeof(temporary)
                     ? fopen(temporary, "wb") : NULL;
    if (file)
    {
        const ld_finished_header header = {LD_FINISHED_MAGIC, LD_FINISHED_VERSION, key,
                                           ld_finished_check(data, (u32)size), (u32)size, 0u};
        const int written = fwrite(&header, sizeof(header), 1, file) == 1 && fwrite(data, 1, size, file) == size;
        if (fclose(file) == 0 && written && MoveFileExA(temporary, path, MOVEFILE_REPLACE_EXISTING))
        {
            InterlockedIncrement(&g_ld_finished_kept);
        }
        else
        {
            DeleteFileA(temporary);
        }
    }
    blob->lpVtbl->Release(blob);
}

/* ---------------------------------------------------------------------------
 * The list of the game's own pipelines
 * -----------------------------------------------------------------------*/

typedef void (*ld_pso_there)(void* whose, ID3D12PipelineState* pipeline);
static ID3D12PipelineState* build_pso(
    const char* vs_hlsl, const char* ps_hlsl, const render_state_t* rs,
    const rsx_vertex_layout_plan* masked_layout, int packed_offsets,
    ld_pso_there there, void* whose);

#define LD_KNOWN_MAGIC   0x4E4B444Cu   /* "LDKN" */
#define LD_KNOWN_VERSION 1u
#define LD_KNOWN_MOST    6000u
#define LD_KNOWN_TIDY    4500u         /* with more than these at the start ... */
#define LD_KNOWN_KEPT    3000u         /* ... the ones used last are kept */
#define LD_KNOWN_SLOTS   16384u        /* a power of two, over twice as many */
#define LD_KNOWN_THREADS 4u

typedef struct
{
    u32 magic, version, session, recordBytes;
} ld_known_header;

typedef struct
{
    u32 magic;
    u32 lastUsed;                /* the session it was last asked for in */
    u64 signature;               /* the root signature: ray tracing has one of its own */
    u64 vertexHash, pixelHash;   /* the names of its texts in the shader cache */
    u32 vertexLength, pixelLength;
    render_state_t state;        /* without what makes no difference to the pipeline */
    u32 hasLayout, packed;
    u32 layoutMask, layoutStride, layoutCount;
    u8 layoutAttributes[RSX_DSP_NUM_VERTEX_ATTR];
    u32 check;                   /* of all before */
} ld_known_record;

/* All of a record that says which pipeline it is. */
#define LD_KNOWN_IDENTITY_AT   offsetof(ld_known_record, signature)
#define LD_KNOWN_IDENTITY_SIZE (offsetof(ld_known_record, check) - offsetof(ld_known_record, signature))

/* WAITING -> BUILDING -> READY by one of the threads below. The drawing thread takes one that waits out of their
 * hands (NOT_HERE); the job it starts builds that one and brings it back (READY). */
enum { LD_KNOWN_WAITING, LD_KNOWN_BUILDING, LD_KNOWN_READY, LD_KNOWN_NOT_HERE };

typedef struct
{
    ld_known_record record;
    ID3D12PipelineState* pipeline;
    volatile LONG stage;
    volatile LONG asked;         /* in this session */
    u32 place;                   /* its number in the file */
} ld_known_item;

static struct
{
    int on;                      /* 0 not started, 1 in use, -1 left out */
    ld_known_item* items;
    LONG count;                  /* `lock` */
    u32 slots[LD_KNOWN_SLOTS];   /* item + 1; `lock` */
    SRWLOCK lock;
    SRWLOCK fileLock;
    FILE* file;
    u32 inFile;                  /* `fileLock` */
    u32 session;
    u32 before;                  /* the first ones are of earlier sessions, the one used last first */
    volatile LONG next, built, failed, running, stop;
    volatile LONG others;        /* made with, or without, ray tracing: not for this session */
    u64 begunNs;
    HANDLE threads[LD_KNOWN_THREADS];
} g_ld_known = {0, NULL, 0, {0}, SRWLOCK_INIT, SRWLOCK_INIT};

static u32 ld_known_check(const ld_known_record* record)
{
    const u64 hash = fnv1a(record, (u32)offsetof(ld_known_record, check), LD_HASH_START);
    return (u32)(hash ^ (hash >> 32));
}

static void ld_known_describe(ld_known_record* record, const char* vertexSource, const char* pixelSource,
                              const render_state_t* state, const rsx_vertex_layout_plan* layout, int packedPayload)
{
    memset(record, 0, sizeof(*record));
    record->magic = LD_KNOWN_MAGIC;
    record->signature = g_ld_root_signature_hash;
    record->vertexLength = (u32)strlen(vertexSource);
    record->pixelLength = (u32)strlen(pixelSource);
    record->vertexHash = fnv1a(vertexSource, record->vertexLength, LD_HASH_START);
    record->pixelHash = fnv1a(pixelSource, record->pixelLength, LD_HASH_START);
    record->state = *state;
    /* As apply_render_state reads it. The alpha test is in the text, and so is the picture's scale but for the slope
     * of a depth offset. */
    render_state_t* own = &record->state;
    own->alpha_test_enable = own->alpha_func = own->alpha_ref_raw = own->alpha_ref_format = own->alpha_coverage = 0;
    own->draw_scale_x = 0.0f;
    if (!own->poly_offset_fill)
    {
        own->draw_scale = 0.0f;
        own->poly_offset_scale = own->poly_offset_bias = 0;
    }
    if (!own->blend_enable)
    {
        own->sf_rgb = own->df_rgb = own->sf_a = own->df_a = own->eq_rgb = own->eq_a = 0;
    }
    if (!own->cull_enable)
    {
        own->cull_face = 0;
    }
    if (!own->stencil_enable)
    {
        own->stencil_two_sided = own->s_func = own->s_func_mask = own->s_write_mask = 0;
        own->s_fail = own->s_zfail = own->s_zpass = own->bs_func = own->bs_fail = own->bs_zfail = own->bs_zpass = 0;
    }
    record->packed = packedPayload ? 1u : 0u;
    if (layout)
    {
        record->hasLayout = 1u;
        record->layoutMask = layout->mask;
        record->layoutStride = layout->stride;
        record->layoutCount = layout->count;
        memcpy(record->layoutAttributes, layout->attrs, layout->count);
    }
}

/* The slot of `record`, or the free one where it would go. `lock` is held. */
static u32 ld_known_slot(const ld_known_record* record)
{
    const u8* identity = (const u8*)record + LD_KNOWN_IDENTITY_AT;
    const u64 hash = fnv1a(identity, (u32)LD_KNOWN_IDENTITY_SIZE, LD_HASH_START);
    u32 slot = (u32)(hash ^ (hash >> 29)) & (LD_KNOWN_SLOTS - 1u);
    while (g_ld_known.slots[slot] &&
           memcmp((const u8*)&g_ld_known.items[g_ld_known.slots[slot] - 1u].record + LD_KNOWN_IDENTITY_AT, identity,
                  LD_KNOWN_IDENTITY_SIZE) != 0)
    {
        slot = (slot + 1u) & (LD_KNOWN_SLOTS - 1u);
    }
    return slot;
}

/* A text of the shader cache by its name, to be given to free(). NULL when it is not there or not whole. */
static char* ld_known_text(u32 stage, u64 hash, u32 length)
{
    char path[MAX_PATH];
    if (!length || length > 256u * 1024u || !shader_disk_cache_path(path, stage, hash, length))
    {
        return NULL;
    }
    FILE* file = fopen(path, "rb");
    if (!file)
    {
        return NULL;
    }
    shader_disk_cache_header header;
    char* text = (char*)malloc((size_t)length + 1u);
    int good = text && fread(&header, sizeof(header), 1, file) == 1 && header.magic == SHADER_DISK_CACHE_MAGIC &&
               header.version == SHADER_DISK_CACHE_VERSION && header.stage == stage && header.source_hash == hash &&
               header.source_length == length && fread(text, 1, length, file) == length;
    fclose(file);
    if (good)
    {
        text[length] = '\0';
        good = strlen(text) == length && fnv1a(text, length, LD_HASH_START) == hash;
    }
    if (!good)
    {
        free(text);
        return NULL;
    }
    return text;
}

/* Whoever waits for the item gets it before the files are written. */
static void ld_known_there(void* whose, ID3D12PipelineState* pipeline)
{
    ld_known_item* item = (ld_known_item*)whose;
    item->pipeline = pipeline;
    InterlockedExchange(&item->stage, LD_KNOWN_READY);
    InterlockedIncrement(&g_ld_known.built);
}

static void ld_known_build(ld_known_item* item)
{
    const ld_known_record* record = &item->record;
    /* One made with ray tracing cannot be built without it, nor the other way round. */
    const int fits = record->signature == g_ld_root_signature_hash;
    char* vertexSource = fits ? ld_known_text('V', record->vertexHash, record->vertexLength) : NULL;
    char* pixelSource = vertexSource ? ld_known_text('P', record->pixelHash, record->pixelLength) : NULL;
    ID3D12PipelineState* pipeline = NULL;
    if (pixelSource)
    {
        rsx_vertex_layout_plan layout;
        memset(&layout, 0, sizeof(layout));
        layout.mask = record->layoutMask;
        layout.stride = record->layoutStride;
        layout.count = (u8)record->layoutCount;
        memcpy(layout.attrs, record->layoutAttributes, sizeof(record->layoutAttributes));
        pipeline = build_pso(vertexSource, pixelSource, &record->state, record->hasLayout ? &layout : NULL,
                             (int)record->packed, ld_known_there, item);
    }
    free(vertexSource);
    free(pixelSource);
    if (!pipeline)
    {
        InterlockedExchange(&item->stage, LD_KNOWN_NOT_HERE);
        InterlockedIncrement(fits ? &g_ld_known.failed : &g_ld_known.others);
    }
}

typedef struct
{
    u64 written, size, key;
} ld_finished_file;

static int ld_finished_later(const void* a, const void* b)
{
    const u64 left = ((const ld_finished_file*)a)->written;
    const u64 right = ((const ld_finished_file*)b)->written;
    return left < right ? 1 : left > right ? -1 : 0;
}

/* Other settings, another version of the renderer and other texts leave files behind that nothing asks for again. */
static void ld_finished_tidy(void)
{
    char pattern[MAX_PATH];
    const int length = snprintf(pattern, sizeof(pattern), "%s\\S_*.pso", g_ld_shader_disk_dir);
    if (!ld_finished_on() || length <= 0 || length >= (int)sizeof(pattern))
    {
        return;
    }
    ld_finished_file* files = NULL;
    u32 count = 0, room = 0;
    u64 bytes = 0;
    WIN32_FIND_DATAA found;
    HANDLE search = FindFirstFileA(pattern, &found);
    if (search == INVALID_HANDLE_VALUE)
    {
        return;
    }
    do
    {
        u64 key = 0;
        if (sscanf(found.cFileName, "S_%16llX.pso", (unsigned long long*)&key) != 1)
        {
            continue;
        }
        if (count == room)
        {
            room = room ? room * 2u : 4096u;
            ld_finished_file* more = (ld_finished_file*)realloc(files, room * sizeof(*files));
            if (!more)
            {
                break;
            }
            files = more;
        }
        files[count].written = ((u64)found.ftLastWriteTime.dwHighDateTime << 32) | found.ftLastWriteTime.dwLowDateTime;
        files[count].size = ((u64)found.nFileSizeHigh << 32) | found.nFileSizeLow;
        files[count].key = key;
        bytes += files[count].size;
        count++;
    } while (FindNextFileA(search, &found));
    FindClose(search);
    if (bytes > LD_FINISHED_DISK_MOST)
    {
        qsort(files, count, sizeof(*files), ld_finished_later);
        u64 kept = 0;
        u32 deleted = 0;
        for (u32 number = 0; number < count; number++)
        {
            char path[MAX_PATH];
            kept += files[number].size;
            if (kept > LD_FINISHED_DISK_KEPT && ld_finished_path(path, files[number].key) && DeleteFileA(path))
            {
                deleted++;
            }
        }
        fprintf(stderr, "[known] %u of %u finished pipelines on the disk (%.0f MB) deleted, those not used for longest\n",
                deleted, count, (double)bytes / (1024.0 * 1024.0));
    }
    free(files);
}

static DWORD WINAPI ld_known_thread(LPVOID unused)
{
    (void)unused;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;)
    {
        const u32 number = (u32)InterlockedIncrement(&g_ld_known.next) - 1u;
        if (number >= g_ld_known.before || InterlockedCompareExchange(&g_ld_known.stop, 0, 0))
        {
            break;
        }
        ld_known_item* item = &g_ld_known.items[number];
        if (InterlockedCompareExchange(&item->stage, LD_KNOWN_BUILDING, LD_KNOWN_WAITING) == LD_KNOWN_WAITING)
        {
            ld_known_build(item);
        }
    }
    if (InterlockedDecrement(&g_ld_known.running) == 0)
    {
        fprintf(stderr, "[known] %ld pipelines of earlier sessions built in %.1f s, %ld could not be, %ld are for other "
                "settings; finished ones from the disk: %ld used, %ld refused\n",
                g_ld_known.built, (double)(gcm_perf_now_ns() - g_ld_known.begunNs) / 1e9, g_ld_known.failed,
                g_ld_known.others, g_ld_finished_used, g_ld_finished_refused);
        ld_finished_tidy();
    }
    return 0;
}

static int ld_known_later(const void* a, const void* b)
{
    const ld_known_item* left = (const ld_known_item*)a;
    const ld_known_item* right = (const ld_known_item*)b;
    return left->record.lastUsed < right->record.lastUsed ? 1 : left->record.lastUsed > right->record.lastUsed ? -1
         : left->place < right->place ? -1 : 1;
}

/* The file, or NULL; its header is read, or written anew when it is not there or another version's. */
static FILE* ld_known_open(ld_known_header* header)
{
    char path[MAX_PATH];
    const int length = snprintf(path, sizeof(path), "%s\\pipelines.known", g_ld_shader_disk_dir);
    if (length <= 0 || length >= (int)sizeof(path))
    {
        return NULL;
    }
    FILE* file = fopen(path, "r+b");
    if (file && fread(header, sizeof(*header), 1, file) == 1 && header->magic == LD_KNOWN_MAGIC &&
        header->version == LD_KNOWN_VERSION && header->recordBytes == sizeof(ld_known_record))
    {
        return file;
    }
    if (file)
    {
        fclose(file);
    }
    file = fopen(path, "w+b");
    if (file)
    {
        header->magic = LD_KNOWN_MAGIC;
        header->version = LD_KNOWN_VERSION;
        header->session = 0;
        header->recordBytes = sizeof(ld_known_record);
        fwrite(header, sizeof(*header), 1, file);
    }
    return file;
}

/* Once, when the device, the root signature, the depth buffer and the shader cache are there. */
static void ld_known_start(void)
{
    if (g_ld_known.on)
    {
        return;
    }
    g_ld_known.on = -1;
    const char* setting = getenv("LD_KNOWN");
    if ((setting && *setting == '0') || !shader_disk_cache_prepare())
    {
        return;
    }
    ld_known_header header;
    g_ld_known.items = (ld_known_item*)calloc(LD_KNOWN_MOST, sizeof(ld_known_item));
    FILE* file = g_ld_known.items ? ld_known_open(&header) : NULL;
    if (!file)
    {
        free(g_ld_known.items);
        g_ld_known.items = NULL;
        return;
    }
    ld_known_item* items = g_ld_known.items;
    u32 inFile = 0, count = 0;
    fseek(file, (long)sizeof(header), SEEK_SET);
    while (inFile < LD_KNOWN_MOST && fread(&items[count].record, sizeof(items[count].record), 1, file) == 1)
    {
        ld_known_item* item = &items[count];
        item->place = inFile++;
        if (item->record.magic == LD_KNOWN_MAGIC && item->record.check == ld_known_check(&item->record) &&
            item->record.layoutCount <= RSX_DSP_NUM_VERTEX_ATTR)
        {
            count++;             /* one that was not written whole is passed over */
        }
    }
    memset(&items[count], 0, (size_t)(LD_KNOWN_MOST - count) * sizeof(*items));
    qsort(items, count, sizeof(*items), ld_known_later);
    if (inFile > LD_KNOWN_TIDY)
    {   /* those of other settings and of older versions of the texts pile up */
        if (count > LD_KNOWN_KEPT)
        {
            memset(&items[LD_KNOWN_KEPT], 0, (size_t)(count - LD_KNOWN_KEPT) * sizeof(*items));
            count = LD_KNOWN_KEPT;
        }
        fprintf(stderr, "[known] of %u remembered pipelines the %u used last are kept\n", inFile, count);
        fseek(file, (long)sizeof(header), SEEK_SET);
        for (inFile = 0; inFile < count; inFile++)
        {
            items[inFile].place = inFile;
            fwrite(&items[inFile].record, sizeof(ld_known_record), 1, file);
        }
        fflush(file);
        _chsize_s(_fileno(file), (long long)sizeof(header) + (long long)inFile * (long long)sizeof(ld_known_record));
    }
    for (u32 number = 0; number < count; number++)
    {
        const u32 slot = ld_known_slot(&items[number].record);
        if (g_ld_known.slots[slot])
        {
            items[number].stage = LD_KNOWN_NOT_HERE;       /* there twice */
        }
        else
        {
            g_ld_known.slots[slot] = number + 1u;
        }
    }
    header.session++;
    fseek(file, 0, SEEK_SET);
    fwrite(&header, sizeof(header), 1, file);
    fflush(file);
    g_ld_known.file = file;
    g_ld_known.inFile = inFile;
    g_ld_known.session = header.session;
    g_ld_known.count = (LONG)count;
    g_ld_known.before = count;
    g_ld_known.begunNs = gcm_perf_now_ns();
    g_ld_known.on = 1;
    fprintf(stderr, "[known] session %u: %u pipelines of earlier ones\n", header.session, count);
    g_ld_known.running = LD_KNOWN_THREADS;
    for (u32 thread = 0; thread < LD_KNOWN_THREADS; thread++)
    {
        g_ld_known.threads[thread] = CreateThread(NULL, 0, ld_known_thread, NULL, 0, NULL);
        if (!g_ld_known.threads[thread])
        {
            InterlockedDecrement(&g_ld_known.running);
        }
    }
}

/* The drawing thread needs this pipeline. Its item, or NULL when it is a new one; *ready: the pipeline, with a
 * reference for the caller, when it has been built. */
static ld_known_item* ld_known_ask(const ld_known_record* record, ID3D12PipelineState** ready)
{
    *ready = NULL;
    if (g_ld_known.on != 1)
    {
        return NULL;
    }
    AcquireSRWLockShared(&g_ld_known.lock);
    const u32 stored = g_ld_known.slots[ld_known_slot(record)];
    ReleaseSRWLockShared(&g_ld_known.lock);
    if (!stored)
    {
        return NULL;
    }
    ld_known_item* item = &g_ld_known.items[stored - 1u];
    /* Not begun yet: the job of the one who asks builds it, now. */
    InterlockedCompareExchange(&item->stage, LD_KNOWN_NOT_HERE, LD_KNOWN_WAITING);
    if (InterlockedCompareExchange(&item->stage, 0, 0) == LD_KNOWN_READY)
    {
        item->pipeline->lpVtbl->AddRef(item->pipeline);
        *ready = item->pipeline;
    }
    return item;
}

/* On a job's thread: one of the threads above may be building the item just now. Its pipeline, with a reference for
 * the caller, or NULL: the job builds it. */
static ID3D12PipelineState* ld_known_wait(ld_known_item* item)
{
    if (!item)
    {
        return NULL;
    }
    for (u32 waited = 0; waited < 5000u && InterlockedCompareExchange(&item->stage, 0, 0) == LD_KNOWN_BUILDING; waited++)
    {
        Sleep(1);
    }
    if (InterlockedCompareExchange(&item->stage, 0, 0) != LD_KNOWN_READY)
    {
        return NULL;
    }
    item->pipeline->lpVtbl->AddRef(item->pipeline);
    return item->pipeline;
}

/* On a job's thread, when the draws have `pipeline`: it goes into the list, or is noted there as used in this
 * session. */
static void ld_known_note(ld_known_item* item, const ld_known_record* record, ID3D12PipelineState* pipeline)
{
    if (g_ld_known.on != 1 || !pipeline)
    {
        return;
    }
    if (!item)
    {
        AcquireSRWLockExclusive(&g_ld_known.lock);
        const u32 slot = ld_known_slot(record);
        if (g_ld_known.slots[slot])
        {
            item = &g_ld_known.items[g_ld_known.slots[slot] - 1u];   /* another job was quicker */
        }
        else if (g_ld_known.count < (LONG)LD_KNOWN_MOST)
        {
            item = &g_ld_known.items[g_ld_known.count];
            item->record = *record;
            item->place = UINT32_MAX;
            item->stage = LD_KNOWN_NOT_HERE;
            g_ld_known.count++;
            g_ld_known.slots[slot] = (u32)(item - g_ld_known.items) + 1u;
        }
        ReleaseSRWLockExclusive(&g_ld_known.lock);
        if (!item)
        {
            return;
        }
    }
    if (InterlockedCompareExchange(&item->stage, LD_KNOWN_BUILDING, LD_KNOWN_NOT_HERE) == LD_KNOWN_NOT_HERE)
    {
        pipeline->lpVtbl->AddRef(pipeline);
        item->pipeline = pipeline;
        InterlockedExchange(&item->stage, LD_KNOWN_READY);
    }
    if (InterlockedExchange(&item->asked, 1))
    {
        return;
    }
    AcquireSRWLockExclusive(&g_ld_known.fileLock);
    if (item->place == UINT32_MAX && g_ld_known.inFile < LD_KNOWN_MOST)
    {
        item->place = g_ld_known.inFile++;
    }
    if (item->place != UINT32_MAX)
    {
        item->record.lastUsed = g_ld_known.session;
        item->record.check = ld_known_check(&item->record);
        fseek(g_ld_known.file, (long)(sizeof(ld_known_header) + (size_t)item->place * sizeof(ld_known_record)), SEEK_SET);
        fwrite(&item->record, sizeof(item->record), 1, g_ld_known.file);
        fflush(g_ld_known.file);
    }
    ReleaseSRWLockExclusive(&g_ld_known.fileLock);
}

/* At shutdown, before the device goes; no job runs any more. */
static void ld_known_stop(void)
{
    if (g_ld_known.on != 1)
    {
        return;
    }
    g_ld_known.on = -1;
    InterlockedExchange(&g_ld_known.stop, 1);
    for (u32 thread = 0; thread < LD_KNOWN_THREADS; thread++)
    {
        if (g_ld_known.threads[thread])
        {
            WaitForSingleObject(g_ld_known.threads[thread], INFINITE);
            CloseHandle(g_ld_known.threads[thread]);
        }
    }
    for (LONG number = 0; number < g_ld_known.count; number++)
    {
        if (g_ld_known.items[number].pipeline)
        {
            g_ld_known.items[number].pipeline->lpVtbl->Release(g_ld_known.items[number].pipeline);
        }
    }
    fclose(g_ld_known.file);
}
