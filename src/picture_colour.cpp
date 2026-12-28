#include "picture_colour.h"

#include "bs_extraction.h"  // the readback fence
#include "f4se/NiTextures.h"

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <unordered_map>

using Microsoft::WRL::ComPtr;
using PictureColour::State;

namespace {
constexpr uint64_t kWaitLimitMs = 10000;

struct Entry {
    State state = State::Waiting;
    LevelColour::Grid grid = {};
    // On its way to the CPU; gone once read.
    ComPtr<ID3D11Texture2D> staging;
    LevelColour::Kind kind = LevelColour::Kind::Unknown;
    uint32_t w = 0, h = 0;
    uint64_t since = 0;  // milliseconds
    uint64_t ticket = 0;

    bool Begin(ID3D11Texture2D* source, ID3D11Device* device) {
        D3D11_TEXTURE2D_DESC d = {};
        source->GetDesc(&d);
        kind = LevelColour::KindOf((uint32_t)d.Format);
        uint32_t level = 0;
        if (kind == LevelColour::Kind::Unknown || d.SampleDesc.Count > 1 ||
            !LevelColour::Level(kind, d.Width, d.Height, d.MipLevels, level)) return false;
        w = (std::max)(d.Width >> level, 1u);
        h = (std::max)(d.Height >> level, 1u);
        D3D11_TEXTURE2D_DESC s = {};
        s.Width = w;
        s.Height = h;
        s.MipLevels = s.ArraySize = 1;
        s.Format = d.Format;
        s.SampleDesc.Count = 1;
        s.Usage = D3D11_USAGE_STAGING;
        s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11DeviceContext> ctx;
        device->GetImmediateContext(&ctx);
        if (!ctx || FAILED(device->CreateTexture2D(&s, nullptr, &staging)) || !staging) return false;
        ctx->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, source, level, nullptr);
        ticket = BsExtraction::ReadbackFenceTicket(device);
        since = GetTickCount64();
        return true;
    }

    State Read(ID3D11Device* device) {
        const State later = GetTickCount64() - since > kWaitLimitMs ? State::Unreadable : State::Waiting;
        if (!BsExtraction::ReadbackFenceReached(device, ticket)) return later;
        ComPtr<ID3D11DeviceContext> ctx;
        device->GetImmediateContext(&ctx);
        if (!ctx) return State::Unreadable;
        D3D11_MAPPED_SUBRESOURCE ms = {};
        const HRESULT hr = ctx->Map(staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &ms);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return later;
        if (FAILED(hr)) return State::Unreadable;
        LevelColour::Sample(kind, w, h, static_cast<const uint8_t*>(ms.pData), ms.RowPitch, grid);
        ctx->Unmap(staging.Get(), 0);
        return State::Ready;
    }
};
std::unordered_map<uint64_t, Entry> g_pictures;

bool NameAndTexture(NiTexture* tex, uint64_t* nameHash, ID3D11Resource** resource) {
    __try {
        const char* name = tex->name.c_str();
        uint64_t h = 0xCBF29CE484222325ULL;
        for (int i = 0; name && name[i] && i < 512; ++i) h = (h ^ (uint8_t)name[i]) * 0x100000001B3ULL;
        *nameHash = name && name[0] ? h : 0;
        *resource = tex->rendererData ? tex->rendererData->resource : nullptr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
}  // namespace

State PictureColour::Of(NiTexture* picture, ID3D11Device* device, const LevelColour::Grid** grid) {
    *grid = nullptr;
    uint64_t name = 0;
    ID3D11Resource* resource = nullptr;
    if (!picture || !device || !NameAndTexture(picture, &name, &resource) || name == 0 || !resource) return State::Unreadable;
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&tex)))) return State::Unreadable;
    D3D11_TEXTURE2D_DESC d = {};
    tex->GetDesc(&d);
    // By file name and format, not by size: the same file in another size has the same colour.
    const auto [it, isNew] = g_pictures.try_emplace(name ^ (uint64_t)d.Format * 0x9E3779B97F4A7C15ULL);
    Entry& e = it->second;
    if (isNew) {
        if (!e.Begin(tex.Get(), device)) e.state = State::Unreadable;
    } else if (e.state == State::Waiting) {
        e.state = e.Read(device);
    }
    if (e.state != State::Waiting) e.staging.Reset();
    if (e.state == State::Ready) *grid = &e.grid;
    return e.state;
}
