#pragma once

#include "fonts/hoi4_font_structs.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D11ShaderResourceView;

namespace hvf::engine {

struct AtlasStats {
    int32_t width = 0;
    int32_t height = 0;
    size_t glyph_count = 0;
    int32_t used_rows = 0;
    bool gpu_ready = false;
    bool mipmapped = false;
};

class AtlasPage {
public:
    AtlasPage(int32_t width, int32_t height, int32_t synthetic_handle,
              bool mipmapped = false, int32_t pad = 1, int32_t pack_align = 1);
    ~AtlasPage();

    AtlasPage(const AtlasPage&) = delete;
    AtlasPage& operator=(const AtlasPage&) = delete;

    int32_t Width() const { return width_; }
    int32_t Height() const { return height_; }
    int32_t SyntheticHandle() const { return synthetic_handle_; }
    bool IsMipmapped() const { return mipmapped_; }
    const GfxTextureDX11* GfxTexPtr() const {
        return &fake_gfx_tex_[active_tex_idx_.load(std::memory_order_acquire)];
    }

    // CPU-only shelf packing (safe from any thread). Adds padded transparent border gutter.
    // Returns false when the atlas page is full.
    bool Pack(const uint8_t* rgba, int32_t gw, int32_t gh, int32_t& out_x, int32_t& out_y,
              uint8_t border_rgb = 0);

    // Resets packer without clearing CPU pixels or scheduling a full GPU upload.
    void Clear();

    // Resizes the atlas and alternates the GfxTextureDX11 slot so stale pointer caches rebind.
    void Resize(int32_t new_width, int32_t new_height, int32_t new_pad, int32_t new_pack_align);

    // Updates an existing atlas slot in-place (preserving baked UV coordinates for 3D map names).
    // Clears the slot + border gutter, then center-blits or aspect-preserving bilinear-downsamples.
    void UpdateInPlace(int32_t slot_x, int32_t slot_y, int32_t slot_w, int32_t slot_h,
                       const uint8_t* rgba, int32_t gw, int32_t gh, uint8_t border_rgb = 0);

    // Render-thread only: lock-free fast return when GPU texture exists and no dirty rects pending.
    GfxTextureDX11* EnsureGpuAndFlush(ID3D11Device* device, ID3D11DeviceContext* context);

    void ReleaseGpu();
    AtlasStats GetStats() const;

private:
    struct DirtyRect {
        int32_t x = 0;
        int32_t y = 0;
        int32_t w = 0;
        int32_t h = 0;
    };

    int32_t width_;
    int32_t height_;
    const int32_t synthetic_handle_;
    bool mipmapped_ = false;
    int32_t pad_ = 1;
    int32_t pack_align_ = 1;

    mutable std::mutex mutex_;
    std::vector<uint8_t> cpu_pixels_;
    int32_t cur_x_ = 1;
    int32_t cur_y_ = 1;
    int32_t shelf_h_ = 0;
    size_t glyph_count_ = 0;
    bool full_upload_needed_ = true;
    std::vector<DirtyRect> dirty_rects_;

    std::atomic<bool> gpu_ready_{ false };
    std::atomic<bool> has_dirty_{ true };
    ID3D11Texture2D* tex_ = nullptr;
    ID3D11ShaderResourceView* srv_ = nullptr;
    GfxTextureDX11 fake_gfx_tex_[2]{};
    std::atomic<int> active_tex_idx_{ 0 };
};

} // namespace hvf::engine
