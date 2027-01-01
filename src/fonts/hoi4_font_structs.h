#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

struct ID3D11ShaderResourceView;
struct ID3D11SamplerState;

namespace hvf::engine {

// Synthetic negative texture handles returned to CTextureHandler::GetTexture.
// Real HOI4 texture handles are always >= 0 (or -1 for invalid).
constexpr int32_t kSyntheticHandleBase = -0x10000;

constexpr size_t kOffsetFontName          = 0x10;   // MSVC SSO std::string
constexpr size_t kOffsetFontGraphics      = 0x48;   // CGraphics*
constexpr size_t kOffsetGraphicsTexHnd    = 0x170;  // CTextureHandler*
constexpr size_t kOffsetFontColor         = 0x58;   // uint32_t (A<<24|R<<16|G<<8|B)
constexpr size_t kOffsetFontSetsData      = 0xE8;   // FontSet*
constexpr size_t kOffsetFontSetsCount     = 0xF4;   // int32_t
constexpr size_t kOffsetFontActiveSetIdx  = 0x100;  // int32_t
constexpr size_t kOffsetFontLruCache      = 0x3118; // 40 slots, stride 0x20
constexpr size_t kFontLruSlotCount        = 0x28;
constexpr size_t kFontLruSlotStride       = 0x20;

constexpr size_t kFontSetStride           = 0x50;
constexpr size_t kFontSetTableOffset      = 0x00;   // GlyphTable*
constexpr size_t kFontSetTexturesData     = 0x08;   // STexture*
constexpr size_t kFontSetTexturesCount    = 0x14;   // int32_t

constexpr size_t kGlyphTableLineHeight    = 0xC00;  // int32_t
constexpr size_t kGlyphTableBase          = 0xC04;  // int32_t

// Exact ABI layout of CBitmapFont::SCharacter (0x38 = 56 bytes).
struct SCharacter {
    int32_t page_index;   // +0x00
    int32_t x;            // +0x04
    int32_t y;            // +0x08
    int32_t width;        // +0x0C
    int32_t height;       // +0x10 (0 => whitespace / word-break in LayoutTextCore)
    int32_t xoffset;      // +0x14
    int32_t yoffset;      // +0x18
    int32_t xadvance;     // +0x1C
    void*   kern_data;    // +0x20
    int32_t kern_cap;     // +0x28
    int32_t kern_count;   // +0x2C
    void*   kern_alloc;   // +0x30
};
static_assert(sizeof(SCharacter) == 0x38, "SCharacter size mismatch");

// Exact ABI layout of CBitmapFont::STexture (0x0C = 12 bytes).
struct STexture {
    int32_t tex_handle;   // +0x00
    int32_t width;        // +0x04
    int32_t height;       // +0x08
};
static_assert(sizeof(STexture) == 0x0C, "STexture size mismatch");

// Exact ABI layout of HOI4's DX11 GfxTexture object (0x58 bytes).
// Read by GfxSetTexture (0x1424A2020) and GfxGetTexDesc (0x1424A0D50).
struct GfxTextureDX11 {
    ID3D11ShaderResourceView* srv;   // +0x00
    uint64_t pad_08;                 // +0x08
    uint64_t pad_10;                 // +0x10
    void*    redirect;               // +0x18 (must be nullptr)
    uint64_t pad_20;                 // +0x20
    uint64_t ref_count;              // +0x28
    uint32_t pad_30;                 // +0x30
    uint32_t pad_34;                 // +0x34
    uint32_t width;                  // +0x38
    uint32_t height;                 // +0x3C
    uint64_t pad_40;                 // +0x40
    uint64_t pad_48;                 // +0x48
    uint64_t pad_50;                 // +0x50
};
static_assert(sizeof(GfxTextureDX11) == 0x58, "GfxTextureDX11 size mismatch");

// Exact ABI layout of HOI4's DX11 sampler wrapper read by DX11_SetTex (0x1424A2020).
struct GfxSamplerDX11 {
    ID3D11SamplerState* state; // +0x00 (passed directly to PSSetSamplers(slot, 1, &state))
    uint64_t pad_08;           // +0x08
    uint32_t slot;             // +0x10 (slot index read at [rbx+10h])
    uint32_t pad_14;           // +0x14
};
static_assert(offsetof(GfxSamplerDX11, state) == 0x00, "GfxSamplerDX11::state offset");
static_assert(offsetof(GfxSamplerDX11, slot)  == 0x10, "GfxSamplerDX11::slot offset");

inline std::string ReadMsvcString(const void* addr) {
    if (!addr) return {};
    const auto* raw = reinterpret_cast<const uint8_t*>(addr);
    uint64_t size = 0;
    uint64_t cap = 0;
    std::memcpy(&size, raw + 0x10, sizeof(size));
    std::memcpy(&cap,  raw + 0x18, sizeof(cap));
    if (size == 0 || size > 256 || cap < size || cap > 4096) {
        return {};
    }
    const char* data = nullptr;
    if (cap >= 16) {
        std::memcpy(&data, raw, sizeof(data));
    } else {
        data = reinterpret_cast<const char*>(raw);
    }
    if (!data) return {};
    return std::string(data, static_cast<size_t>(size));
}

inline uint8_t* GetActiveFontSet(void* font_ptr) {
    if (!font_ptr) return nullptr;
    auto* base = reinterpret_cast<uint8_t*>(font_ptr);
    uint8_t* sets_data = nullptr;
    int32_t sets_count = 0;
    int32_t active_idx = 0;
    std::memcpy(&sets_data,  base + kOffsetFontSetsData,     sizeof(sets_data));
    std::memcpy(&sets_count, base + kOffsetFontSetsCount,    sizeof(sets_count));
    std::memcpy(&active_idx, base + kOffsetFontActiveSetIdx, sizeof(active_idx));
    if (!sets_data || sets_count <= 0 || active_idx < 0 || active_idx >= sets_count) {
        return nullptr;
    }
    return sets_data + static_cast<size_t>(active_idx) * kFontSetStride;
}

inline void InvalidateFontLruCache(void* font_ptr) {
    if (!font_ptr) return;
    auto* slot = reinterpret_cast<uint8_t*>(font_ptr) + kOffsetFontLruCache;
    for (size_t i = 0; i < kFontLruSlotCount; ++i) {
        int32_t zero = 0;
        std::memcpy(slot, &zero, sizeof(zero));
        slot += kFontLruSlotStride;
    }
}

} // namespace hvf::engine
