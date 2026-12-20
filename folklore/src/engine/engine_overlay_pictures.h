/*
 * engine_overlay_pictures.h -- pictures for what the port draws over the game.
 *
 * ImGui's DX12 backend brings its own font texture and nothing else. These are
 * pictures read while the game runs (the saves' own, engine_save_dialog.cpp):
 * each is a texture with a place in the overlay's descriptor heap, filled by
 * the frame's own command list, and let go once the card is done with it.
 * For the present thread only.
 */
#pragma once

#ifdef _WIN32

#include <cstdint>
#include <vector>

#include <d3d12.h>

#include "imgui.h"

class OverlayPictures
{
public:
    /* The places pictures may take: `places` descriptors of `heap`, from
     * number `first`. */
    void start(ID3D12Device* device, ID3D12DescriptorHeap* heap, UINT first, UINT places);

    /* Once for every frame, drawn over or not: lets go of what the card has
     * finished with. `list` is the frame's. */
    void beginFrame(ID3D12GraphicsCommandList* list);

    /* A picture of `width` x `height` RGBA pixels, good from this frame on; 0
     * when there is no room for it. */
    ImTextureID create(const uint8_t* pixels, int width, int height);

    /* The picture is not drawn any more from this frame on. */
    void release(ImTextureID picture);

private:
    struct Picture
    {
        ID3D12Resource* texture = nullptr;
        UINT place = 0;
        ImTextureID name = 0;
    };

    /* Something the card may still be reading. */
    struct Leaving
    {
        ID3D12Resource* resource = nullptr;
        int place = -1;         /* a place that is free again after it, or -1 */
        int framesLeft = 0;
    };

    ID3D12Device* m_device = nullptr;
    ID3D12DescriptorHeap* m_heap = nullptr;
    ID3D12GraphicsCommandList* m_list = nullptr;
    UINT m_descriptorSize = 0;
    std::vector<UINT> m_freePlaces;
    std::vector<Picture> m_pictures;
    std::vector<Leaving> m_leaving;
};

#endif /* _WIN32 */
