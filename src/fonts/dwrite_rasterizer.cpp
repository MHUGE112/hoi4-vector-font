#include "fonts/dwrite_rasterizer.h"
#include "core/log.h"
#include "core/paths.h"

#include <windows.h>
#include <dwrite_3.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace hvf::fonts {

namespace {

std::mutex g_mutex;
ComPtr<IDWriteFactory3> g_factory;
ComPtr<IDWriteFontCollection> g_system_collection;
ComPtr<IDWriteFontCollection1> g_custom_collection;
ComPtr<IDWriteFontFallback> g_system_fallback;

struct FaceCacheKey {
    std::string family;
    int weight = 400;
    bool operator==(const FaceCacheKey& o) const {
        return weight == o.weight && family == o.family;
    }
};

struct FaceCacheKeyHash {
    size_t operator()(const FaceCacheKey& k) const {
        size_t h = std::hash<std::string>{}(k.family);
        h ^= std::hash<int>{}(k.weight) + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

std::unordered_map<FaceCacheKey, ComPtr<IDWriteFontFace>, FaceCacheKeyHash> g_face_cache;

// Cached gamma LUT
float g_cached_gamma = -1.0f;
uint8_t g_gamma_lut[256] = {};

void UpdateGammaLut(float gamma) {
    gamma = std::clamp(gamma, 0.50f, 1.30f);
    if (std::fabs(gamma - g_cached_gamma) < 0.001f) {
        return;
    }
    g_cached_gamma = gamma;
    g_gamma_lut[0] = 0;
    for (int i = 1; i < 256; ++i) {
        float norm = static_cast<float>(i) / 255.0f;
        float out = std::pow(norm, gamma);
        g_gamma_lut[i] = static_cast<uint8_t>(std::clamp(std::lround(out * 255.0f), 0L, 255L));
    }
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

uint32_t EncodeUtf16(uint32_t cp, wchar_t out[2]) {
    if (cp <= 0xFFFF) {
        out[0] = static_cast<wchar_t>(cp);
        return 1;
    }
    cp -= 0x10000;
    out[0] = static_cast<wchar_t>(0xD800 + (cp >> 10));
    out[1] = static_cast<wchar_t>(0xDC00 + (cp & 0x3FF));
    return 2;
}

// Reusable scratch buffers and cached integer dilation kernel (protected by g_mutex)
std::vector<uint8_t> g_rgb_scratch;
std::vector<uint8_t> g_alpha_scratch;
std::vector<uint8_t> g_outline_scratch;

struct KernelTap {
    int8_t dx = 0;
    int8_t dy = 0;
    uint8_t w255 = 0;
};
int g_cached_kernel_q = -1;
int g_cached_kernel_pad = 0;
std::vector<KernelTap> g_cached_kernel;

void EnsureKernel(float outline_radius, int& out_pad) {
    const float clamped_r = std::clamp(outline_radius, 0.1f, 6.0f);
    const int q = static_cast<int>(std::lround(clamped_r * 100.0f));
    if (q == g_cached_kernel_q) {
        out_pad = g_cached_kernel_pad;
        return;
    }

    const int pad = std::clamp(static_cast<int>(std::ceil(clamped_r)), 1, 6);
    g_cached_kernel.clear();
    for (int dy = -pad; dy <= pad; ++dy) {
        for (int dx = -pad; dx <= pad; ++dx) {
            const float d = std::sqrt(static_cast<float>(dx * dx + dy * dy));
            if (d <= clamped_r + 0.5f) {
                const float w = std::clamp((clamped_r + 0.5f) - d, 0.0f, 1.0f);
                const uint8_t w255 = static_cast<uint8_t>(std::clamp(std::lround(w * 255.0f), 0L, 255L));
                if (w255 > 0) {
                    g_cached_kernel.push_back({ static_cast<int8_t>(dx), static_cast<int8_t>(dy), w255 });
                }
            }
        }
    }
    g_cached_kernel_q = q;
    g_cached_kernel_pad = pad;
    out_pad = pad;
}

// Stack-allocated COM IDWriteTextAnalysisSource wrapping a single Unicode character for MapCharacters.
class StackCharTextAnalysisSource final : public IDWriteTextAnalysisSource {
public:
    StackCharTextAnalysisSource(const wchar_t* text, UINT32 length)
        : text_(text), length_(length) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWriteTextAnalysisSource)) {
            *ppv = static_cast<IDWriteTextAnalysisSource*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        return 1;
    }

    HRESULT STDMETHODCALLTYPE GetTextAtPosition(
        UINT32 textPosition, const WCHAR** textString, UINT32* textLength) override {
        if (textPosition >= length_) {
            *textString = nullptr;
            *textLength = 0;
        } else {
            *textString = text_ + textPosition;
            *textLength = length_ - textPosition;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetTextBeforePosition(
        UINT32 textPosition, const WCHAR** textString, UINT32* textLength) override {
        if (textPosition == 0 || textPosition > length_) {
            *textString = nullptr;
            *textLength = 0;
        } else {
            *textString = text_;
            *textLength = textPosition;
        }
        return S_OK;
    }

    DWRITE_READING_DIRECTION STDMETHODCALLTYPE GetParagraphReadingDirection() override {
        return DWRITE_READING_DIRECTION_LEFT_TO_RIGHT;
    }

    HRESULT STDMETHODCALLTYPE GetLocaleName(
        UINT32, UINT32* textLength, const WCHAR** localeName) override {
        *textLength = length_;
        *localeName = L"zh-CN";
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetNumberSubstitution(
        UINT32, UINT32* textLength, IDWriteNumberSubstitution** numberSubstitution) override {
        *textLength = length_;
        *numberSubstitution = nullptr;
        return S_OK;
    }

private:
    const wchar_t* text_;
    UINT32 length_;
};

ComPtr<IDWriteFontFace> FindFaceInCollection(IDWriteFontCollection* col, const std::wstring& family_w, int weight) {
    if (!col || family_w.empty()) return nullptr;
    UINT32 index = 0;
    BOOL exists = FALSE;
    if (FAILED(col->FindFamilyName(family_w.c_str(), &index, &exists)) || !exists) {
        return nullptr;
    }
    ComPtr<IDWriteFontFamily> family;
    if (FAILED(col->GetFontFamily(index, &family)) || !family) {
        return nullptr;
    }
    ComPtr<IDWriteFont> font;
    auto dw_weight = static_cast<DWRITE_FONT_WEIGHT>(std::clamp(weight, 100, 999));
    if (FAILED(family->GetFirstMatchingFont(dw_weight, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &font)) || !font) {
        return nullptr;
    }
    ComPtr<IDWriteFontFace> face;
    if (FAILED(font->CreateFontFace(&face)) || !face) {
        return nullptr;
    }
    return face;
}

ComPtr<IDWriteFontFace> ResolvePrimaryFace(const std::string& family_utf8, int weight) {
    FaceCacheKey key{ family_utf8, weight };
    auto it = g_face_cache.find(key);
    if (it != g_face_cache.end()) {
        return it->second;
    }

    std::wstring family_w = Utf8ToWide(family_utf8);
    ComPtr<IDWriteFontFace> face;

    if (g_custom_collection) {
        face = FindFaceInCollection(g_custom_collection.Get(), family_w, weight);
    }
    if (!face && g_system_collection) {
        face = FindFaceInCollection(g_system_collection.Get(), family_w, weight);
    }
    if (!face && g_system_collection) {
        static const wchar_t* kDefaults[] = { L"Microsoft YaHei UI", L"Microsoft YaHei", L"SimHei", L"Segoe UI" };
        for (const wchar_t* d : kDefaults) {
            face = FindFaceInCollection(g_system_collection.Get(), d, weight);
            if (face) break;
        }
    }

    g_face_cache.emplace(std::move(key), face);
    return face;
}

bool MapGlyphWithFallback(
    const ComPtr<IDWriteFontFace>& primary_face,
    int weight,
    uint32_t codepoint,
    ComPtr<IDWriteFontFace>& out_face,
    UINT16& out_glyph_index) {
    out_face = nullptr;
    out_glyph_index = 0;

    if (primary_face) {
        UINT16 gi = 0;
        if (SUCCEEDED(primary_face->GetGlyphIndices(&codepoint, 1, &gi)) && gi != 0) {
            out_face = primary_face;
            out_glyph_index = gi;
            return true;
        }
    }

    if (!g_system_fallback || !g_system_collection) {
        return false;
    }

    wchar_t utf16[2] = {};
    UINT32 u16_len = EncodeUtf16(codepoint, utf16);
    StackCharTextAnalysisSource src(utf16, u16_len);

    UINT32 mapped_len = 0;
    ComPtr<IDWriteFont> mapped_font;
    FLOAT scale = 1.0f;
    auto dw_weight = static_cast<DWRITE_FONT_WEIGHT>(std::clamp(weight, 100, 999));

    HRESULT hr = g_system_fallback->MapCharacters(
        &src, 0, u16_len,
        g_system_collection.Get(),
        nullptr,
        dw_weight,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        &mapped_len,
        &mapped_font,
        &scale);

    if (SUCCEEDED(hr) && mapped_font) {
        ComPtr<IDWriteFontFace> fb_face;
        if (SUCCEEDED(mapped_font->CreateFontFace(&fb_face)) && fb_face) {
            UINT16 gi = 0;
            if (SUCCEEDED(fb_face->GetGlyphIndices(&codepoint, 1, &gi)) && gi != 0) {
                out_face = fb_face;
                out_glyph_index = gi;
                return true;
            }
        }
    }

    return false;
}

void BuildCustomFontCollection() {
    g_custom_collection.Reset();
    if (!g_factory) return;

    std::error_code ec;
    if (!std::filesystem::exists(paths::FontsDir(), ec)) {
        return;
    }

    ComPtr<IDWriteFontSetBuilder> builder;
    if (FAILED(g_factory->CreateFontSetBuilder(&builder)) || !builder) {
        return;
    }

    size_t added = 0;
    for (const auto& entry : std::filesystem::directory_iterator(paths::FontsDir(), ec)) {
        if (!entry.is_regular_file()) continue;
        std::wstring ext = entry.path().extension().wstring();
        std::transform(ext.begin(), ext.end(), ext.begin(), towlower);
        if (ext != L".ttf" && ext != L".otf" && ext != L".ttc") continue;

        ComPtr<IDWriteFontFile> file;
        if (FAILED(g_factory->CreateFontFileReference(entry.path().c_str(), nullptr, &file)) || !file) {
            continue;
        }
        BOOL is_supported = FALSE;
        DWRITE_FONT_FILE_TYPE file_type = DWRITE_FONT_FILE_TYPE_UNKNOWN;
        DWRITE_FONT_FACE_TYPE face_type = DWRITE_FONT_FACE_TYPE_UNKNOWN;
        UINT32 face_count = 0;
        if (FAILED(file->Analyze(&is_supported, &file_type, &face_type, &face_count)) || !is_supported) {
            continue;
        }
        for (UINT32 fi = 0; fi < face_count; ++fi) {
            ComPtr<IDWriteFontFaceReference> ref;
            if (SUCCEEDED(g_factory->CreateFontFaceReference(
                    entry.path().c_str(), nullptr, fi, DWRITE_FONT_SIMULATIONS_NONE, &ref)) && ref) {
                if (SUCCEEDED(builder->AddFontFaceReference(ref.Get()))) {
                    ++added;
                }
            }
        }
    }

    if (added > 0) {
        ComPtr<IDWriteFontSet> font_set;
        if (SUCCEEDED(builder->CreateFontSet(&font_set)) && font_set) {
            if (SUCCEEDED(g_factory->CreateFontCollectionFromFontSet(font_set.Get(), &g_custom_collection))) {
                log::Infof("DirectWrite loaded %zu custom font face(s) from plugins/hoi4_vector_font/fonts/", added);
            }
        }
    }
}

void ApplyOutlineComposite(
    const uint8_t* mask, int gw, int gh,
    float outline_radius,
    float map_opacity,
    GlyphInkMode ink_mode,
    int& out_pad,
    std::vector<uint8_t>& out_rgba) {
    EnsureKernel(outline_radius, out_pad);
    const int pad = out_pad;
    const int ow = gw + pad * 2;
    const int oh = gh + pad * 2;
    const size_t out_pixels = static_cast<size_t>(ow) * static_cast<size_t>(oh);

    g_outline_scratch.resize(out_pixels);
    std::memset(g_outline_scratch.data(), 0, out_pixels);

    // Fast scatter-from-nonzero dilation
    const auto* kernel = g_cached_kernel.data();
    const size_t kcount = g_cached_kernel.size();
    for (int gy = 0; gy < gh; ++gy) {
        const uint8_t* src_row = mask + static_cast<size_t>(gy) * gw;
        const int cy = gy + pad;
        for (int gx = 0; gx < gw; ++gx) {
            const uint8_t sa = src_row[gx];
            if (sa == 0) continue;
            const int cx = gx + pad;
            for (size_t ki = 0; ki < kcount; ++ki) {
                const KernelTap tap = kernel[ki];
                const uint8_t val = (sa == 255)
                    ? tap.w255
                    : static_cast<uint8_t>((static_cast<uint32_t>(sa) * tap.w255 + 127u) >> 8);
                uint8_t& dst = g_outline_scratch[static_cast<size_t>(cy + tap.dy) * ow + static_cast<size_t>(cx + tap.dx)];
                if (val > dst) dst = val;
            }
        }
    }

    out_rgba.resize(out_pixels * 4);
    const float mop = std::clamp(map_opacity, 0.40f, 1.00f);

    for (int y = 0; y < oh; ++y) {
        const int gy = y - pad;
        const bool y_in = (gy >= 0 && gy < gh);
        const uint8_t* mrow = y_in ? (mask + static_cast<size_t>(gy) * gw) : nullptr;
        const uint8_t* orow = g_outline_scratch.data() + static_cast<size_t>(y) * ow;
        uint8_t* drow = out_rgba.data() + static_cast<size_t>(y) * ow * 4;

        for (int x = 0; x < ow; ++x) {
            const int gx = x - pad;
            const uint8_t ga_u8 = (mrow && gx >= 0 && gx < gw) ? mrow[gx] : 0;
            const uint8_t oa_u8 = orow[x];
            uint8_t* dst = drow + static_cast<size_t>(x) * 4;

            if (ga_u8 == 0 && oa_u8 == 0) {
                const uint8_t brgb = (ink_mode == GlyphInkMode::MapEmbossedDark) ? 245u : 0u;
                dst[0] = brgb;
                dst[1] = brgb;
                dst[2] = brgb;
                dst[3] = 0;
                continue;
            }

            const float ga = static_cast<float>(ga_u8) * (1.0f / 255.0f);
            const float oa = static_cast<float>(oa_u8) * (1.0f / 255.0f);
            const float inv_ga = 1.0f - ga;
            const float c_a = ga + oa * inv_ga;

            if (c_a <= 1e-4f) {
                const uint8_t brgb = (ink_mode == GlyphInkMode::MapEmbossedDark) ? 245u : 0u;
                dst[0] = brgb;
                dst[1] = brgb;
                dst[2] = brgb;
                dst[3] = 0;
            } else if (ink_mode == GlyphInkMode::MapEmbossedDark) {
                // Deep charcoal interior + crisp light outer halo for Vanilla/KR mapname.shader
                const float rgb_f = (10.0f * ga + 245.0f * oa * inv_ga) / c_a;
                const uint8_t rgb = static_cast<uint8_t>(std::clamp(std::lround(rgb_f), 0L, 255L));
                const float final_a = ga * mop + oa * inv_ga * (mop * 0.58f);
                const uint8_t a = static_cast<uint8_t>(std::clamp(std::lround(final_a * 255.0f), 0L, 255L));
                dst[0] = rgb;
                dst[1] = rgb;
                dst[2] = rgb;
                dst[3] = a;
            } else if (ink_mode == GlyphInkMode::MapEmbossedLight) {
                // Light ivory interior + crisp dark outer halo for TNO/dark mapname.shader
                const float rgb_f = (238.0f * ga) / c_a;
                const uint8_t rgb = static_cast<uint8_t>(std::clamp(std::lround(rgb_f), 0L, 255L));
                const float final_a = ga * mop + oa * inv_ga * (mop * 0.85f);
                const uint8_t a = static_cast<uint8_t>(std::clamp(std::lround(final_a * 255.0f), 0L, 255L));
                dst[0] = rgb;
                dst[1] = rgb;
                dst[2] = rgb;
                dst[3] = a;
            } else {
                // Straight non-premultiplied RGBA: white glyph over black outline
                const uint8_t rgb = static_cast<uint8_t>(std::clamp(std::lround((ga / c_a) * 255.0f), 0L, 255L));
                const uint8_t a   = static_cast<uint8_t>(std::clamp(std::lround(c_a * 255.0f), 0L, 255L));
                dst[0] = rgb;
                dst[1] = rgb;
                dst[2] = rgb;
                dst[3] = a;
            }
        }
    }
}

void ApplyOutlineCompositeClearType(
    const uint8_t* rgb_gamma, int gw, int gh,
    float outline_radius,
    int& out_pad,
    std::vector<uint8_t>& out_rgba) {
    const size_t pixel_count = static_cast<size_t>(gw) * static_cast<size_t>(gh);
    g_alpha_scratch.resize(pixel_count);
    for (size_t i = 0; i < pixel_count; ++i) {
        const uint32_t r = rgb_gamma[i * 3 + 0];
        const uint32_t g = rgb_gamma[i * 3 + 1];
        const uint32_t b = rgb_gamma[i * 3 + 2];
        const uint32_t lum = (r * 77u + g * 150u + b * 29u + 128u) >> 8;
        g_alpha_scratch[i] = static_cast<uint8_t>(lum > 255u ? 255u : lum);
    }

    EnsureKernel(outline_radius, out_pad);
    const int pad = out_pad;
    const int ow = gw + pad * 2;
    const int oh = gh + pad * 2;
    const size_t out_pixels = static_cast<size_t>(ow) * static_cast<size_t>(oh);

    g_outline_scratch.resize(out_pixels);
    std::memset(g_outline_scratch.data(), 0, out_pixels);

    const auto* kernel = g_cached_kernel.data();
    const size_t kcount = g_cached_kernel.size();
    for (int gy = 0; gy < gh; ++gy) {
        const uint8_t* src_row = g_alpha_scratch.data() + static_cast<size_t>(gy) * gw;
        const int cy = gy + pad;
        for (int gx = 0; gx < gw; ++gx) {
            const uint8_t sa = src_row[gx];
            if (sa == 0) continue;
            const int cx = gx + pad;
            for (size_t ki = 0; ki < kcount; ++ki) {
                const KernelTap tap = kernel[ki];
                const uint8_t val = (sa == 255)
                    ? tap.w255
                    : static_cast<uint8_t>((static_cast<uint32_t>(sa) * tap.w255 + 127u) >> 8);
                uint8_t& dst = g_outline_scratch[static_cast<size_t>(cy + tap.dy) * ow + static_cast<size_t>(cx + tap.dx)];
                if (val > dst) dst = val;
            }
        }
    }

    out_rgba.resize(out_pixels * 4);
    for (int y = 0; y < oh; ++y) {
        const int gy = y - pad;
        const bool y_in = (gy >= 0 && gy < gh);
        const uint8_t* rrow = y_in ? (rgb_gamma + static_cast<size_t>(gy) * gw * 3) : nullptr;
        const uint8_t* orow = g_outline_scratch.data() + static_cast<size_t>(y) * ow;
        uint8_t* drow = out_rgba.data() + static_cast<size_t>(y) * ow * 4;
        for (int x = 0; x < ow; ++x) {
            const int gx = x - pad;
            uint8_t* dst = drow + static_cast<size_t>(x) * 4;
            if (rrow && gx >= 0 && gx < gw) {
                dst[0] = rrow[static_cast<size_t>(gx) * 3 + 0];
                dst[1] = rrow[static_cast<size_t>(gx) * 3 + 1];
                dst[2] = rrow[static_cast<size_t>(gx) * 3 + 2];
            } else {
                dst[0] = 0;
                dst[1] = 0;
                dst[2] = 0;
            }
            dst[3] = orow[x];
        }
    }
}

void PadGlyphBitmap(RasterizedGlyph& out, int32_t pad_l, int32_t pad_t,
                    int32_t pad_r, int32_t pad_b, bool fill_white_transparent) {
    if (out.width <= 0 || out.height <= 0 || out.rgba.empty()) return;
    if (pad_l <= 0 && pad_t <= 0 && pad_r <= 0 && pad_b <= 0) return;

    const int32_t raw_w = out.width;
    const int32_t raw_h = out.height;
    const int32_t new_w = raw_w + pad_l + pad_r;
    const int32_t new_h = raw_h + pad_t + pad_b;
    std::vector<uint8_t> padded(static_cast<size_t>(new_w) * static_cast<size_t>(new_h) * 4, 0);
    if (fill_white_transparent) {
        const size_t total_px = static_cast<size_t>(new_w) * static_cast<size_t>(new_h);
        for (size_t i = 0; i < total_px; ++i) {
            padded[i * 4 + 0] = 255;
            padded[i * 4 + 1] = 255;
            padded[i * 4 + 2] = 255;
            padded[i * 4 + 3] = 0;
        }
    }
    const size_t src_stride = static_cast<size_t>(raw_w) * 4;
    const size_t dst_stride = static_cast<size_t>(new_w) * 4;
    for (int32_t row = 0; row < raw_h; ++row) {
        std::memcpy(padded.data() + static_cast<size_t>(row + pad_t) * dst_stride + static_cast<size_t>(pad_l) * 4,
                    out.rgba.data() + static_cast<size_t>(row) * src_stride,
                    src_stride);
    }
    out.rgba.swap(padded);
    out.width = new_w;
    out.height = new_h;
}

void ApplySupersamplePostPad(RasterizedGlyph& out, float rs, bool force_even_2x,
                             bool use_ct, bool use_outline, int32_t outline_pad) {
    if (out.width <= 0 || out.height <= 0 || out.rgba.empty()) return;

    const int32_t raw_w = out.width;
    const int32_t raw_h = out.height;
    const int32_t raw_xoff = out.xoffset;
    const int32_t raw_yoff = out.yoffset;

    if (force_even_2x) {
        // Two's complement bit check works identically for negative odd offsets (e.g. -3 - 1 = -4).
        const int32_t pad_l = (raw_xoff & 1) ? 1 : 0;
        const int32_t pad_t = (raw_yoff & 1) ? 1 : 0;
        const int32_t pad_r = ((raw_w + pad_l) & 1) ? 1 : 0;
        const int32_t pad_b = ((raw_h + pad_t) & 1) ? 1 : 0;
        PadGlyphBitmap(out, pad_l, pad_t, pad_r, pad_b, !use_outline);
        out.xoffset = (raw_xoff - pad_l) / 2;
        out.yoffset = (raw_yoff - pad_t) / 2;
    } else if (rs > 1.02f) {
        // Native-DPI 1:1 mode: use a single uniform horizontal logical anchor per (outline_pad, rs)
        // so adjacent glyphs don't suffer opposite double-rounding jitter across fractional pen phases.
        const int32_t anchor_phys_min = -std::max(0, outline_pad);
        const int32_t anchor_xoff_log = (anchor_phys_min == 0)
            ? 0
            : static_cast<int32_t>(std::floor(static_cast<float>(anchor_phys_min) / rs));
        const int32_t anchor_snapped_x = static_cast<int32_t>(std::lround(static_cast<float>(anchor_xoff_log) * rs));
        int32_t xoff_log = 0;
        int32_t pad_l = 0;
        const int32_t rel_x = raw_xoff - anchor_snapped_x;
        if (rel_x >= 0 && rel_x <= 12) {
            xoff_log = anchor_xoff_log;
            pad_l = rel_x;
        } else {
            xoff_log = static_cast<int32_t>(std::floor(static_cast<float>(raw_xoff) / rs));
            const int32_t snapped_x = static_cast<int32_t>(std::lround(static_cast<float>(xoff_log) * rs));
            pad_l = std::clamp(raw_xoff - snapped_x, 0, 4);
        }
        const int32_t yoff_log = static_cast<int32_t>(std::floor(static_cast<float>(raw_yoff) / rs));
        const int32_t snapped_y = static_cast<int32_t>(std::lround(static_cast<float>(yoff_log) * rs));
        const int32_t pad_t = std::clamp(raw_yoff - snapped_y, 0, 2);
        PadGlyphBitmap(out, pad_l, pad_t, 0, 0, !use_ct && !use_outline);
        out.xoffset = xoff_log;
        out.yoffset = yoff_log;
    }
}

} // namespace

bool InitializeRasterizer() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_factory) return true;

    HRESULT hr = DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED,
        __uuidof(IDWriteFactory3),
        reinterpret_cast<IUnknown**>(g_factory.GetAddressOf()));
    if (FAILED(hr) || !g_factory) {
        log::Errorf("DWriteCreateFactory(IDWriteFactory3) failed: 0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }

    g_factory->GetSystemFontCollection(&g_system_collection, FALSE);
    g_factory->GetSystemFontFallback(&g_system_fallback);
    BuildCustomFontCollection();
    UpdateGammaLut(0.82f);

    log::Info("DirectWrite vector rasterizer initialized");
    return true;
}

void ShutdownRasterizer() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_face_cache.clear();
    g_rgb_scratch.clear();
    g_alpha_scratch.clear();
    g_outline_scratch.clear();
    g_cached_kernel.clear();
    g_cached_kernel_q = -1;
    g_custom_collection.Reset();
    g_system_fallback.Reset();
    g_system_collection.Reset();
    g_factory.Reset();
}

void ReloadCustomFonts() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_factory) return;
    g_face_cache.clear();
    BuildCustomFontCollection();
    log::Info("DirectWrite custom font collection reloaded");
}

RasterizedGlyph RasterizeGlyph(
    const std::string& family_utf8,
    int weight,
    float em_px,
    int orig_line_height,
    float outline_radius,
    float y_offset,
    float gamma,
    bool pixel_snap,
    float map_opacity,
    GlyphInkMode ink_mode,
    uint32_t codepoint,
    bool subpixel_cleartype,
    float render_scale,
    bool force_even_2x) {
    RasterizedGlyph out;

    // Zero-width space
    if (codepoint == 0x200B) {
        return out;
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_factory) {
        return out;
    }
    UpdateGammaLut(gamma);

    const bool is_map = (ink_mode == GlyphInkMode::MapEmbossedDark || ink_mode == GlyphInkMode::MapEmbossedLight);
    const bool even_2x = force_even_2x && !is_map;
    const float rs = is_map
        ? 1.0f
        : (even_2x ? 2.0f : ((render_scale > 1.02f) ? std::clamp(render_scale, 1.0f, 3.0f) : 1.0f));
    const bool use_ct = subpixel_cleartype && !is_map && !even_2x;
    em_px = std::clamp(em_px, 8.0f, 220.0f);
    const float scaled_em_raw = std::clamp(em_px * rs, 8.0f, 260.0f);
    const float eff_em = (!even_2x && pixel_snap && !is_map && scaled_em_raw <= 26.0f)
        ? std::round(scaled_em_raw) : scaled_em_raw;
    if (orig_line_height < 1) {
        orig_line_height = static_cast<int>(std::lround(em_px));
    }
    const float eff_line_h_f = static_cast<float>(orig_line_height) * rs;
    const float eff_outline = outline_radius * rs;
    const float eff_yoff = y_offset * rs;

    ComPtr<IDWriteFontFace> primary_face = ResolvePrimaryFace(family_utf8, weight);
    ComPtr<IDWriteFontFace> face;
    UINT16 glyph_index = 0;

    if (!MapGlyphWithFallback(primary_face, weight, codepoint, face, glyph_index) || !face) {
        // Fallback replacement glyph advance if completely missing
        out.xadvance = std::max(1, static_cast<int32_t>(std::lround((eff_em / rs) * 0.5f)));
        return out;
    }

    DWRITE_FONT_METRICS fm = {};
    face->GetMetrics(&fm);
    const float units_per_em = fm.designUnitsPerEm > 0 ? static_cast<float>(fm.designUnitsPerEm) : 1000.0f;
    const float scale = eff_em / units_per_em;

    DWRITE_GLYPH_METRICS gm = {};
    if (FAILED(face->GetDesignGlyphMetrics(&glyph_index, 1, &gm, FALSE))) {
        out.xadvance = std::max(1, static_cast<int32_t>(std::lround((eff_em / rs) * 0.5f)));
        return out;
    }

    const float adv_logical = (static_cast<float>(gm.advanceWidth) * scale) / rs;
    const bool is_fullwidth_ui = !is_map && (codepoint >= 0x2E80u || static_cast<float>(gm.advanceWidth) >= units_per_em * 0.85f);
    out.xadvance = std::max(1, static_cast<int32_t>(
        is_fullwidth_ui ? std::ceil(adv_logical - 0.05f) : std::lround(adv_logical)));

    // Explicit whitespace code points MUST have height == 0 for HOI4 word-break logic.
    if (codepoint == 0x20 || codepoint == 0xA0 || codepoint == 0x3000) {
        return out;
    }

    FLOAT advance_f = static_cast<float>(gm.advanceWidth) * scale;
    DWRITE_GLYPH_RUN run = {};
    run.fontFace = face.Get();
    run.fontEmSize = eff_em;
    run.glyphCount = 1;
    run.glyphIndices = &glyph_index;
    run.glyphAdvances = &advance_f;
    run.glyphOffsets = nullptr;
    run.isSideways = FALSE;
    run.bidiLevel = 0;

    ComPtr<IDWriteGlyphRunAnalysis> analysis;
    HRESULT hr = E_FAIL;
    if (use_ct) {
        if (pixel_snap && eff_em <= 26.0f) {
            hr = g_factory->CreateGlyphRunAnalysis(
                &run,
                nullptr,
                DWRITE_RENDERING_MODE_CLEARTYPE_GDI_NATURAL,
                DWRITE_MEASURING_MODE_GDI_NATURAL,
                DWRITE_GRID_FIT_MODE_ENABLED,
                DWRITE_TEXT_ANTIALIAS_MODE_CLEARTYPE,
                0.0f,
                0.0f,
                &analysis);
            if (FAILED(hr) || !analysis) {
                hr = g_factory->CreateGlyphRunAnalysis(
                    &run,
                    nullptr,
                    DWRITE_RENDERING_MODE_CLEARTYPE_NATURAL_SYMMETRIC,
                    DWRITE_MEASURING_MODE_NATURAL,
                    DWRITE_GRID_FIT_MODE_ENABLED,
                    DWRITE_TEXT_ANTIALIAS_MODE_CLEARTYPE,
                    0.0f,
                    0.0f,
                    &analysis);
            }
        } else {
            hr = g_factory->CreateGlyphRunAnalysis(
                &run,
                nullptr,
                DWRITE_RENDERING_MODE_CLEARTYPE_NATURAL_SYMMETRIC,
                DWRITE_MEASURING_MODE_NATURAL,
                pixel_snap ? DWRITE_GRID_FIT_MODE_ENABLED : DWRITE_GRID_FIT_MODE_DISABLED,
                DWRITE_TEXT_ANTIALIAS_MODE_CLEARTYPE,
                0.0f,
                0.0f,
                &analysis);
        }
    } else if (even_2x) {
        hr = g_factory->CreateGlyphRunAnalysis(
            &run,
            nullptr,
            DWRITE_RENDERING_MODE_CLEARTYPE_NATURAL_SYMMETRIC,
            DWRITE_MEASURING_MODE_NATURAL,
            pixel_snap ? DWRITE_GRID_FIT_MODE_ENABLED : DWRITE_GRID_FIT_MODE_DISABLED,
            DWRITE_TEXT_ANTIALIAS_MODE_GRAYSCALE,
            0.0f,
            0.0f,
            &analysis);
        if (FAILED(hr) || !analysis) {
            hr = g_factory->CreateGlyphRunAnalysis(
                &run,
                nullptr,
                DWRITE_RENDERING_MODE_CLEARTYPE_NATURAL_SYMMETRIC,
                DWRITE_MEASURING_MODE_NATURAL,
                pixel_snap ? DWRITE_GRID_FIT_MODE_ENABLED : DWRITE_GRID_FIT_MODE_DISABLED,
                DWRITE_TEXT_ANTIALIAS_MODE_CLEARTYPE,
                0.0f,
                0.0f,
                &analysis);
        }
    } else if (pixel_snap && !is_map && eff_em <= 26.0f) {
        hr = g_factory->CreateGlyphRunAnalysis(
            &run,
            nullptr,
            DWRITE_RENDERING_MODE_CLEARTYPE_GDI_NATURAL,
            DWRITE_MEASURING_MODE_GDI_NATURAL,
            DWRITE_GRID_FIT_MODE_ENABLED,
            DWRITE_TEXT_ANTIALIAS_MODE_GRAYSCALE,
            0.0f,
            0.0f,
            &analysis);
        if (FAILED(hr) || !analysis) {
            hr = g_factory->CreateGlyphRunAnalysis(
                &run,
                nullptr,
                DWRITE_RENDERING_MODE_CLEARTYPE_NATURAL_SYMMETRIC,
                DWRITE_MEASURING_MODE_NATURAL,
                DWRITE_GRID_FIT_MODE_ENABLED,
                DWRITE_TEXT_ANTIALIAS_MODE_CLEARTYPE,
                0.0f,
                0.0f,
                &analysis);
        }
    } else if (pixel_snap && !is_map) {
        hr = g_factory->CreateGlyphRunAnalysis(
            &run,
            nullptr,
            DWRITE_RENDERING_MODE_CLEARTYPE_NATURAL_SYMMETRIC,
            DWRITE_MEASURING_MODE_NATURAL,
            DWRITE_GRID_FIT_MODE_ENABLED,
            DWRITE_TEXT_ANTIALIAS_MODE_GRAYSCALE,
            0.0f,
            0.0f,
            &analysis);
        if (FAILED(hr) || !analysis) {
            hr = g_factory->CreateGlyphRunAnalysis(
                &run,
                nullptr,
                DWRITE_RENDERING_MODE_CLEARTYPE_NATURAL_SYMMETRIC,
                DWRITE_MEASURING_MODE_NATURAL,
                DWRITE_GRID_FIT_MODE_ENABLED,
                DWRITE_TEXT_ANTIALIAS_MODE_CLEARTYPE,
                0.0f,
                0.0f,
                &analysis);
        }
    } else {
        hr = g_factory->CreateGlyphRunAnalysis(
            &run,
            nullptr,
            DWRITE_RENDERING_MODE_CLEARTYPE_NATURAL_SYMMETRIC,
            DWRITE_MEASURING_MODE_NATURAL,
            DWRITE_GRID_FIT_MODE_DISABLED,
            DWRITE_TEXT_ANTIALIAS_MODE_CLEARTYPE,
            0.0f,
            0.0f,
            &analysis);
    }
    if (FAILED(hr) || !analysis) {
        return out;
    }

    RECT bounds = {};
    DWRITE_TEXTURE_TYPE tex_type = DWRITE_TEXTURE_CLEARTYPE_3x1;
    hr = analysis->GetAlphaTextureBounds(tex_type, &bounds);
    if (FAILED(hr) || bounds.right <= bounds.left || bounds.bottom <= bounds.top) {
        tex_type = DWRITE_TEXTURE_ALIASED_1x1;
        hr = analysis->GetAlphaTextureBounds(tex_type, &bounds);
        if (FAILED(hr) || bounds.right <= bounds.left || bounds.bottom <= bounds.top) {
            return out;
        }
    }

    const int gw = bounds.right - bounds.left;
    const int gh = bounds.bottom - bounds.top;
    if (gw <= 0 || gh <= 0 || gw > 768 || gh > 768) {
        return out;
    }

    const size_t pixel_count = static_cast<size_t>(gw) * static_cast<size_t>(gh);
    const float ascent_px  = static_cast<float>(fm.ascent) * scale;
    const float descent_px = static_cast<float>(fm.descent) * scale;
    const float baseline_from_top = std::round((eff_line_h_f + ascent_px - descent_px) * 0.5f);
    const bool use_outline = (ink_mode != GlyphInkMode::DarkTextNoOutline) && (eff_outline > 0.05f);

    if (use_ct) {
        g_rgb_scratch.resize(pixel_count * 3);
        if (tex_type == DWRITE_TEXTURE_CLEARTYPE_3x1) {
            hr = analysis->CreateAlphaTexture(
                DWRITE_TEXTURE_CLEARTYPE_3x1,
                &bounds,
                g_rgb_scratch.data(),
                static_cast<UINT32>(pixel_count * 3));
            if (FAILED(hr)) {
                return out;
            }
            // 3-tap horizontal LCD energy-balancing FIR [0.18, 0.64, 0.18] to eliminate raw color fringes
            const size_t row_sub = static_cast<size_t>(gw) * 3;
            std::vector<uint8_t> row_buf(row_sub);
            for (int y = 0; y < gh; ++y) {
                uint8_t* row = g_rgb_scratch.data() + static_cast<size_t>(y) * row_sub;
                std::memcpy(row_buf.data(), row, row_sub);
                for (size_t s = 0; s < row_sub; ++s) {
                    const uint32_t prev = (s > 0) ? row_buf[s - 1] : 0u;
                    const uint32_t curr = row_buf[s];
                    const uint32_t next = (s + 1 < row_sub) ? row_buf[s + 1] : 0u;
                    const uint32_t filt = (prev * 46u + curr * 164u + next * 46u + 128u) >> 8;
                    row[s] = static_cast<uint8_t>(filt > 255u ? 255u : filt);
                }
            }
            // Luminance-preserving gamma + ClearType level attenuation (0.55) to prevent fringe boost
            for (size_t i = 0; i < pixel_count; ++i) {
                const uint32_t r0 = g_rgb_scratch[i * 3 + 0];
                const uint32_t g0 = g_rgb_scratch[i * 3 + 1];
                const uint32_t b0 = g_rgb_scratch[i * 3 + 2];
                const uint32_t lum = (r0 * 77u + g0 * 150u + b0 * 29u + 128u) >> 8;
                if (lum == 0u) {
                    g_rgb_scratch[i * 3 + 0] = 0;
                    g_rgb_scratch[i * 3 + 1] = 0;
                    g_rgb_scratch[i * 3 + 2] = 0;
                    continue;
                }
                const float lum_g = static_cast<float>(g_gamma_lut[lum > 255u ? 255u : lum]);
                const float gain = lum_g / static_cast<float>(lum);
                const float rf = std::min(255.0f, static_cast<float>(r0) * gain);
                const float gf = std::min(255.0f, static_cast<float>(g0) * gain);
                const float bf = std::min(255.0f, static_cast<float>(b0) * gain);
                constexpr float kCtLevel = 0.55f;
                g_rgb_scratch[i * 3 + 0] = static_cast<uint8_t>(std::clamp(std::lround(lum_g + (rf - lum_g) * kCtLevel), 0L, 255L));
                g_rgb_scratch[i * 3 + 1] = static_cast<uint8_t>(std::clamp(std::lround(lum_g + (gf - lum_g) * kCtLevel), 0L, 255L));
                g_rgb_scratch[i * 3 + 2] = static_cast<uint8_t>(std::clamp(std::lround(lum_g + (bf - lum_g) * kCtLevel), 0L, 255L));
            }
        } else {
            g_alpha_scratch.resize(pixel_count);
            hr = analysis->CreateAlphaTexture(
                DWRITE_TEXTURE_ALIASED_1x1,
                &bounds,
                g_alpha_scratch.data(),
                static_cast<UINT32>(pixel_count));
            if (FAILED(hr)) {
                return out;
            }
            for (size_t i = 0; i < pixel_count; ++i) {
                const uint8_t v = g_gamma_lut[g_alpha_scratch[i]];
                g_rgb_scratch[i * 3 + 0] = v;
                g_rgb_scratch[i * 3 + 1] = v;
                g_rgb_scratch[i * 3 + 2] = v;
            }
        }

        int32_t outline_pad = 0;
        if (use_outline) {
            int pad = 0;
            ApplyOutlineCompositeClearType(g_rgb_scratch.data(), gw, gh, eff_outline, pad, out.rgba);
            outline_pad = pad;
            out.width   = gw + pad * 2;
            out.height  = gh + pad * 2;
            out.xoffset = bounds.left - pad;
            out.yoffset = static_cast<int32_t>(std::lround(baseline_from_top + static_cast<float>(bounds.top) - pad + eff_yoff));
        } else {
            out.width   = gw;
            out.height  = gh;
            out.xoffset = bounds.left;
            out.yoffset = static_cast<int32_t>(std::lround(baseline_from_top + static_cast<float>(bounds.top) + eff_yoff));
            out.rgba.resize(pixel_count * 4);
            for (size_t i = 0; i < pixel_count; ++i) {
                out.rgba[i * 4 + 0] = g_rgb_scratch[i * 3 + 0];
                out.rgba[i * 4 + 1] = g_rgb_scratch[i * 3 + 1];
                out.rgba[i * 4 + 2] = g_rgb_scratch[i * 3 + 2];
                out.rgba[i * 4 + 3] = 0;
            }
        }
        ApplySupersamplePostPad(out, rs, even_2x, true, use_outline, outline_pad);
        return out;
    }

    g_alpha_scratch.resize(pixel_count);
    if (tex_type == DWRITE_TEXTURE_CLEARTYPE_3x1) {
        g_rgb_scratch.resize(pixel_count * 3);
        hr = analysis->CreateAlphaTexture(
            DWRITE_TEXTURE_CLEARTYPE_3x1,
            &bounds,
            g_rgb_scratch.data(),
            static_cast<UINT32>(pixel_count * 3));
        if (FAILED(hr)) {
            return out;
        }

        // Convert 3x1 RGB coverage to luminance grayscale + gamma crispness curve
        for (size_t i = 0; i < pixel_count; ++i) {
            const uint32_t r = g_rgb_scratch[i * 3 + 0];
            const uint32_t g = g_rgb_scratch[i * 3 + 1];
            const uint32_t b = g_rgb_scratch[i * 3 + 2];
            const uint32_t lum = (r * 77u + g * 150u + b * 29u + 128u) >> 8;
            g_alpha_scratch[i] = g_gamma_lut[lum > 255u ? 255u : lum];
        }
    } else {
        hr = analysis->CreateAlphaTexture(
            DWRITE_TEXTURE_ALIASED_1x1,
            &bounds,
            g_alpha_scratch.data(),
            static_cast<UINT32>(pixel_count));
        if (FAILED(hr)) {
            return out;
        }
        for (size_t i = 0; i < pixel_count; ++i) {
            g_alpha_scratch[i] = g_gamma_lut[g_alpha_scratch[i]];
        }
    }

    // Center baseline vertically inside HOI4's original lineHeight
    int32_t outline_pad = 0;
    if (use_outline) {
        int pad = 0;
        ApplyOutlineComposite(g_alpha_scratch.data(), gw, gh, eff_outline, map_opacity, ink_mode, pad, out.rgba);
        outline_pad = pad;
        out.width   = gw + pad * 2;
        out.height  = gh + pad * 2;
        out.xoffset = bounds.left - pad;
        out.yoffset = static_cast<int32_t>(std::lround(baseline_from_top + static_cast<float>(bounds.top) - pad + eff_yoff));
    } else if (is_map) {
        const float mop = std::clamp(map_opacity, 0.40f, 1.00f);
        const uint8_t rgb = (ink_mode == GlyphInkMode::MapEmbossedLight) ? 238u : 10u;
        out.width   = gw;
        out.height  = gh;
        out.xoffset = bounds.left;
        out.yoffset = static_cast<int32_t>(std::lround(baseline_from_top + static_cast<float>(bounds.top) + eff_yoff));
        out.rgba.resize(pixel_count * 4);
        for (size_t i = 0; i < pixel_count; ++i) {
            const float ga = static_cast<float>(g_alpha_scratch[i]) * (1.0f / 255.0f);
            out.rgba[i * 4 + 0] = rgb;
            out.rgba[i * 4 + 1] = rgb;
            out.rgba[i * 4 + 2] = rgb;
            out.rgba[i * 4 + 3] = static_cast<uint8_t>(std::clamp(std::lround(ga * mop * 255.0f), 0L, 255L));
        }
    } else {
        out.width   = gw;
        out.height  = gh;
        out.xoffset = bounds.left;
        out.yoffset = static_cast<int32_t>(std::lround(baseline_from_top + static_cast<float>(bounds.top) + eff_yoff));
        out.rgba.resize(pixel_count * 4);
        for (size_t i = 0; i < pixel_count; ++i) {
            out.rgba[i * 4 + 0] = 255;
            out.rgba[i * 4 + 1] = 255;
            out.rgba[i * 4 + 2] = 255;
            out.rgba[i * 4 + 3] = g_alpha_scratch[i];
        }
    }

    ApplySupersamplePostPad(out, rs, even_2x, false, use_outline, outline_pad);
    return out;
}

} // namespace hvf::fonts
