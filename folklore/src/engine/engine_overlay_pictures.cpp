/*
 * engine_overlay_pictures.cpp -- see engine_overlay_pictures.h.
 */
#include "engine_overlay_pictures.h"

#ifdef _WIN32

#include <cstring>

namespace
{
    /* Frames the card may be behind: the renderer keeps up to two in flight,
     * and the one being recorded. */
    constexpr int kFramesKept = 4;

    ID3D12Resource* createResource(ID3D12Device* device, D3D12_HEAP_TYPE heapType, const D3D12_RESOURCE_DESC& desc,
                                   D3D12_RESOURCE_STATES state)
    {
        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = heapType;
        ID3D12Resource* resource = nullptr;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                   IID_PPV_ARGS(&resource))))
        {
            return nullptr;
        }
        return resource;
    }
}

void OverlayPictures::start(ID3D12Device* device, ID3D12DescriptorHeap* heap, UINT first, UINT places)
{
    m_device = device;
    m_heap = heap;
    m_descriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    m_freePlaces.clear();
    for (UINT index = 0; index < places; index++)
    {
        m_freePlaces.push_back(first + places - 1u - index);
    }
}

void OverlayPictures::beginFrame(ID3D12GraphicsCommandList* list)
{
    m_list = list;
    size_t kept = 0;
    for (Leaving& leaving : m_leaving)
    {
        if (--leaving.framesLeft > 0)
        {
            m_leaving[kept++] = leaving;
            continue;
        }
        leaving.resource->Release();
        if (leaving.place >= 0)
        {
            m_freePlaces.push_back((UINT)leaving.place);
        }
    }
    m_leaving.resize(kept);
}

ImTextureID OverlayPictures::create(const uint8_t* pixels, int width, int height)
{
    if (!m_device || !m_list || m_freePlaces.empty() || !pixels || width <= 0 || height <= 0 ||
        width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
    {
        return 0;
    }
    D3D12_RESOURCE_DESC textureDesc = {};
    textureDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    textureDesc.Width = (UINT64)width;
    textureDesc.Height = (UINT)height;
    textureDesc.DepthOrArraySize = 1;
    textureDesc.MipLevels = 1;
    textureDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    textureDesc.SampleDesc.Count = 1;
    ID3D12Resource* texture =
        createResource(m_device, D3D12_HEAP_TYPE_DEFAULT, textureDesc, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!texture)
    {
        return 0;
    }

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
    UINT64 uploadBytes = 0;
    m_device->GetCopyableFootprints(&textureDesc, 0, 1, 0, &footprint, nullptr, nullptr, &uploadBytes);
    D3D12_RESOURCE_DESC bufferDesc = {};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width = uploadBytes;
    bufferDesc.Height = 1;
    bufferDesc.DepthOrArraySize = 1;
    bufferDesc.MipLevels = 1;
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* upload =
        createResource(m_device, D3D12_HEAP_TYPE_UPLOAD, bufferDesc, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* mapped = nullptr;
    const D3D12_RANGE nothingRead = {0, 0};
    if (!upload || FAILED(upload->Map(0, &nothingRead, (void**)&mapped)))
    {
        if (upload)
        {
            upload->Release();
        }
        texture->Release();
        return 0;
    }
    for (int row = 0; row < height; row++)
    {
        std::memcpy(mapped + footprint.Offset + (size_t)row * footprint.Footprint.RowPitch,
                    pixels + (size_t)row * (size_t)width * 4u, (size_t)width * 4u);
    }
    upload->Unmap(0, nullptr);

    D3D12_TEXTURE_COPY_LOCATION source = {};
    source.pResource = upload;
    source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    source.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION destination = {};
    destination.pResource = texture;
    destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    m_list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = texture;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    m_list->ResourceBarrier(1, &barrier);
    m_leaving.push_back({upload, -1, kFramesKept});

    Picture picture;
    picture.texture = texture;
    picture.place = m_freePlaces.back();
    m_freePlaces.pop_back();
    D3D12_CPU_DESCRIPTOR_HANDLE descriptor = m_heap->GetCPUDescriptorHandleForHeapStart();
    descriptor.ptr += (SIZE_T)picture.place * m_descriptorSize;
    m_device->CreateShaderResourceView(texture, nullptr, descriptor);
    picture.name = (ImTextureID)(m_heap->GetGPUDescriptorHandleForHeapStart().ptr +
                                 (UINT64)picture.place * m_descriptorSize);
    m_pictures.push_back(picture);
    return picture.name;
}

void OverlayPictures::release(ImTextureID name)
{
    for (size_t index = 0; index < m_pictures.size(); index++)
    {
        if (m_pictures[index].name == name)
        {
            m_leaving.push_back({m_pictures[index].texture, (int)m_pictures[index].place, kFramesKept});
            m_pictures[index] = m_pictures.back();
            m_pictures.pop_back();
            return;
        }
    }
}

#endif /* _WIN32 */
