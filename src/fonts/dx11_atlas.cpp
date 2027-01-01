#include "fonts/dx11_atlas.h"
#include "core/log.h"

#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace hvf::engine {

namespace {
inline int32_t AlignUp(int32_t v, int32_t a) {
    return (a <= 1) ? v : ((v + a - 1) & ~(a - 1));
}

inline void FillBorderSpan(uint8_t* dst, int32_t pixel_count, uint8_t border_rgb) {
    if (pixel_count <= 0) return;
    if (border_rgb == 0) {
        std::memset(dst, 0, static_cast<size_t>(pixel_count) * 4);
    } else {
        for (int32_t i = 0; i < pixel_count; ++i) {
            dst[i * 4 + 0] = border_rgb;
            dst[i * 4 + 1] = border_rgb;
            dst[i * 4 + 2] = border_rgb;
            dst[i * 4 + 3] = 0;
        }
    }
}
} // namespace

AtlasPage::AtlasPage(int32_t width, int32_t height, int32_t synthetic_handle,
                     bool mipmapped, int32_t pad, int32_t pack_align)
    : width_(width), height_(height), synthetic_handle_(synthetic_handle),
      mipmapped_(mipmapped), pad_(std::max(1, pad)),
      pack_align_(pack_align >= 2 ? 2 : 1) {
    cur_x_ = AlignUp(pad_, pack_align_);
    cur_y_ = AlignUp(pad_, pack_align_);
    for (int i = 0; i < 2; ++i) {
        std::memset(&fake_gfx_tex_[i], 0, sizeof(fake_gfx_tex_[i]));
        fake_gfx_tex_[i].width = static_cast<uint32_t>(width_);
        fake_gfx_tex_[i].height = static_cast<uint32_t>(height_);
        fake_gfx_tex_[i].ref_count = 1;
    }
}

AtlasPage::~AtlasPage() {
    ReleaseGpu();
}

bool AtlasPage::Pack(const uint8_t* rgba, int32_t gw, int32_t gh, int32_t& out_x, int32_t& out_y,
                     uint8_t border_rgb) {
    if (!rgba || gw <= 0 || gh <= 0) {
        return false;
    }
    if (gw + pad_ * 2 > width_ || gh + pad_ * 2 > height_) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (cpu_pixels_.empty()) {
        cpu_pixels_.assign(static_cast<size_t>(width_) * static_cast<size_t>(height_) * 4, 0);
    }

    if (cur_x_ + gw + pad_ > width_) {
        cur_x_ = AlignUp(pad_, pack_align_);
        cur_y_ = AlignUp(cur_y_ + shelf_h_ + pad_, pack_align_);
        shelf_h_ = 0;
    }
    if (cur_y_ + gh + pad_ > height_) {
        return false; // page full
    }

    out_x = cur_x_;
    out_y = cur_y_;
    cur_x_ = AlignUp(cur_x_ + gw + pad_, pack_align_);
    if (gh > shelf_h_) {
        shelf_h_ = gh;
    }

    const size_t dst_stride = static_cast<size_t>(width_) * 4;
    const size_t src_stride = static_cast<size_t>(gw) * 4;

    // Clear transparent border gutter around the glyph rect (alpha=0) so reused atlas
    // space never bleeds and mipmap box filters avoid dark halo fringing.
    const int32_t border = std::max(1, pad_ / 2);
    const int32_t x0 = std::max(0, out_x - border);
    const int32_t y0 = std::max(0, out_y - border);
    const int32_t x1 = std::min(width_, out_x + gw + border);
    const int32_t y1 = std::min(height_, out_y + gh + border);
    const int32_t span_w = x1 - x0;
    for (int32_t y = y0; y < out_y; ++y) {
        FillBorderSpan(cpu_pixels_.data() + static_cast<size_t>(y) * dst_stride + static_cast<size_t>(x0) * 4,
                       span_w, border_rgb);
    }
    for (int32_t y = out_y + gh; y < y1; ++y) {
        FillBorderSpan(cpu_pixels_.data() + static_cast<size_t>(y) * dst_stride + static_cast<size_t>(x0) * 4,
                       span_w, border_rgb);
    }
    for (int32_t row = 0; row < gh; ++row) {
        uint8_t* row_ptr = cpu_pixels_.data() + static_cast<size_t>(out_y + row) * dst_stride;
        FillBorderSpan(row_ptr + static_cast<size_t>(x0) * 4, out_x - x0, border_rgb);
        FillBorderSpan(row_ptr + static_cast<size_t>(out_x + gw) * 4, x1 - (out_x + gw), border_rgb);
        std::memcpy(row_ptr + static_cast<size_t>(out_x) * 4, rgba + static_cast<size_t>(row) * src_stride, src_stride);
    }

    ++glyph_count_;
    if (!full_upload_needed_) {
        dirty_rects_.push_back({ x0, y0, x1 - x0, y1 - y0 });
    }
    has_dirty_.store(true, std::memory_order_release);
    return true;
}

void AtlasPage::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    // O(1) clear: do NOT memset cpu_pixels_ or force a full GPU re-upload.
    // Newly packed glyphs clear their own border gutter and upload tiny dirty rects.
    cur_x_ = AlignUp(pad_, pack_align_);
    cur_y_ = AlignUp(pad_, pack_align_);
    shelf_h_ = 0;
    glyph_count_ = 0;
    dirty_rects_.clear();
    if (tex_ && srv_) {
        full_upload_needed_ = false;
        has_dirty_.store(false, std::memory_order_release);
    }
}

void AtlasPage::Resize(int32_t new_width, int32_t new_height, int32_t new_pad, int32_t new_pack_align) {
    std::lock_guard<std::mutex> lock(mutex_);
    gpu_ready_.store(false, std::memory_order_release);
    has_dirty_.store(true, std::memory_order_release);
    if (srv_) {
        srv_->Release();
        srv_ = nullptr;
    }
    if (tex_) {
        tex_->Release();
        tex_ = nullptr;
    }

    const int next_idx = active_tex_idx_.load(std::memory_order_relaxed) ^ 1;
    width_ = new_width;
    height_ = new_height;
    pad_ = std::max(1, new_pad);
    pack_align_ = (new_pack_align >= 2) ? 2 : 1;
    cpu_pixels_.clear();
    dirty_rects_.clear();
    cur_x_ = AlignUp(pad_, pack_align_);
    cur_y_ = AlignUp(pad_, pack_align_);
    shelf_h_ = 0;
    glyph_count_ = 0;
    full_upload_needed_ = true;

    std::memset(&fake_gfx_tex_[next_idx], 0, sizeof(fake_gfx_tex_[next_idx]));
    fake_gfx_tex_[next_idx].width = static_cast<uint32_t>(width_);
    fake_gfx_tex_[next_idx].height = static_cast<uint32_t>(height_);
    fake_gfx_tex_[next_idx].ref_count = 1;
    active_tex_idx_.store(next_idx, std::memory_order_release);
}

void AtlasPage::UpdateInPlace(int32_t slot_x, int32_t slot_y, int32_t slot_w, int32_t slot_h,
                              const uint8_t* rgba, int32_t gw, int32_t gh, uint8_t border_rgb) {
    if (slot_w <= 0 || slot_h <= 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (cpu_pixels_.empty()) {
        cpu_pixels_.assign(static_cast<size_t>(width_) * static_cast<size_t>(height_) * 4, 0);
    }

    const int32_t sx0 = std::clamp(slot_x, 0, width_);
    const int32_t sy0 = std::clamp(slot_y, 0, height_);
    const int32_t sx1 = std::clamp(slot_x + slot_w, 0, width_);
    const int32_t sy1 = std::clamp(slot_y + slot_h, 0, height_);
    const int32_t sw = sx1 - sx0;
    const int32_t sh = sy1 - sy0;
    if (sw <= 0 || sh <= 0) {
        return;
    }

    const int32_t border = std::max(1, pad_ / 2);
    const int32_t x0 = std::max(0, sx0 - border);
    const int32_t y0 = std::max(0, sy0 - border);
    const int32_t x1 = std::min(width_, sx1 + border);
    const int32_t y1 = std::min(height_, sy1 + border);
    const size_t dst_stride = static_cast<size_t>(width_) * 4;
    const int32_t clear_w = x1 - x0;

    for (int32_t y = y0; y < y1; ++y) {
        FillBorderSpan(cpu_pixels_.data() + static_cast<size_t>(y) * dst_stride + static_cast<size_t>(x0) * 4,
                       clear_w, border_rgb);
    }

    if (rgba && gw > 0 && gh > 0) {
        if (gw <= sw && gh <= sh) {
            const int32_t ox = sx0 + (sw - gw) / 2;
            const int32_t oy = sy0 + (sh - gh) / 2;
            const size_t src_stride = static_cast<size_t>(gw) * 4;
            for (int32_t row = 0; row < gh; ++row) {
                uint8_t* dst = cpu_pixels_.data() + static_cast<size_t>(oy + row) * dst_stride + static_cast<size_t>(ox) * 4;
                std::memcpy(dst, rgba + static_cast<size_t>(row) * src_stride, src_stride);
            }
        } else {
            // Aspect-preserving bilinear downsample to fit inside the baked UV slot
            const float scale = std::min(static_cast<float>(sw) / static_cast<float>(gw),
                                         static_cast<float>(sh) / static_cast<float>(gh));
            const int32_t dw = std::clamp(static_cast<int32_t>(std::lround(gw * scale)), 1, sw);
            const int32_t dh = std::clamp(static_cast<int32_t>(std::lround(gh * scale)), 1, sh);
            const int32_t ox = sx0 + (sw - dw) / 2;
            const int32_t oy = sy0 + (sh - dh) / 2;

            for (int32_t dy = 0; dy < dh; ++dy) {
                const float fy = ((static_cast<float>(dy) + 0.5f) * static_cast<float>(gh) / static_cast<float>(dh)) - 0.5f;
                const int32_t y_lo = std::clamp(static_cast<int32_t>(std::floor(fy)), 0, gh - 1);
                const int32_t y_hi = std::min(y_lo + 1, gh - 1);
                const float wy = std::clamp(fy - static_cast<float>(y_lo), 0.0f, 1.0f);

                uint8_t* dst_row = cpu_pixels_.data() + static_cast<size_t>(oy + dy) * dst_stride + static_cast<size_t>(ox) * 4;
                for (int32_t dx = 0; dx < dw; ++dx) {
                    const float fx = ((static_cast<float>(dx) + 0.5f) * static_cast<float>(gw) / static_cast<float>(dw)) - 0.5f;
                    const int32_t x_lo = std::clamp(static_cast<int32_t>(std::floor(fx)), 0, gw - 1);
                    const int32_t x_hi = std::min(x_lo + 1, gw - 1);
                    const float wx = std::clamp(fx - static_cast<float>(x_lo), 0.0f, 1.0f);

                    const uint8_t* p00 = rgba + (static_cast<size_t>(y_lo) * gw + x_lo) * 4;
                    const uint8_t* p10 = rgba + (static_cast<size_t>(y_lo) * gw + x_hi) * 4;
                    const uint8_t* p01 = rgba + (static_cast<size_t>(y_hi) * gw + x_lo) * 4;
                    const uint8_t* p11 = rgba + (static_cast<size_t>(y_hi) * gw + x_hi) * 4;

                    const float w00 = (1.0f - wx) * (1.0f - wy);
                    const float w10 = wx * (1.0f - wy);
                    const float w01 = (1.0f - wx) * wy;
                    const float w11 = wx * wy;

                    for (int c = 0; c < 4; ++c) {
                        const float v = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
                        dst_row[static_cast<size_t>(dx) * 4 + c] = static_cast<uint8_t>(std::clamp(std::lround(v), 0L, 255L));
                    }
                }
            }
        }
    }

    if (!full_upload_needed_) {
        dirty_rects_.push_back({ x0, y0, x1 - x0, y1 - y0 });
    }
    has_dirty_.store(true, std::memory_order_release);
}

GfxTextureDX11* AtlasPage::EnsureGpuAndFlush(ID3D11Device* device, ID3D11DeviceContext* context) {
    const int fast_idx = active_tex_idx_.load(std::memory_order_acquire);
    if (gpu_ready_.load(std::memory_order_acquire) &&
        !has_dirty_.load(std::memory_order_acquire)) {
        return &fake_gfx_tex_[fast_idx];
    }

    if (!device || !context) {
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    GfxTextureDX11& active_tex = fake_gfx_tex_[active_tex_idx_.load(std::memory_order_relaxed)];
    if (cpu_pixels_.empty()) {
        cpu_pixels_.assign(static_cast<size_t>(width_) * static_cast<size_t>(height_) * 4, 0);
    }

    if (!tex_ || !srv_) {
        HRESULT hr = E_FAIL;
        if (mipmapped_) {
            D3D11_TEXTURE2D_DESC desc = {};
            desc.Width = static_cast<UINT>(width_);
            desc.Height = static_cast<UINT>(height_);
            desc.MipLevels = 0; // full mipmap chain
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.SampleDesc.Quality = 0;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            desc.CPUAccessFlags = 0;
            desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;

            // IMPORTANT: pInitialData MUST be nullptr when MipLevels == 0.
            hr = device->CreateTexture2D(&desc, nullptr, &tex_);
            if (SUCCEEDED(hr) && tex_) {
                D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
                srv_desc.Format = desc.Format;
                srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                srv_desc.Texture2D.MostDetailedMip = 0;
                srv_desc.Texture2D.MipLevels = static_cast<UINT>(-1);

                hr = device->CreateShaderResourceView(tex_, &srv_desc, &srv_);
                if (FAILED(hr) || !srv_) {
                    tex_->Release();
                    tex_ = nullptr;
                }
            }
            if (FAILED(hr) || !tex_ || !srv_) {
                log::Warnf("Mipmapped atlas %dx%d creation failed (0x%08lX); falling back to MipLevels=1",
                           width_, height_, static_cast<unsigned long>(hr));
                mipmapped_ = false;
            } else {
                context->UpdateSubresource(
                    tex_, 0, nullptr, cpu_pixels_.data(), static_cast<UINT>(width_ * 4), 0);
                context->GenerateMips(srv_);
            }
        }

        if (!tex_ || !srv_) {
            D3D11_TEXTURE2D_DESC desc = {};
            desc.Width = static_cast<UINT>(width_);
            desc.Height = static_cast<UINT>(height_);
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.SampleDesc.Quality = 0;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.CPUAccessFlags = 0;
            desc.MiscFlags = 0;

            D3D11_SUBRESOURCE_DATA init_data = {};
            init_data.pSysMem = cpu_pixels_.data();
            init_data.SysMemPitch = static_cast<UINT>(width_ * 4);

            hr = device->CreateTexture2D(&desc, &init_data, &tex_);
            if (FAILED(hr) || !tex_) {
                log::Errorf("AtlasPage CreateTexture2D(%dx%d) failed: 0x%08lX",
                            width_, height_, static_cast<unsigned long>(hr));
                return nullptr;
            }

            D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
            srv_desc.Format = desc.Format;
            srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            srv_desc.Texture2D.MostDetailedMip = 0;
            srv_desc.Texture2D.MipLevels = 1;

            hr = device->CreateShaderResourceView(tex_, &srv_desc, &srv_);
            if (FAILED(hr) || !srv_) {
                log::Errorf("AtlasPage CreateShaderResourceView failed: 0x%08lX",
                            static_cast<unsigned long>(hr));
                tex_->Release();
                tex_ = nullptr;
                return nullptr;
            }
        }

        active_tex.srv = srv_;
        active_tex.redirect = nullptr;
        active_tex.width = static_cast<uint32_t>(width_);
        active_tex.height = static_cast<uint32_t>(height_);
        active_tex.ref_count = 1;

        dirty_rects_.clear();
        full_upload_needed_ = false;
        gpu_ready_.store(true, std::memory_order_release);
        has_dirty_.store(false, std::memory_order_release);
        log::Infof("Created DX11 font atlas %dx%d (handle=%d, mipmaps=%d)",
                   width_, height_, synthetic_handle_, mipmapped_ ? 1 : 0);
        return &active_tex;
    }

    bool updated_mip0 = false;
    if (full_upload_needed_) {
        context->UpdateSubresource(
            tex_, 0, nullptr, cpu_pixels_.data(), static_cast<UINT>(width_ * 4), 0);
        dirty_rects_.clear();
        full_upload_needed_ = false;
        updated_mip0 = true;
    } else if (!dirty_rects_.empty()) {
        const size_t row_pitch = static_cast<size_t>(width_) * 4;
        if (dirty_rects_.size() > 16) {
            int32_t min_x = width_;
            int32_t min_y = height_;
            int32_t max_x = 0;
            int32_t max_y = 0;
            for (const auto& r : dirty_rects_) {
                min_x = std::min(min_x, r.x);
                min_y = std::min(min_y, r.y);
                max_x = std::max(max_x, r.x + r.w);
                max_y = std::max(max_y, r.y + r.h);
            }
            min_x = std::clamp(min_x, 0, width_);
            min_y = std::clamp(min_y, 0, height_);
            max_x = std::clamp(max_x, 0, width_);
            max_y = std::clamp(max_y, 0, height_);
            if (min_x < max_x && min_y < max_y) {
                D3D11_BOX box = {};
                box.left = static_cast<UINT>(min_x);
                box.top = static_cast<UINT>(min_y);
                box.right = static_cast<UINT>(max_x);
                box.bottom = static_cast<UINT>(max_y);
                box.front = 0;
                box.back = 1;
                const uint8_t* src = cpu_pixels_.data() + static_cast<size_t>(min_y) * row_pitch + static_cast<size_t>(min_x) * 4;
                context->UpdateSubresource(tex_, 0, &box, src, static_cast<UINT>(row_pitch), 0);
                updated_mip0 = true;
            }
        } else {
            for (const auto& r : dirty_rects_) {
                const int32_t rx0 = std::clamp(r.x, 0, width_);
                const int32_t ry0 = std::clamp(r.y, 0, height_);
                const int32_t rx1 = std::clamp(r.x + r.w, 0, width_);
                const int32_t ry1 = std::clamp(r.y + r.h, 0, height_);
                if (rx0 >= rx1 || ry0 >= ry1) continue;

                D3D11_BOX box = {};
                box.left = static_cast<UINT>(rx0);
                box.top = static_cast<UINT>(ry0);
                box.right = static_cast<UINT>(rx1);
                box.bottom = static_cast<UINT>(ry1);
                box.front = 0;
                box.back = 1;

                const uint8_t* src = cpu_pixels_.data() + static_cast<size_t>(ry0) * row_pitch + static_cast<size_t>(rx0) * 4;
                context->UpdateSubresource(tex_, 0, &box, src, static_cast<UINT>(row_pitch), 0);
                updated_mip0 = true;
            }
        }
        dirty_rects_.clear();
    }

    if (updated_mip0 && mipmapped_ && srv_) {
        context->GenerateMips(srv_);
    }

    has_dirty_.store(false, std::memory_order_release);
    return &active_tex;
}

void AtlasPage::ReleaseGpu() {
    std::lock_guard<std::mutex> lock(mutex_);
    gpu_ready_.store(false, std::memory_order_release);
    has_dirty_.store(true, std::memory_order_release);
    if (srv_) {
        srv_->Release();
        srv_ = nullptr;
    }
    if (tex_) {
        tex_->Release();
        tex_ = nullptr;
    }
    fake_gfx_tex_[0].srv = nullptr;
    fake_gfx_tex_[1].srv = nullptr;
    full_upload_needed_ = true;
}

AtlasStats AtlasPage::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    AtlasStats st;
    st.width = width_;
    st.height = height_;
    st.glyph_count = glyph_count_;
    st.used_rows = cur_y_ + shelf_h_;
    st.gpu_ready = (srv_ != nullptr);
    st.mipmapped = mipmapped_;
    return st;
}

} // namespace hvf::engine
