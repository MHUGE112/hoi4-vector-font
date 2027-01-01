#include "fonts/font_engine.h"
#include "core/log.h"
#include "fonts/dwrite_rasterizer.h"
#include "fonts/hoi4_font_structs.h"
#include "hooks/dx11_imgui.h"
#include "hooks/ui_upscaler.h"

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <MinHook.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace hvf::font_engine {

namespace {

using GetCharacterFn     = engine::SCharacter*(__fastcall*)(void* font_ptr, uint32_t codepoint);
using GetTextureFn       = engine::GfxTextureDX11*(__fastcall*)(void* tex_handler, int32_t handle);
using FontDtorFn         = void(__fastcall*)(void* font_ptr);
using GfxSetTextureDX11Fn = void(__fastcall*)(void* gfx_ctx, uint32_t count,
                                              engine::GfxTextureDX11** textures,
                                              uint32_t stage_mask, int32_t start_slot,
                                              void** samplers);
using DrawText2DFn       = void(__fastcall*)(void* font_ptr, void* text_str,
                                             int32_t align_x, int32_t align_y, int32_t anchor,
                                             const float* matrix, int32_t* rect, int32_t* border,
                                             int32_t* parent_sz, int32_t shader_id, uint8_t parse_codes);
using GetTextSizeFn      = void(__fastcall*)(void* font_ptr, const uint32_t* text_utf32,
                                             int32_t text_len, int32_t max_width,
                                             int32_t* border, int32_t* out_size, uint8_t flags);
using GfxDrawDX11Fn      = void(__fastcall*)(void* gfx_ctx, int32_t vertex_count, uint32_t start_vertex);
using GfxUpdateVertexBufferDX11Fn = void(__fastcall*)(
    void* gfx_ctx, void* vb, const void* vertices, int32_t count, int32_t offset, int32_t map_flags);
using GfxCreateVertexBufferDX11Fn = void*(__fastcall*)(
    void* gfx_device, const void* init_data, int32_t vertex_count, int32_t vertex_stride,
    uint8_t is_dynamic, const void* debug_name);
using GfxCreateRenderTargetDX11Fn = engine::GfxTextureDX11*(__fastcall*)(
    void* gfx_dev, int32_t width, int32_t height, int32_t format,
    int32_t depth_flag, int32_t msaa_samples, const void* debug_name);
using GfxDestroyTextureDX11Fn = void(__fastcall*)(engine::GfxTextureDX11* tex);
using GfxGetTextureDescDX11Fn = void(__fastcall*)(const engine::GfxTextureDX11* tex, uint32_t* out_desc);
using TextSpriteRenderFn = void(__fastcall*)(
    void* self, void* gfx_ctx, void* shader_bundle, void* cb0,
    const float* world_mat, float time, float anim_time, int32_t frame, void* extra);
using RenderTextToTexFn = void*(__fastcall*)(
    void* font_ptr, void* p2, void* p3, int32_t* p4, int32_t* p5,
    void* p6, void* p7, int32_t p8, int32_t p9, int32_t* p10,
    int32_t p11, uint8_t p12, int32_t p13, void* p14, uint8_t p15);
using DrawText3DFn = void(__fastcall*)(
    void* font_ptr, void* p2, int32_t p3, int32_t p4,
    void* p5, void* p6, void* p7, float p8, float p9,
    void* p10, void* p11, int32_t p12);
using TruncateOrWrapFn = void(__fastcall*)(
    void* font_ptr, void* in_str, void* out_str,
    int32_t max_width, int32_t max_height, int32_t* border,
    uint8_t f30, uint8_t f38, uint8_t f40, uint8_t parse_codes);
using InstantTextSetTextFn = void(__fastcall*)(void* obj, void* new_text);

struct Hoi4TextVertex {
    float x, y, z, u, v;
    uint32_t color;
    int32_t extra;
};
static_assert(sizeof(Hoi4TextVertex) == 28, "HOI4 text vertex stride must be 28 bytes");

// Verified unique AOB patterns for hoi4.exe v1.20.2.1
constexpr const char* kSigGetCharacter =
    "48 89 5C 24 08 48 89 74 24 10 48 89 7C 24 18 48 63 81 00 01 00 00 45 33 D2 8B DA 4C 8D 04 80";
constexpr const char* kSigGetTexture =
    "48 89 5C 24 08 48 89 6C 24 20 56 57 41 56 48 83 EC 50 48 63 F2 48 8B D9 85 D2 0F 88 ? ? ? ?";
constexpr const char* kSigGfxSetTextureDX11 =
    "44 89 4C 24 20 4C 89 44 24 18 89 54 24 10 53 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 28 48 8B AC 24 98 00 00 00";
constexpr const char* kSigGfxDrawDX11 =
    "48 89 5C 24 08 57 48 83 EC 20 41 8B F8 8B DA 85 D2 7F 03 8B 59 08 E8 ? ? ? ? 44 8B C7 8B D3 48 8B C8 4C 8B 08";
constexpr const char* kSigGfxUpdateVertexBufferDX11 =
    "40 55 56 57 41 55 41 56 48 83 EC 60 4C 89 BC 24 A0 00 00 00 41 8B F1 49 8B E8 48 8B FA 45 85 C9";
constexpr const char* kSigGfxCreateVertexBufferDX11 =
    "48 8B C4 44 89 48 20 44 89 40 18 48 89 48 08 53 55 56 57 41 54 41 55 41 56 41 57 48 81 EC 98 00";
constexpr const char* kSigGfxCreateRenderTargetDX11 =
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 54 41 56 41 57 48 83 EC 60 48 8B E9 45 8B F1";
constexpr const char* kSigGfxDestroyTextureDX11 =
    "48 89 5C 24 08 57 48 83 EC 20 48 8B F9 FF 15 ? ? ? ? 48 85 FF 74 66 48 8B 5F 10 48 85 DB 74 50 48 8B 0B";
constexpr const char* kSigGfxGetTextureDescDX11 =
    "0F 10 41 38 0F 11 02 0F 10 49 48 0F 11 4A 10 C3";
constexpr const char* kSigCTextSpriteRender =
    "48 89 5C 24 10 48 89 74 24 18 48 89 7C 24 20 55 41 56 41 57 48 8D 6C 24 E1 48 81 EC F0 00 00 00 48 83 B9 30";
// Verified 1 unique match in hoi4.exe v1.20.2.1 (RVA 0x2374710)
constexpr const char* kSigInstantTextSetText =
    "48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 48 83 EC 70 48 8B FA 48 8B F1 4C 8D B1 88 01 00 00";

GetCharacterFn              g_orig_get_char          = nullptr;
GetTextureFn                g_orig_get_tex           = nullptr;
FontDtorFn                  g_orig_dtor              = nullptr;
GfxSetTextureDX11Fn         g_orig_set_tex           = nullptr;
DrawText2DFn                g_orig_draw_text_2d      = nullptr;
GetTextSizeFn               g_orig_get_text_size     = nullptr;
GfxDrawDX11Fn               g_orig_gfx_draw          = nullptr;
GfxUpdateVertexBufferDX11Fn g_orig_update_vb         = nullptr;
GfxCreateVertexBufferDX11Fn g_orig_create_vb         = nullptr;
GfxCreateRenderTargetDX11Fn g_orig_create_rt         = nullptr;
GfxDestroyTextureDX11Fn     g_orig_destroy_tex       = nullptr;
GfxGetTextureDescDX11Fn     g_orig_get_tex_desc      = nullptr;
TextSpriteRenderFn          g_orig_text_sprite_render = nullptr;
RenderTextToTexFn           g_orig_render_text_to_tex = nullptr;
DrawText3DFn                g_orig_draw_text_3d      = nullptr;
TruncateOrWrapFn            g_orig_truncate_wrap     = nullptr;
InstantTextSetTextFn        g_orig_instant_set_text  = nullptr;

void* g_target_get_char           = nullptr;
void* g_target_get_tex            = nullptr;
void* g_target_dtor               = nullptr;
void* g_target_set_tex            = nullptr;
void* g_target_draw_text_2d       = nullptr;
void* g_target_get_text_size      = nullptr;
void* g_target_gfx_draw           = nullptr;
void* g_target_update_vb          = nullptr;
void* g_target_create_vb          = nullptr;
void* g_target_create_rt          = nullptr;
void* g_target_destroy_tex        = nullptr;
void* g_target_get_tex_desc       = nullptr;
void* g_target_text_sprite_render = nullptr;
void* g_target_render_text_to_tex = nullptr;
void* g_target_draw_text_3d       = nullptr;
void* g_target_truncate_wrap      = nullptr;
void* g_target_instant_set_text   = nullptr;

uintptr_t g_get_char_rva      = 0;
uintptr_t g_get_tex_rva       = 0;
uintptr_t g_dtor_rva          = 0;
uintptr_t g_set_tex_dx11_rva  = 0;
uintptr_t g_draw_2d_rva       = 0;
uintptr_t g_get_text_size_rva = 0;
uintptr_t g_gfx_draw_dx11_rva = 0;
uintptr_t g_update_vb_dx11_rva = 0;
uintptr_t g_create_vb_dx11_rva = 0;
uintptr_t g_create_rt_dx11_rva = 0;
uintptr_t g_text_sprite_render_rva = 0;
uintptr_t g_truncate_wrap_rva = 0;
uintptr_t g_instant_set_text_rva = 0;

std::atomic<bool> g_hooks_active{ false };
std::atomic<bool> g_shutting_down{ false };
std::atomic<bool> g_fast_enabled{ false };
std::atomic<bool> g_fast_ui_point_sample{ true };
std::atomic<bool> g_fast_topbar_no_wrap{ true };
std::atomic<bool> g_fast_map_aniso{ true };
std::atomic<bool> g_fast_map_hires{ true };
std::atomic<int>  g_fast_cleartype_mode{ 0 };
std::atomic<int>  g_fast_ui_hidpi_mode{ 1 };
std::atomic<int>  g_fast_ui_render_mode{ 0 }; // 0 = 1x, 1 = Native-DPI 1:1, 2 = HiDPI 2x RGSS
std::atomic<float> g_fast_active_ui_scale{ 1.0f };
std::atomic<bool> g_cleartype_gpu_ready{ false };
std::atomic<bool> g_hidpi_gpu_ready{ false };
std::atomic<bool> g_need_ui_rebuild{ false };
std::atomic<float> g_detected_ui_scale{ 1.0f };
std::atomic<int32_t> g_detected_vp_w{ 0 };
std::atomic<int32_t> g_detected_vp_h{ 0 };
std::atomic<float> g_detected_mat_scale{ 1.0f };
std::atomic<int32_t> g_rs_vp_w{ 0 };
std::atomic<int32_t> g_rs_vp_h{ 0 };
std::atomic<bool> g_logged_ui_probe{ false };
std::atomic<bool> g_logged_vfunc09{ false };
std::atomic<bool> g_logged_tooltip_rt_upscale{ false };
std::atomic<bool> g_map_hires_active{ false };
std::atomic<int32_t> g_map_orig_lh{ 0 };
std::atomic<int32_t> g_map_eff_lh{ 0 };
std::atomic<bool> g_ui_1to1_detected{ false };
std::atomic<uint64_t> g_ui_snapped_draws{ 0 };
std::atomic<uint64_t> g_ui_point_binds{ 0 };
std::atomic<uint64_t> g_ui_cleartype_draws{ 0 };
std::atomic<uint64_t> g_ui_cleartype_fallback_draws{ 0 };
std::atomic<uint64_t> g_ui_hidpi_draws{ 0 };
std::atomic<uint64_t> g_ui_native_dpi_quads{ 0 };
std::atomic<uint64_t> g_ui_vfunc09_calls{ 0 };
std::atomic<uint64_t> g_ui_tooltip_rt_upscaled{ 0 };
std::atomic<uint64_t> g_ui_tooltip_rt_blits{ 0 };
std::atomic<uint64_t> g_ui_topbar_relaxed_draws{ 0 };
std::atomic<uint64_t> g_ui_topbar_relaxed_settexts{ 0 };
std::atomic<uint64_t> g_ui_topbar_scissor_expands{ 0 };
std::atomic<uint64_t> g_map_aniso_binds{ 0 };
int g_active_ui_render_mode = 0;
float g_active_ui_scale = 1.0f;
std::atomic<uint32_t> g_global_gen{ 1 };
size_t g_preserved_icon_count = 0;
ULONGLONG g_last_config_log_tick = 0;
ULONGLONG g_last_pool_warn_tick = 0;
std::string g_status_note = "Not initialized";

constexpr int32_t kMaxMapPages = 4;

int32_t MapHandleForPage(int32_t page_slot) {
    // page 0: -0x10002, page 1: -0x10004, page 2: -0x10005, page 3: -0x10006
    return (page_slot == 0)
        ? (engine::kSyntheticHandleBase - 2)
        : (engine::kSyntheticHandleBase - 3 - page_slot);
}

// Cached raw GfxTextureDX11 pointers and atlas dims for wait-free matching in DX11 hooks
std::atomic<const engine::GfxTextureDX11*> g_ui_tex_ptrs[3]{}; // Body, Heading, Typewriter
std::atomic<int32_t> g_ui_atlas_w[3]{};
std::atomic<int32_t> g_ui_atlas_h[3]{};
std::array<std::atomic<const engine::GfxTextureDX11*>, kMaxMapPages> g_map_tex_ptrs{};

// DX11 sampler states (created lazily on device ready or first draw)
std::mutex g_sampler_mutex;
ID3D11SamplerState* g_point_sampler_state = nullptr;
ID3D11SamplerState* g_linear_sampler_state = nullptr;
ID3D11SamplerState* g_map_aniso_sampler_state = nullptr;
std::array<engine::GfxSamplerDX11, 16> g_point_samplers{};
std::array<engine::GfxSamplerDX11, 16> g_linear_samplers{};
std::array<engine::GfxSamplerDX11, 16> g_map_aniso_samplers{};
std::atomic<bool> g_point_samplers_ready{ false };
std::atomic<bool> g_linear_samplers_ready{ false };
std::atomic<bool> g_map_aniso_samplers_ready{ false };

thread_local bool  g_tls_allow_ui_point_sample = false;
thread_local bool  g_tls_allow_ui_cleartype = false;
thread_local void* g_tls_draw_font = nullptr;
thread_local bool  g_tls_native_dpi_2d = false;
thread_local bool  g_tls_native_dpi_snap = false;
thread_local bool  g_tls_in_vfunc09 = false;
thread_local bool  g_tls_vfunc09_want_upscale = false;
thread_local bool  g_tls_vfunc09_rt_active = false;
thread_local bool  g_tls_vfunc09_allow_ct = false;
thread_local float g_tls_vfunc09_vp_sx = 1.0f;
thread_local float g_tls_vfunc09_vp_sy = 1.0f;
thread_local const engine::GfxTextureDX11* g_tls_blit_rt_ptr = nullptr;
thread_local bool  g_tls_in_vfunc10 = false;
thread_local float g_tls_scale_x = 1.0f;
thread_local float g_tls_scale_y = 1.0f;
thread_local int32_t g_tls_vfunc19_relax_w = 0;
thread_local LONG  g_tls_relax_scissor_l = 0;
thread_local LONG  g_tls_relax_scissor_r = 0;

int32_t ComputeTopbarExtraWidth(int32_t orig_w) {
    int32_t extra = std::max<int32_t>(36, orig_w / 2);
    extra = (extra + 1) & ~1; // keep even so extra / 2 keeps centered boxes exact
    return std::clamp<int32_t>(extra, 36, 120);
}

float ComputeScreenYDown(float world_y_up, int32_t local_y, int32_t border_y, int32_t parent_h, int32_t anchor) {
    int32_t off_y = local_y + border_y;
    if (anchor == 2 || anchor == 3 || anchor == 6) {
        off_y += parent_h;
    } else if (anchor == 4) {
        off_y += parent_h / 2;
    }
    return static_cast<float>(off_y) - world_y_up;
}

bool IsShortSingleLineMsvcString(const void* str_ptr, size_t max_bytes) {
    if (!str_ptr) return false;
    const auto* raw = reinterpret_cast<const uint8_t*>(str_ptr);
    uint64_t size = 0;
    uint64_t cap = 0;
    std::memcpy(&size, raw + 0x10, sizeof(size));
    std::memcpy(&cap,  raw + 0x18, sizeof(cap));
    if (size == 0 || size > max_bytes || cap < size || cap > 65536) {
        return false;
    }
    const char* data = nullptr;
    if (cap > 15) {
        std::memcpy(&data, raw, sizeof(data));
    } else {
        data = reinterpret_cast<const char*>(raw);
    }
    if (!data) return false;
    for (uint64_t i = 0; i < size; ++i) {
        if (data[i] == '\n' || data[i] == '\r') {
            return false;
        }
    }
    return true;
}

class ScopedScissorExpand {
public:
    ScopedScissorExpand(ID3D11DeviceContext* d3d, LONG pad_l, LONG pad_r, uint32_t bb_w)
        : d3d_(d3d) {
        if (!d3d_ || (pad_l <= 0 && pad_r <= 0) || bb_w == 0) return;
        num_ = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        d3d_->RSGetScissorRects(&num_, saved_);
        if (num_ >= 1 && saved_[0].right > saved_[0].left &&
            (saved_[0].right - saved_[0].left) < static_cast<LONG>(bb_w)) {
            D3D11_RECT mod[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
            std::memcpy(mod, saved_, sizeof(D3D11_RECT) * num_);
            mod[0].left  = std::max<LONG>(0, saved_[0].left - pad_l);
            mod[0].right = std::min<LONG>(static_cast<LONG>(bb_w), saved_[0].right + pad_r);
            d3d_->RSSetScissorRects(num_, mod);
            active_ = true;
            g_ui_topbar_scissor_expands.fetch_add(1, std::memory_order_relaxed);
        }
    }
    ~ScopedScissorExpand() {
        if (active_ && d3d_) {
            d3d_->RSSetScissorRects(num_, saved_);
        }
    }
    ScopedScissorExpand(const ScopedScissorExpand&) = delete;
    ScopedScissorExpand& operator=(const ScopedScissorExpand&) = delete;
private:
    ID3D11DeviceContext* d3d_ = nullptr;
    D3D11_RECT saved_[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT num_ = 0;
    bool active_ = false;
};

struct ScopedTlsScissorPad {
    LONG prev_l;
    LONG prev_r;
    ScopedTlsScissorPad(LONG l, LONG r)
        : prev_l(g_tls_relax_scissor_l), prev_r(g_tls_relax_scissor_r) {
        g_tls_relax_scissor_l = l;
        g_tls_relax_scissor_r = r;
    }
    ~ScopedTlsScissorPad() {
        g_tls_relax_scissor_l = prev_l;
        g_tls_relax_scissor_r = prev_r;
    }
};

// Lock-free 256-slot open-addressed table tracking Native-DPI upscaled tooltip RenderTargets.
// tex_ptr: 0 = empty, 1 = tombstone, else GfxTextureDX11*.
// packed_dims: lw | (lh << 16) | (pw << 32) | (ph << 48).
constexpr size_t kTooltipRtTableSize = 256;
constexpr size_t kTooltipRtTableMask = kTooltipRtTableSize - 1;
constexpr uintptr_t kTooltipRtTombstone = 1;
struct TooltipRtEntry {
    std::atomic<uintptr_t> tex_ptr{ 0 };
    std::atomic<uint64_t> packed_dims{ 0 };
};
std::array<TooltipRtEntry, kTooltipRtTableSize> g_tooltip_rt_table{};
std::mutex g_tooltip_rt_mutex;
std::atomic<int32_t> g_tooltip_rt_active_count{ 0 };
int32_t g_tooltip_rt_tombstones = 0;

uint64_t PackTooltipDims(int32_t lw, int32_t lh, int32_t pw, int32_t ph) {
    return (static_cast<uint64_t>(static_cast<uint16_t>(lw))) |
           (static_cast<uint64_t>(static_cast<uint16_t>(lh)) << 16) |
           (static_cast<uint64_t>(static_cast<uint16_t>(pw)) << 32) |
           (static_cast<uint64_t>(static_cast<uint16_t>(ph)) << 48);
}

void UnpackTooltipDims(uint64_t packed, int32_t& lw, int32_t& lh, int32_t& pw, int32_t& ph) {
    lw = static_cast<int32_t>(packed & 0xFFFFu);
    lh = static_cast<int32_t>((packed >> 16) & 0xFFFFu);
    pw = static_cast<int32_t>((packed >> 32) & 0xFFFFu);
    ph = static_cast<int32_t>((packed >> 48) & 0xFFFFu);
}

size_t TooltipRtHash(uintptr_t key) {
    return ((key >> 4) * 2654435761u) & kTooltipRtTableMask;
}

void CompactTooltipRtTableLocked() {
    struct LiveItem { uintptr_t ptr; uint64_t dims; };
    std::vector<LiveItem> live;
    live.reserve(kTooltipRtTableSize / 2);
    for (auto& slot : g_tooltip_rt_table) {
        const uintptr_t p = slot.tex_ptr.load(std::memory_order_relaxed);
        if (p != 0 && p != kTooltipRtTombstone) {
            live.push_back({ p, slot.packed_dims.load(std::memory_order_relaxed) });
        }
        slot.tex_ptr.store(0, std::memory_order_relaxed);
        slot.packed_dims.store(0, std::memory_order_relaxed);
    }
    g_tooltip_rt_tombstones = 0;
    for (const auto& item : live) {
        const size_t base_h = TooltipRtHash(item.ptr);
        for (size_t i = 0; i < kTooltipRtTableSize; ++i) {
            const size_t idx = (base_h + i) & kTooltipRtTableMask;
            if (g_tooltip_rt_table[idx].tex_ptr.load(std::memory_order_relaxed) == 0) {
                g_tooltip_rt_table[idx].packed_dims.store(item.dims, std::memory_order_relaxed);
                g_tooltip_rt_table[idx].tex_ptr.store(item.ptr, std::memory_order_release);
                break;
            }
        }
    }
    g_tooltip_rt_active_count.store(static_cast<int32_t>(live.size()), std::memory_order_release);
}

void RegisterTooltipRt(const engine::GfxTextureDX11* tex, int32_t lw, int32_t lh, int32_t pw, int32_t ph) {
    if (!tex || lw <= 0 || lh <= 0 || pw <= 0 || ph <= 0) return;
    if (lw > 0xFFFF || lh > 0xFFFF || pw > 0xFFFF || ph > 0xFFFF) return;
    const uintptr_t key = reinterpret_cast<uintptr_t>(tex);
    const uint64_t dims = PackTooltipDims(lw, lh, pw, ph);

    std::lock_guard<std::mutex> lock(g_tooltip_rt_mutex);
    if (g_tooltip_rt_tombstones > 64) {
        CompactTooltipRtTableLocked();
    }
    size_t first_tomb = kTooltipRtTableSize;
    const size_t base_h = TooltipRtHash(key);
    for (size_t i = 0; i < kTooltipRtTableSize; ++i) {
        const size_t idx = (base_h + i) & kTooltipRtTableMask;
        const uintptr_t cur = g_tooltip_rt_table[idx].tex_ptr.load(std::memory_order_relaxed);
        if (cur == key) {
            g_tooltip_rt_table[idx].packed_dims.store(dims, std::memory_order_release);
            return;
        }
        if (cur == kTooltipRtTombstone && first_tomb == kTooltipRtTableSize) {
            first_tomb = idx;
        } else if (cur == 0) {
            const size_t dst = (first_tomb != kTooltipRtTableSize) ? first_tomb : idx;
            if (dst == first_tomb && g_tooltip_rt_tombstones > 0) --g_tooltip_rt_tombstones;
            g_tooltip_rt_table[dst].packed_dims.store(dims, std::memory_order_relaxed);
            g_tooltip_rt_table[dst].tex_ptr.store(key, std::memory_order_release);
            g_tooltip_rt_active_count.fetch_add(1, std::memory_order_release);
            return;
        }
    }
    // Table filled with live + tombstones; compact and retry once.
    CompactTooltipRtTableLocked();
    for (size_t i = 0; i < kTooltipRtTableSize; ++i) {
        const size_t idx = (base_h + i) & kTooltipRtTableMask;
        if (g_tooltip_rt_table[idx].tex_ptr.load(std::memory_order_relaxed) == 0) {
            g_tooltip_rt_table[idx].packed_dims.store(dims, std::memory_order_relaxed);
            g_tooltip_rt_table[idx].tex_ptr.store(key, std::memory_order_release);
            g_tooltip_rt_active_count.fetch_add(1, std::memory_order_release);
            return;
        }
    }
}

void UnregisterTooltipRt(const engine::GfxTextureDX11* tex) {
    if (!tex || g_tooltip_rt_active_count.load(std::memory_order_relaxed) <= 0) return;
    const uintptr_t key = reinterpret_cast<uintptr_t>(tex);
    std::lock_guard<std::mutex> lock(g_tooltip_rt_mutex);
    const size_t base_h = TooltipRtHash(key);
    for (size_t i = 0; i < kTooltipRtTableSize; ++i) {
        const size_t idx = (base_h + i) & kTooltipRtTableMask;
        const uintptr_t cur = g_tooltip_rt_table[idx].tex_ptr.load(std::memory_order_relaxed);
        if (cur == key) {
            g_tooltip_rt_table[idx].packed_dims.store(0, std::memory_order_relaxed);
            g_tooltip_rt_table[idx].tex_ptr.store(kTooltipRtTombstone, std::memory_order_release);
            ++g_tooltip_rt_tombstones;
            const int32_t prev = g_tooltip_rt_active_count.fetch_sub(1, std::memory_order_release);
            if (prev <= 1) g_tooltip_rt_active_count.store(0, std::memory_order_release);
            return;
        }
        if (cur == 0) return;
    }
}

bool LookupTooltipRt(const void* tex, int32_t& lw, int32_t& lh, int32_t& pw, int32_t& ph) {
    if (!tex || g_tooltip_rt_active_count.load(std::memory_order_relaxed) <= 0) return false;
    const uintptr_t key = reinterpret_cast<uintptr_t>(tex);
    const size_t base_h = TooltipRtHash(key);
    for (size_t i = 0; i < kTooltipRtTableSize; ++i) {
        const size_t idx = (base_h + i) & kTooltipRtTableMask;
        const uintptr_t cur = g_tooltip_rt_table[idx].tex_ptr.load(std::memory_order_acquire);
        if (cur == key) {
            const uint64_t packed = g_tooltip_rt_table[idx].packed_dims.load(std::memory_order_relaxed);
            if (packed == 0) return false;
            UnpackTooltipDims(packed, lw, lh, pw, ph);
            return lw > 0 && lh > 0 && pw > 0 && ph > 0;
        }
        if (cur == 0) return false;
    }
    return false;
}

void ClearTooltipRtTable() {
    std::lock_guard<std::mutex> lock(g_tooltip_rt_mutex);
    for (auto& slot : g_tooltip_rt_table) {
        slot.tex_ptr.store(0, std::memory_order_relaxed);
        slot.packed_dims.store(0, std::memory_order_relaxed);
    }
    g_tooltip_rt_tombstones = 0;
    g_tooltip_rt_active_count.store(0, std::memory_order_release);
}

// DX11 Dual-Source Blending ClearType pixel shaders + blend state + HiDPI 2x RGSS shader
ID3D11PixelShader* g_ps_cleartype_rgb = nullptr;
ID3D11PixelShader* g_ps_cleartype_bgr = nullptr;
ID3D11PixelShader* g_ps_cleartype_gray = nullptr;
ID3D11PixelShader* g_ps_hidpi_2x = nullptr;
ID3D11BlendState*  g_blend_cleartype = nullptr;

constexpr const char* kHlslHiDpi2x = R"(
Texture2D SimpleTexture : register(t0);
SamplerState SimpleSampler : register(s0);

struct VS_OUTPUT {
    float4 vPosition : SV_POSITION;
    float2 vTexCoord : TEXCOORD0;
    float4 vColor    : TEXCOORD1;
};

float4 main(VS_OUTPUT v) : SV_Target0 {
    float2 dx = ddx(v.vTexCoord);
    float2 dy = ddy(v.vTexCoord);
    float4 s0 = SimpleTexture.Sample(SimpleSampler, v.vTexCoord + dx *  0.125f + dy *  0.375f);
    float4 s1 = SimpleTexture.Sample(SimpleSampler, v.vTexCoord + dx * -0.125f + dy * -0.375f);
    float4 s2 = SimpleTexture.Sample(SimpleSampler, v.vTexCoord + dx *  0.375f + dy * -0.125f);
    float4 s3 = SimpleTexture.Sample(SimpleSampler, v.vTexCoord + dx * -0.375f + dy *  0.125f);
    float4 sc = SimpleTexture.Sample(SimpleSampler, v.vTexCoord);

    float3 pm_avg = (s0.rgb * s0.a + s1.rgb * s1.a + s2.rgb * s2.a + s3.rgb * s3.a) * 0.25f;
    float  a_avg  = (s0.a + s1.a + s2.a + s3.a) * 0.25f;
    float3 pm_cen = sc.rgb * sc.a;

    float3 pm = saturate(pm_avg + (pm_cen - pm_avg) * 0.25f);
    float  a  = saturate(a_avg  + (sc.a   - a_avg)  * 0.25f);

    float3 rgb = (a > 1e-4f) ? saturate(pm / a) : float3(1.0f, 1.0f, 1.0f);
    return float4(rgb * v.vColor.rgb, a * v.vColor.a);
}
)";

constexpr const char* kHlslClearTypeRgb = R"(
Texture2D SimpleTexture : register(t0);
SamplerState SimpleSampler : register(s0);

struct VS_OUTPUT {
    float4 vPosition : SV_POSITION;
    float2 vTexCoord : TEXCOORD0;
    float4 vColor    : TEXCOORD1;
};

struct PS_OUTPUT {
    float4 Color0 : SV_Target0;
    float4 Color1 : SV_Target1;
};

PS_OUTPUT main(VS_OUTPUT v) {
    float4 tex = SimpleTexture.Sample(SimpleSampler, v.vTexCoord);
    float3 g_raw = tex.rgb;
    float lum = dot(g_raw, float3(0.299f, 0.587f, 0.114f));
    float c_max = max(v.vColor.r, max(v.vColor.g, v.vColor.b));
    float c_min = min(v.vColor.r, min(v.vColor.g, v.vColor.b));
    float sat = (c_max > 1e-4f) ? ((c_max - c_min) / c_max) : 0.0f;
    float ct_mix = 1.0f - saturate((sat - 0.15f) / 0.45f);
    float3 g = lerp(float3(lum, lum, lum), g_raw, ct_mix);
    float o = tex.a;
    float3 cov = (g + o * (1.0f - g)) * v.vColor.a;
    float alpha = max(cov.r, max(cov.g, cov.b));
    PS_OUTPUT Out;
    Out.Color0 = float4(v.vColor.rgb * g * v.vColor.a, alpha);
    Out.Color1 = float4(cov, alpha);
    return Out;
}
)";

constexpr const char* kHlslClearTypeBgr = R"(
Texture2D SimpleTexture : register(t0);
SamplerState SimpleSampler : register(s0);

struct VS_OUTPUT {
    float4 vPosition : SV_POSITION;
    float2 vTexCoord : TEXCOORD0;
    float4 vColor    : TEXCOORD1;
};

struct PS_OUTPUT {
    float4 Color0 : SV_Target0;
    float4 Color1 : SV_Target1;
};

PS_OUTPUT main(VS_OUTPUT v) {
    float4 tex = SimpleTexture.Sample(SimpleSampler, v.vTexCoord);
    float3 g_raw = tex.bgr;
    float lum = dot(g_raw, float3(0.299f, 0.587f, 0.114f));
    float c_max = max(v.vColor.r, max(v.vColor.g, v.vColor.b));
    float c_min = min(v.vColor.r, min(v.vColor.g, v.vColor.b));
    float sat = (c_max > 1e-4f) ? ((c_max - c_min) / c_max) : 0.0f;
    float ct_mix = 1.0f - saturate((sat - 0.15f) / 0.45f);
    float3 g = lerp(float3(lum, lum, lum), g_raw, ct_mix);
    float o = tex.a;
    float3 cov = (g + o * (1.0f - g)) * v.vColor.a;
    float alpha = max(cov.r, max(cov.g, cov.b));
    PS_OUTPUT Out;
    Out.Color0 = float4(v.vColor.rgb * g * v.vColor.a, alpha);
    Out.Color1 = float4(cov, alpha);
    return Out;
}
)";

constexpr const char* kHlslClearTypeGray = R"(
Texture2D SimpleTexture : register(t0);
SamplerState SimpleSampler : register(s0);

struct VS_OUTPUT {
    float4 vPosition : SV_POSITION;
    float2 vTexCoord : TEXCOORD0;
    float4 vColor    : TEXCOORD1;
};

float4 main(VS_OUTPUT v) : SV_Target0 {
    float4 tex = SimpleTexture.Sample(SimpleSampler, v.vTexCoord);
    float g = dot(tex.rgb, float3(0.299f, 0.587f, 0.114f));
    float o = tex.a;
    float ca = g + o * (1.0f - g);
    float rat = (ca > 1e-4f) ? (g / ca) : 0.0f;
    return float4(v.vColor.rgb * rat, v.vColor.a * ca);
}
)";

bool CompilePs(ID3D11Device* device, const char* src, const char* name, ID3D11PixelShader** out_ps) {
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = D3DCompile(src, std::strlen(src), name, nullptr, nullptr,
                            "main", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
    if (FAILED(hr) || !blob) {
        if (err) {
            log::Errorf("D3DCompile(%s) failed: %s", name, static_cast<const char*>(err->GetBufferPointer()));
            err->Release();
        } else {
            log::Errorf("D3DCompile(%s) failed: 0x%08lX", name, static_cast<unsigned long>(hr));
        }
        if (blob) blob->Release();
        return false;
    }
    if (err) err->Release();
    hr = device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, out_ps);
    blob->Release();
    if (FAILED(hr) || !*out_ps) {
        log::Errorf("CreatePixelShader(%s) failed: 0x%08lX", name, static_cast<unsigned long>(hr));
        return false;
    }
    return true;
}

void EnsureClearTypePipelineCreated(ID3D11Device* device) {
    if (!device || (g_cleartype_gpu_ready.load(std::memory_order_acquire) &&
                    g_hidpi_gpu_ready.load(std::memory_order_acquire))) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_sampler_mutex);

    if (!g_ps_cleartype_rgb) {
        CompilePs(device, kHlslClearTypeRgb, "HVF_ClearType_RGB", &g_ps_cleartype_rgb);
    }
    if (!g_ps_cleartype_bgr) {
        CompilePs(device, kHlslClearTypeBgr, "HVF_ClearType_BGR", &g_ps_cleartype_bgr);
    }
    if (!g_ps_cleartype_gray) {
        CompilePs(device, kHlslClearTypeGray, "HVF_ClearType_Gray", &g_ps_cleartype_gray);
    }
    if (!g_ps_hidpi_2x) {
        if (CompilePs(device, kHlslHiDpi2x, "HVF_HiDPI_2x", &g_ps_hidpi_2x)) {
            g_hidpi_gpu_ready.store(true, std::memory_order_release);
            log::Info("Created DX11 HiDPI 2x RGSS sharp downsampling pixel shader");
        }
    }
    if (!g_blend_cleartype) {
        D3D11_BLEND_DESC bd = {};
        bd.AlphaToCoverageEnable = FALSE;
        bd.IndependentBlendEnable = FALSE;
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC1_COLOR;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_MAX;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        HRESULT hr = device->CreateBlendState(&bd, &g_blend_cleartype);
        if (FAILED(hr) || !g_blend_cleartype) {
            log::Errorf("CreateBlendState(ClearType Dual-Source) failed: 0x%08lX", static_cast<unsigned long>(hr));
        }
    }

    if (!g_cleartype_gpu_ready.load(std::memory_order_relaxed) &&
        g_ps_cleartype_rgb && g_ps_cleartype_bgr && g_ps_cleartype_gray && g_blend_cleartype) {
        g_cleartype_gpu_ready.store(true, std::memory_order_release);
        log::Info("Created DX11 Dual-Source ClearType pipeline (RGB/BGR PS + Gray fallback + BlendState)");
    }
}

void ReleaseClearTypePipeline() {
    std::lock_guard<std::mutex> lock(g_sampler_mutex);
    g_cleartype_gpu_ready.store(false, std::memory_order_release);
    g_hidpi_gpu_ready.store(false, std::memory_order_release);
    if (g_ps_cleartype_rgb)  { g_ps_cleartype_rgb->Release();  g_ps_cleartype_rgb = nullptr; }
    if (g_ps_cleartype_bgr)  { g_ps_cleartype_bgr->Release();  g_ps_cleartype_bgr = nullptr; }
    if (g_ps_cleartype_gray) { g_ps_cleartype_gray->Release(); g_ps_cleartype_gray = nullptr; }
    if (g_ps_hidpi_2x)       { g_ps_hidpi_2x->Release();       g_ps_hidpi_2x = nullptr; }
    if (g_blend_cleartype)   { g_blend_cleartype->Release();   g_blend_cleartype = nullptr; }
}

void EnsureSamplersCreated(ID3D11Device* device) {
    if (!device) return;
    if (g_point_samplers_ready.load(std::memory_order_acquire) &&
        g_linear_samplers_ready.load(std::memory_order_acquire) &&
        g_map_aniso_samplers_ready.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_sampler_mutex);
    if (!g_point_sampler_state) {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MipLODBias = 0.0f;
        sd.MaxAnisotropy = 1;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MinLOD = 0.0f;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        HRESULT hr = device->CreateSamplerState(&sd, &g_point_sampler_state);
        if (SUCCEEDED(hr) && g_point_sampler_state) {
            for (uint32_t i = 0; i < 16; ++i) {
                g_point_samplers[i].state = g_point_sampler_state;
                g_point_samplers[i].pad_08 = 0;
                g_point_samplers[i].slot = i;
                g_point_samplers[i].pad_14 = 0;
            }
            g_point_samplers_ready.store(true, std::memory_order_release);
            log::Info("Created DX11 Point sampler state for 1:1 UI text");
        } else {
            log::Warnf("CreateSamplerState(Point) failed: 0x%08lX", static_cast<unsigned long>(hr));
        }
    }
    if (!g_linear_sampler_state) {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MipLODBias = 0.0f;
        sd.MaxAnisotropy = 1;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MinLOD = 0.0f;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        HRESULT hr = device->CreateSamplerState(&sd, &g_linear_sampler_state);
        if (SUCCEEDED(hr) && g_linear_sampler_state) {
            for (uint32_t i = 0; i < 16; ++i) {
                g_linear_samplers[i].state = g_linear_sampler_state;
                g_linear_samplers[i].pad_08 = 0;
                g_linear_samplers[i].slot = i;
                g_linear_samplers[i].pad_14 = 0;
            }
            g_linear_samplers_ready.store(true, std::memory_order_release);
            log::Info("Created DX11 Linear Clamp sampler state for HiDPI 2x UI text");
        } else {
            log::Warnf("CreateSamplerState(LinearClamp) failed: 0x%08lX", static_cast<unsigned long>(hr));
        }
    }
    if (!g_map_aniso_sampler_state) {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_ANISOTROPIC;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MipLODBias = -0.35f;
        sd.MaxAnisotropy = 16;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MinLOD = 0.0f;
        sd.MaxLOD = 4.0f;
        HRESULT hr = device->CreateSamplerState(&sd, &g_map_aniso_sampler_state);
        if (SUCCEEDED(hr) && g_map_aniso_sampler_state) {
            for (uint32_t i = 0; i < 16; ++i) {
                g_map_aniso_samplers[i].state = g_map_aniso_sampler_state;
                g_map_aniso_samplers[i].pad_08 = 0;
                g_map_aniso_samplers[i].slot = i;
                g_map_aniso_samplers[i].pad_14 = 0;
            }
            g_map_aniso_samplers_ready.store(true, std::memory_order_release);
            log::Info("Created DX11 16x Anisotropic sampler state for Map text");
        } else {
            log::Warnf("CreateSamplerState(MapAniso) failed: 0x%08lX", static_cast<unsigned long>(hr));
        }
    }
}

void ReleaseSamplers() {
    std::lock_guard<std::mutex> lock(g_sampler_mutex);
    g_point_samplers_ready.store(false, std::memory_order_release);
    g_linear_samplers_ready.store(false, std::memory_order_release);
    g_map_aniso_samplers_ready.store(false, std::memory_order_release);
    for (auto& s : g_point_samplers) s.state = nullptr;
    for (auto& s : g_linear_samplers) s.state = nullptr;
    for (auto& s : g_map_aniso_samplers) s.state = nullptr;
    if (g_point_sampler_state) {
        g_point_sampler_state->Release();
        g_point_sampler_state = nullptr;
    }
    if (g_linear_sampler_state) {
        g_linear_sampler_state->Release();
        g_linear_sampler_state = nullptr;
    }
    if (g_map_aniso_sampler_state) {
        g_map_aniso_sampler_state->Release();
        g_map_aniso_sampler_state = nullptr;
    }
}

// Append-only, pointer-stable pool for engine::SCharacter (capacity: 128 * 4096 = 524,288)
// with delayed recycling (2s quarantine) so wait-free readers never observe dangling or torn slots.
class CharPool {
public:
    static constexpr uint32_t kBlockShift = 12;
    static constexpr uint32_t kBlockSize = 1u << kBlockShift; // 4096
    static constexpr uint32_t kBlockMask = kBlockSize - 1u;
    static constexpr size_t kMaxBlocks = 128;
    static constexpr uint32_t kInvalidIndex = 0xFFFFFFFFu;
    static constexpr ULONGLONG kQuarantineMs = 2000ULL;

    CharPool() {
        for (auto& b : blocks_) {
            b.store(nullptr, std::memory_order_relaxed);
        }
    }

    // Must be called under g_engine_mutex.
    void ReclaimRetiredLocked() {
        if (retired_.empty()) return;
        const ULONGLONG now = GetTickCount64();
        size_t keep = 0;
        for (size_t i = 0; i < retired_.size(); ++i) {
            if (now - retired_[i].tick >= kQuarantineMs) {
                free_list_.insert(free_list_.end(),
                                  retired_[i].indices.begin(),
                                  retired_[i].indices.end());
            } else {
                if (keep != i) {
                    retired_[keep] = std::move(retired_[i]);
                }
                ++keep;
            }
        }
        retired_.resize(keep);
    }

    // Must be called under g_engine_mutex.
    void Retire(std::vector<uint32_t>&& indices) {
        if (indices.empty()) return;
        retired_.push_back({ GetTickCount64(), std::move(indices) });
    }

    // Must be called under g_engine_mutex.
    bool HasCapacity() {
        ReclaimRetiredLocked();
        if (!free_list_.empty()) return true;
        return static_cast<size_t>(count_ >> kBlockShift) < kMaxBlocks;
    }

    // Must be called under g_engine_mutex.
    uint32_t Alloc(const engine::SCharacter& sc) {
        ReclaimRetiredLocked();
        if (!free_list_.empty()) {
            const uint32_t reuse_idx = free_list_.back();
            free_list_.pop_back();
            engine::SCharacter* blk = blocks_[reuse_idx >> kBlockShift].load(std::memory_order_relaxed);
            if (blk) {
                blk[reuse_idx & kBlockMask] = sc;
                return reuse_idx;
            }
        }
        const uint32_t idx = count_;
        const size_t bi = static_cast<size_t>(idx >> kBlockShift);
        if (bi >= kMaxBlocks) {
            return kInvalidIndex;
        }
        engine::SCharacter* blk = blocks_[bi].load(std::memory_order_relaxed);
        if (!blk) {
            owned_blocks_.push_back(std::make_unique<std::array<engine::SCharacter, kBlockSize>>());
            blk = owned_blocks_.back()->data();
            blocks_[bi].store(blk, std::memory_order_release);
        }
        blk[idx & kBlockMask] = sc;
        ++count_;
        return idx;
    }

    // Lock-free / wait-free read (2 instructions).
    engine::SCharacter* Get(uint32_t idx) const {
        const size_t bi = static_cast<size_t>(idx >> kBlockShift);
        if (bi >= kMaxBlocks) return nullptr;
        engine::SCharacter* blk = blocks_[bi].load(std::memory_order_acquire);
        if (!blk) return nullptr;
        return &blk[idx & kBlockMask];
    }

    uint32_t AllocatedCount() const { return count_; }

    uint32_t ReusableCount() const {
        size_t total = free_list_.size();
        for (const auto& r : retired_) {
            total += r.indices.size();
        }
        return static_cast<uint32_t>(total);
    }

    void Clear() {
        for (auto& b : blocks_) {
            b.store(nullptr, std::memory_order_release);
        }
        owned_blocks_.clear();
        free_list_.clear();
        retired_.clear();
        count_ = 0;
    }

private:
    struct RetiredBatch {
        ULONGLONG tick = 0;
        std::vector<uint32_t> indices;
    };
    std::array<std::atomic<engine::SCharacter*>, kMaxBlocks> blocks_{};
    std::vector<std::unique_ptr<std::array<engine::SCharacter, kBlockSize>>> owned_blocks_;
    std::vector<uint32_t> free_list_;
    std::vector<RetiredBatch> retired_;
    uint32_t count_ = 0;
};

CharPool g_char_pool;

// Fixed wait-free per-font fast lookup slot.
// ascii[cp] packs (uint64_t(epoch) << 32) | uint64_t(pool_idx)
// uni_table[h] packs (uint64_t(epoch & 0xFFFF) << 48) | (uint64_t(cp & 0xFFFFFF) << 24) | (uint64_t(pool_idx) & 0xFFFFFF)
struct FontSlot {
    static constexpr size_t kUniSize = 4096;
    static constexpr size_t kUniMask = kUniSize - 1;
    static constexpr size_t kMaxProbes = 4;

    std::atomic<void*> font_ptr{ nullptr };
    std::atomic<uint8_t*> active_set{ nullptr };
    std::atomic<uint32_t> epoch{ 1 };
    std::atomic<uint8_t> mode{ 0 }; // 0 = unused, 1 = vector, 2 = passthrough
    std::atomic<uint8_t> map_checked{ 0 }; // 1 once EnsureMapHiResPatched verified this font
    uint8_t cat_idx = 0;

    std::array<std::atomic<uint64_t>, 128> ascii{};
    std::array<std::atomic<uint64_t>, kUniSize> uni_table{};

    void ResetTables() {
        for (auto& e : ascii) {
            e.store(0, std::memory_order_relaxed);
        }
        for (auto& e : uni_table) {
            e.store(0, std::memory_order_relaxed);
        }
    }

    void BumpEpoch() {
        uint32_t e = epoch.load(std::memory_order_relaxed) + 1u;
        if ((e & 0xFFFFu) == 0u) {
            ++e;
            ResetTables();
        }
        epoch.store(e, std::memory_order_release);
    }

    void StoreGlyph(uint32_t ep, uint32_t cp, uint32_t pool_idx) {
        if (cp < 128) {
            const uint64_t val = (static_cast<uint64_t>(ep) << 32) | static_cast<uint64_t>(pool_idx);
            ascii[cp].store(val, std::memory_order_release);
        } else if (cp <= 0xFFFFFFu && pool_idx <= 0xFFFFFFu) {
            const size_t base_h = static_cast<size_t>((cp * 2654435761u) >> 20) & kUniMask;
            const uint64_t packed =
                (static_cast<uint64_t>(ep & 0xFFFFu) << 48) |
                (static_cast<uint64_t>(cp) << 24) |
                static_cast<uint64_t>(pool_idx);

            size_t target = base_h;
            for (size_t p = 0; p < kMaxProbes; ++p) {
                const size_t idx = (base_h + p) & kUniMask;
                const uint64_t cur = uni_table[idx].load(std::memory_order_relaxed);
                const uint32_t cur_ep = static_cast<uint32_t>(cur >> 48);
                if (cur_ep != (ep & 0xFFFFu)) {
                    target = idx;
                    break;
                }
            }
            uni_table[target].store(packed, std::memory_order_release);
        }
    }

    engine::SCharacter* LookupGlyph(uint32_t ep, uint32_t cp) const {
        if (cp < 128) {
            const uint64_t v = ascii[cp].load(std::memory_order_acquire);
            if (static_cast<uint32_t>(v >> 32) == ep) {
                return g_char_pool.Get(static_cast<uint32_t>(v));
            }
            return nullptr;
        }
        if (cp <= 0xFFFFFFu) {
            const size_t base_h = static_cast<size_t>((cp * 2654435761u) >> 20) & kUniMask;
            const uint64_t want_tag = (static_cast<uint64_t>(ep & 0xFFFFu) << 24) | static_cast<uint64_t>(cp);
            for (size_t p = 0; p < kMaxProbes; ++p) {
                const uint64_t v = uni_table[(base_h + p) & kUniMask].load(std::memory_order_acquire);
                if ((v >> 24) == want_tag) {
                    return g_char_pool.Get(static_cast<uint32_t>(v & 0xFFFFFFu));
                }
                if (v == 0) {
                    break;
                }
            }
        }
        return nullptr;
    }
};

constexpr size_t kMaxFontSlots = 128;
std::array<FontSlot, kMaxFontSlots> g_font_slots;

struct TlsFontCache {
    void* font_ptr = nullptr;
    uint8_t* active_set = nullptr;
    FontSlot* slot = nullptr;
    uint32_t global_gen = 0;
    uint32_t epoch = 0;
    uint8_t mode = 0;
};

struct GlyphKey {
    int32_t cat = 0;
    int32_t page_idx = 0;
    int32_t ss = 1;
    int32_t em_q = 0;       // round(em_px * 4)
    int32_t outline_q = 0;  // round(outline * 10)
    int32_t yoff_q = 0;     // round(y_offset * 4)
    int32_t ls_q = 0;       // round(letter_spacing * 4)
    int32_t orig_adv = 0;   // vanilla xadvance when fit_orig_advance is active (0 otherwise)
    int32_t line_h = 0;
    uint32_t cp = 0;

    bool operator==(const GlyphKey& o) const {
        return cp == o.cp && page_idx == o.page_idx && cat == o.cat && ss == o.ss &&
               em_q == o.em_q && outline_q == o.outline_q &&
               yoff_q == o.yoff_q && ls_q == o.ls_q &&
               orig_adv == o.orig_adv && line_h == o.line_h;
    }
};

struct GlyphKeyHash {
    size_t operator()(const GlyphKey& k) const {
        size_t h = static_cast<size_t>(k.cp);
        auto mix = [&](size_t v) {
            h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
        };
        mix(static_cast<size_t>(k.cat));
        mix(static_cast<size_t>(k.page_idx));
        mix(static_cast<size_t>(k.ss));
        mix(static_cast<size_t>(k.em_q));
        mix(static_cast<size_t>(k.outline_q));
        mix(static_cast<size_t>(k.yoff_q));
        mix(static_cast<size_t>(k.ls_q));
        mix(static_cast<size_t>(k.orig_adv));
        mix(static_cast<size_t>(k.line_h));
        return h;
    }
};

// Non-destructive extended texture array per FontSet:
// Original pages [0 .. orig_tex_count-1] remain completely untouched so mod icon/sprite
// pages (e.g., KR kr_texture_font banners & icons) keep rendering alongside our vector page!
struct SavedTex {
    engine::STexture* orig_tex_data = nullptr;
    int32_t orig_tex_count = 0;
    int32_t vector_page_idx = 0;
    std::vector<engine::STexture> extended_tex;
    const engine::SCharacter* orig_fallback_sc = nullptr;
    int32_t texture_icon_page = -1;
    uint8_t* glyph_table = nullptr;
    int32_t orig_line_height = 0;
    int32_t orig_base = 0;
    int32_t hires_scale = 1;
    bool line_height_patched = false;
    bool patched = false;
    bool probed = false;
};

struct TrackedFont {
    std::string name;
    config::FontCategory category = config::FontCategory::Body;
    bool is_mapname_shader = false;
    uint32_t orig_color = 0xFFFFFFFF;
    bool dark_ink = false;
    int32_t orig_line_height = 0;
    int32_t orig_base = 0;
    bool active_vector = false;
    FontSlot* slot = nullptr;
    std::unordered_map<uint8_t*, SavedTex> saved_sets;
    std::unordered_map<uint64_t, uint32_t> preserved_icon_map; // (page_idx << 32) | cp -> CharPool idx
};

struct MapGlyphRecord {
    uint32_t cp = 0;
    int32_t line_h = 0;
    int32_t base_px = 0;
    int32_t slot_x = 0;
    int32_t slot_y = 0;
    int32_t slot_w = 0;
    int32_t slot_h = 0;
    int32_t hires_scale = 1;
    int32_t page_slot = 0;
    uint32_t pool_idx = CharPool::kInvalidIndex;
    bool is_mapname_shader = true;
};

struct CategoryState {
    std::unique_ptr<engine::AtlasPage> atlas;
    std::unordered_map<GlyphKey, uint32_t, GlyphKeyHash> glyph_map; // key -> CharPool index
};

std::mutex g_engine_mutex;
config::Config g_active_cfg = config::MakeDefaults();
std::unordered_map<void*, TrackedFont> g_tracked_fonts;
std::array<CategoryState, 4> g_categories; // Body, Heading, Map, Typewriter
std::array<std::unique_ptr<engine::AtlasPage>, kMaxMapPages - 1> g_map_overflow_atlases; // Map overflow pages 1..3
int32_t g_active_map_page = 0;
std::vector<MapGlyphRecord> g_map_records;

std::string ToLowerAscii(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool IsDarkInkFont(std::string_view name, uint32_t color) {
    std::string l = ToLowerAscii(name);
    // Note: do NOT treat "_inverted" as dark ink — hoi4_typewriter16_inverted is white (0xFFFFFFFF).
    if (l.find("_black") != std::string::npos) {
        return true;
    }
    const uint32_t r = (color >> 16) & 0xFFu;
    const uint32_t g = (color >> 8) & 0xFFu;
    const uint32_t b = color & 0xFFu;
    if ((r + g + b) < 180u) {
        return true;
    }
    return false;
}

bool IsMapnameShaderFont(std::string_view name) {
    std::string l = ToLowerAscii(name);
    return l.find("tahoma_60") != std::string::npos || l.find("mapfont") != std::string::npos;
}

fonts::GlyphInkMode EffectiveInkMode(const TrackedFont& tf, const config::Config& cfg) {
    if (tf.is_mapname_shader) {
        return (cfg.map_style == 1) ? fonts::GlyphInkMode::MapEmbossedLight
                                    : fonts::GlyphInkMode::MapEmbossedDark;
    }
    if (tf.dark_ink) {
        return fonts::GlyphInkMode::DarkTextNoOutline;
    }
    return fonts::GlyphInkMode::NormalWhite;
}

void UpdateFastEnabledLocked() {
    const bool ready = g_hooks_active.load(std::memory_order_relaxed) &&
                       !g_shutting_down.load(std::memory_order_relaxed) &&
                       (overlay::GetDevice() != nullptr) &&
                       g_active_cfg.enabled;
    g_fast_enabled.store(ready, std::memory_order_release);
    g_fast_ui_point_sample.store(g_active_cfg.ui_point_sample, std::memory_order_release);
    g_fast_topbar_no_wrap.store(g_active_cfg.topbar_no_wrap, std::memory_order_release);
    g_fast_ui_hidpi_mode.store(std::clamp(g_active_cfg.ui_hidpi_mode, 0, 2), std::memory_order_release);
    g_fast_map_aniso.store(g_active_cfg.map_mipmaps_aniso, std::memory_order_release);
    g_fast_map_hires.store(g_active_cfg.map_hires, std::memory_order_release);
    const bool ct_avail = g_cleartype_gpu_ready.load(std::memory_order_acquire) && (g_target_gfx_draw != nullptr);
    g_fast_cleartype_mode.store(ct_avail ? std::clamp(g_active_cfg.cleartype_mode, 0, 2) : 0, std::memory_order_release);
}

int DesiredUiRenderModeLocked(float& out_scale) {
    const int mode = std::clamp(g_active_cfg.ui_hidpi_mode, 0, 2);
    const float det = std::clamp(g_detected_ui_scale.load(std::memory_order_relaxed), 1.0f, 3.0f);
    if (mode == 2) {
        out_scale = 2.0f;
        return 2;
    }
    if (mode == 1 && det > 1.02f) {
        if (g_target_update_vb != nullptr) {
            out_scale = det;
            return 1;
        }
        out_scale = 2.0f;
        return 2;
    }
    out_scale = 1.0f;
    return 0;
}

void UiAtlasDimsForMode(int render_mode, int32_t& body_w, int32_t& body_h,
                        int32_t& other_w, int32_t& other_h, int32_t& pad, int32_t& align) {
    if (render_mode == 1) {
        // Unique 64-aligned heights (4032 / 1984) guarantee zero collision with vanilla/mod icon sheets.
        body_w = 4096;  body_h = 4032;
        other_w = 4096; other_h = 1984;
        pad = 2;
        align = 1;
    } else if (render_mode == 2) {
        body_w = 4096;  body_h = 4096;
        other_w = 4096; other_h = 2048;
        pad = 4;
        align = 2;
    } else {
        body_w = 2048;  body_h = 2048;
        other_w = 2048; other_h = 2048;
        pad = 1;
        align = 1;
    }
}

void PublishUiAtlasCache(size_t ui_idx, const engine::AtlasPage* atlas) {
    if (!atlas || ui_idx >= 3) return;
    g_ui_tex_ptrs[ui_idx].store(atlas->GfxTexPtr(), std::memory_order_release);
    g_ui_atlas_w[ui_idx].store(atlas->Width(), std::memory_order_release);
    g_ui_atlas_h[ui_idx].store(atlas->Height(), std::memory_order_release);
}

void EnsureCategoriesInitialized() {
    int32_t body_w = 2048, body_h = 2048, other_w = 2048, other_h = 2048, ui_pad = 1, ui_align = 1;
    UiAtlasDimsForMode(g_active_ui_render_mode, body_w, body_h, other_w, other_h, ui_pad, ui_align);
    if (!g_categories[0].atlas) {
        g_categories[0].atlas = std::make_unique<engine::AtlasPage>(body_w, body_h, engine::kSyntheticHandleBase - 0, false, ui_pad, ui_align); // Body
        PublishUiAtlasCache(0, g_categories[0].atlas.get());
    }
    if (!g_categories[1].atlas) {
        g_categories[1].atlas = std::make_unique<engine::AtlasPage>(other_w, other_h, engine::kSyntheticHandleBase - 1, false, ui_pad, ui_align); // Heading
        PublishUiAtlasCache(1, g_categories[1].atlas.get());
    }
    if (!g_categories[2].atlas) {
        const int32_t map_h = g_active_cfg.map_hires ? 4096 : 2048;
        g_categories[2].atlas = std::make_unique<engine::AtlasPage>(4096, map_h, MapHandleForPage(0), true, 8); // Map (persistent + mipmapped, page 0)
        g_map_tex_ptrs[0].store(g_categories[2].atlas->GfxTexPtr(), std::memory_order_release);
    }
    if (!g_categories[3].atlas) {
        g_categories[3].atlas = std::make_unique<engine::AtlasPage>(other_w, other_h, engine::kSyntheticHandleBase - 3, false, ui_pad, ui_align); // Typewriter
        PublishUiAtlasCache(2, g_categories[3].atlas.get());
    }
}

engine::AtlasPage* MapAtlasBySlot(int32_t page_slot) {
    if (page_slot == 0) {
        return g_categories[2].atlas.get();
    }
    if (page_slot >= 1 && page_slot < kMaxMapPages) {
        return g_map_overflow_atlases[static_cast<size_t>(page_slot - 1)].get();
    }
    return nullptr;
}

uint8_t BorderRgbForMode(fonts::GlyphInkMode ink_mode, float eff_outline, bool use_ct) {
    if (ink_mode == fonts::GlyphInkMode::MapEmbossedDark) {
        return (eff_outline > 0.05f) ? 245u : 10u;
    }
    if (ink_mode == fonts::GlyphInkMode::MapEmbossedLight) {
        return (eff_outline > 0.05f) ? 0u : 238u;
    }
    // Non-outlined white UI text needs transparent white (255,255,255,0) border to avoid dark bilinear fringes.
    if (!use_ct && eff_outline <= 0.05f) {
        return 255u;
    }
    return 0u;
}

void RetireCategoryPoolLocked(CategoryState& cat_state) {
    if (cat_state.glyph_map.empty()) return;
    std::vector<uint32_t> old_indices;
    old_indices.reserve(cat_state.glyph_map.size());
    for (const auto& [_, pool_idx] : cat_state.glyph_map) {
        if (pool_idx != CharPool::kInvalidIndex) {
            old_indices.push_back(pool_idx);
        }
    }
    cat_state.glyph_map.clear();
    g_char_pool.Retire(std::move(old_indices));
}

bool SyncUiRenderModeLocked(int target_mode, float target_scale) {
    target_mode = std::clamp(target_mode, 0, 2);
    const bool scale_changed = (target_mode == 1) && (std::fabs(target_scale - g_active_ui_scale) > 0.015f);
    if (g_active_ui_render_mode == target_mode && !scale_changed &&
        g_categories[0].atlas && g_categories[1].atlas && g_categories[3].atlas) {
        return false;
    }

    g_active_ui_render_mode = target_mode;
    g_active_ui_scale = (target_mode == 1) ? target_scale : ((target_mode == 2) ? 2.0f : 1.0f);
    g_fast_ui_render_mode.store(target_mode, std::memory_order_release);
    g_fast_active_ui_scale.store(g_active_ui_scale, std::memory_order_release);
    EnsureCategoriesInitialized();

    int32_t body_w = 2048, body_h = 2048, other_w = 2048, other_h = 2048, ui_pad = 1, ui_align = 1;
    UiAtlasDimsForMode(target_mode, body_w, body_h, other_w, other_h, ui_pad, ui_align);

    g_categories[0].atlas->Resize(body_w, body_h, ui_pad, ui_align);
    PublishUiAtlasCache(0, g_categories[0].atlas.get());

    g_categories[1].atlas->Resize(other_w, other_h, ui_pad, ui_align);
    PublishUiAtlasCache(1, g_categories[1].atlas.get());

    g_categories[3].atlas->Resize(other_w, other_h, ui_pad, ui_align);
    PublishUiAtlasCache(2, g_categories[3].atlas.get());

    static const size_t k2DCats[] = { 0, 1, 3 };
    for (size_t ci : k2DCats) {
        RetireCategoryPoolLocked(g_categories[ci]);
    }

    const int virt_div = (target_mode == 2) ? 2 : 1;
    for (auto& [font_ptr, tf] : g_tracked_fonts) {
        const config::FontCategory eff_cat = (tf.category == config::FontCategory::Skip)
            ? config::FontCategory::Body : tf.category;
        if (eff_cat == config::FontCategory::Map) continue;
        const size_t ci = static_cast<size_t>(eff_cat);
        engine::AtlasPage* atlas = g_categories[ci].atlas.get();
        if (atlas) {
            for (auto& [_, saved] : tf.saved_sets) {
                if (saved.patched && saved.vector_page_idx >= 0 &&
                    static_cast<size_t>(saved.vector_page_idx) < saved.extended_tex.size()) {
                    auto& vp = saved.extended_tex[static_cast<size_t>(saved.vector_page_idx)];
                    vp.width = atlas->Width() / virt_div;
                    vp.height = atlas->Height() / virt_div;
                }
            }
        }
        if (tf.slot) tf.slot->BumpEpoch();
        engine::InvalidateFontLruCache(font_ptr);
    }

    g_global_gen.fetch_add(1, std::memory_order_release);
    const char* mode_name = (target_mode == 1) ? "Native-DPI 1:1" : ((target_mode == 2) ? "HiDPI 2x RGSS" : "Standard 1x");
    log::Infof("Switched UI font render mode -> %s (scale=%.2fx, Body=%dx%d, Heading=%dx%d, Typewriter=%dx%d)",
               mode_name, g_active_ui_scale, body_w, body_h, other_w, other_h, other_w, other_h);
    return true;
}

engine::AtlasPage* AtlasForHandle(int32_t handle) {
    const int idx = engine::kSyntheticHandleBase - handle;
    if (idx >= 0 && idx < static_cast<int>(g_categories.size())) {
        return g_categories[static_cast<size_t>(idx)].atlas.get();
    }
    const int ov_idx = idx - 4;
    if (ov_idx >= 0 && ov_idx < (kMaxMapPages - 1)) {
        return g_map_overflow_atlases[static_cast<size_t>(ov_idx)].get();
    }
    return nullptr;
}

void RestoreFontSetTex(uint8_t* font_set, SavedTex& saved) {
    if (!font_set) return;
    if (saved.line_height_patched && saved.glyph_table) {
        std::memcpy(saved.glyph_table + engine::kGlyphTableLineHeight, &saved.orig_line_height, sizeof(saved.orig_line_height));
        std::memcpy(saved.glyph_table + engine::kGlyphTableBase,       &saved.orig_base,        sizeof(saved.orig_base));
        saved.line_height_patched = false;
        saved.hires_scale = 1;
    }
    if (!saved.patched) return;
    // Restore count FIRST so concurrent readers never index past orig_tex_data.
    std::memcpy(font_set + engine::kFontSetTexturesCount, &saved.orig_tex_count, sizeof(saved.orig_tex_count));
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(font_set + engine::kFontSetTexturesData,  &saved.orig_tex_data,  sizeof(saved.orig_tex_data));
    saved.patched = false;
}

void RestoreAllFontSets(TrackedFont& tf) {
    for (auto& [set_ptr, saved] : tf.saved_sets) {
        RestoreFontSetTex(set_ptr, saved);
    }
    tf.active_vector = false;
}

void InvalidateAllTrackedLruLocked() {
    for (auto& [font_ptr, _] : g_tracked_fonts) {
        engine::InvalidateFontLruCache(font_ptr);
    }
}

FontSlot* AllocateFontSlotLocked(void* font_ptr, uint8_t* active_set, uint8_t cat_idx) {
    for (auto& slot : g_font_slots) {
        if (slot.font_ptr.load(std::memory_order_relaxed) == font_ptr) {
            slot.active_set.store(active_set, std::memory_order_release);
            slot.cat_idx = cat_idx;
            return &slot;
        }
    }
    for (auto& slot : g_font_slots) {
        if (slot.font_ptr.load(std::memory_order_relaxed) == nullptr) {
            slot.ResetTables();
            slot.cat_idx = cat_idx;
            slot.mode.store(0, std::memory_order_relaxed);
            slot.map_checked.store(0, std::memory_order_relaxed);
            slot.epoch.store(1, std::memory_order_relaxed);
            slot.active_set.store(active_set, std::memory_order_relaxed);
            slot.font_ptr.store(font_ptr, std::memory_order_release);
            return &slot;
        }
    }
    return nullptr;
}

uintptr_t ResolveDtorFromVTable(const rtti::VTableInfo* vt) {
    if (!vt || vt->slots.empty()) return 0;
    const uintptr_t base = vt->module_base;
    const uintptr_t deleting_dtor_va = base + vt->slots[0];

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const uintptr_t image_end = base + nt->OptionalHeader.SizeOfImage;

    // Scan first 32 bytes of scalar deleting destructor for E8 rel32 (CALL ~CBitmapFont)
    const auto* code = reinterpret_cast<const uint8_t*>(deleting_dtor_va);
    for (int i = 0; i <= 27; ++i) {
        if (code[i] == 0xE8) {
            int32_t rel = 0;
            std::memcpy(&rel, code + i + 1, sizeof(rel));
            const uintptr_t target = deleting_dtor_va + static_cast<uintptr_t>(i) + 5u + static_cast<intptr_t>(rel);
            if (target >= base + 0x1000 && target < image_end) {
                return target;
            }
        }
    }
    return 0;
}

TrackedFont& GetOrTrackFontLocked(void* font_ptr, uint8_t* active_set, int32_t line_h, int32_t base_px) {
    auto it = g_tracked_fonts.find(font_ptr);
    if (it != g_tracked_fonts.end()) {
        return it->second;
    }

    TrackedFont tf;
    tf.name = engine::ReadMsvcString(reinterpret_cast<const uint8_t*>(font_ptr) + engine::kOffsetFontName);
    std::memcpy(&tf.orig_color, reinterpret_cast<const uint8_t*>(font_ptr) + engine::kOffsetFontColor, sizeof(tf.orig_color));
    tf.category = config::ClassifyFontName(tf.name);
    // Auto-promote unknown large mod fonts (e.g., TFR/OWB/CWIC custom headers) to Heading.
    if (tf.category == config::FontCategory::Body && line_h >= 28) {
        tf.category = config::FontCategory::Heading;
    }
    tf.is_mapname_shader = IsMapnameShaderFont(tf.name);
    tf.dark_ink = tf.is_mapname_shader || IsDarkInkFont(tf.name, tf.orig_color);
    tf.orig_line_height = line_h;
    tf.orig_base = base_px;
    const config::FontCategory eff_cat = (tf.category == config::FontCategory::Skip)
        ? config::FontCategory::Body : tf.category;
    tf.slot = AllocateFontSlotLocked(font_ptr, active_set, static_cast<uint8_t>(eff_cat));

    log::Infof("Tracked CBitmapFont 0x%p '%s' -> cat=%s, lh=%d, base=%d, dark=%d, mapshader=%d, color=0x%08X",
               font_ptr, tf.name.c_str(), config::CategoryToSection(tf.category),
               line_h, base_px, tf.dark_ink ? 1 : 0, tf.is_mapname_shader ? 1 : 0, tf.orig_color);

    auto [ins, _] = g_tracked_fonts.emplace(font_ptr, std::move(tf));
    return ins->second;
}

float ComputeEmPx(const config::CategoryStyle& style, int32_t line_h, int32_t base_px) {
    const float raw_h = 0.5f * static_cast<float>(line_h + (base_px > 0 ? base_px : line_h));
    return std::clamp(raw_h * 0.92f * style.size_scale, 8.0f, 200.0f);
}

void EnsureMapHiResPatchedLocked(TrackedFont& tf, uint8_t* active_set, uint8_t* glyph_table) {
    if (!tf.is_mapname_shader || !g_active_cfg.map_hires || !active_set || !glyph_table) {
        return;
    }
    SavedTex& saved = tf.saved_sets[active_set];
    if (saved.line_height_patched) {
        return;
    }
    int32_t orig_lh = 0;
    int32_t orig_b = 0;
    std::memcpy(&orig_lh, glyph_table + engine::kGlyphTableLineHeight, sizeof(orig_lh));
    std::memcpy(&orig_b,  glyph_table + engine::kGlyphTableBase,       sizeof(orig_b));
    if (orig_lh <= 0 || orig_lh > 128) {
        return;
    }
    saved.glyph_table = glyph_table;
    saved.orig_line_height = orig_lh;
    saved.orig_base = orig_b;
    saved.hires_scale = 2;
    saved.line_height_patched = true;

    const int32_t new_lh = orig_lh * 2;
    const int32_t new_b = orig_b * 2;
    std::memcpy(glyph_table + engine::kGlyphTableLineHeight, &new_lh, sizeof(new_lh));
    std::memcpy(glyph_table + engine::kGlyphTableBase,       &new_b,  sizeof(new_b));

    tf.orig_line_height = new_lh;
    tf.orig_base = new_b;
    g_map_hires_active.store(true, std::memory_order_release);
    g_map_orig_lh.store(orig_lh, std::memory_order_release);
    g_map_eff_lh.store(new_lh, std::memory_order_release);
    log::Infof("Patched Map font '%s' for 2x Hi-Res (lh %d->%d, base %d->%d)",
               tf.name.c_str(), orig_lh, new_lh, orig_b, new_b);
}

void EnsureMapHiResPatched(void* font_ptr) {
    if (!font_ptr || !g_fast_enabled.load(std::memory_order_relaxed) ||
        !g_fast_map_hires.load(std::memory_order_relaxed)) {
        return;
    }
    uint8_t* active_set = engine::GetActiveFontSet(font_ptr);
    if (!active_set) return;
    uint8_t* glyph_table = nullptr;
    std::memcpy(&glyph_table, active_set + engine::kFontSetTableOffset, sizeof(glyph_table));
    if (!glyph_table) return;

    int32_t line_h = 0;
    int32_t base_px = 0;
    std::memcpy(&line_h,  glyph_table + engine::kGlyphTableLineHeight, sizeof(line_h));
    std::memcpy(&base_px, glyph_table + engine::kGlyphTableBase,       sizeof(base_px));
    if (line_h <= 0) return;

    std::lock_guard<std::mutex> lock(g_engine_mutex);
    EnsureCategoriesInitialized();
    TrackedFont& tf = GetOrTrackFontLocked(font_ptr, active_set, line_h, base_px);
    if (tf.is_mapname_shader) {
        EnsureMapHiResPatchedLocked(tf, active_set, glyph_table);
    }
    if (tf.slot) {
        tf.slot->map_checked.store(1, std::memory_order_release);
    }
}

engine::SCharacter* SlowGetCharacter(void* font_ptr, uint8_t* active_set, uint32_t codepoint, TlsFontCache* tls) {
    uint8_t* glyph_table = nullptr;
    engine::STexture* tex_data = nullptr;
    int32_t tex_count = 0;
    std::memcpy(&glyph_table, active_set + engine::kFontSetTableOffset,   sizeof(glyph_table));
    std::memcpy(&tex_data,    active_set + engine::kFontSetTexturesData,  sizeof(tex_data));
    std::memcpy(&tex_count,   active_set + engine::kFontSetTexturesCount, sizeof(tex_count));
    if (!glyph_table || !tex_data || tex_count < 1) {
        return g_orig_get_char(font_ptr, codepoint);
    }

    int32_t line_h = 0;
    int32_t base_px = 0;
    std::memcpy(&line_h,  glyph_table + engine::kGlyphTableLineHeight, sizeof(line_h));
    std::memcpy(&base_px, glyph_table + engine::kGlyphTableBase,       sizeof(base_px));
    if (line_h <= 0) {
        return g_orig_get_char(font_ptr, codepoint);
    }

    std::lock_guard<std::mutex> lock(g_engine_mutex);
    EnsureCategoriesInitialized();

    const uint32_t ggen = g_global_gen.load(std::memory_order_acquire);
    TrackedFont& tf = GetOrTrackFontLocked(font_ptr, active_set, line_h, base_px);
    if (tf.is_mapname_shader && g_active_cfg.map_hires) {
        EnsureMapHiResPatchedLocked(tf, active_set, glyph_table);
        std::memcpy(&line_h,  glyph_table + engine::kGlyphTableLineHeight, sizeof(line_h));
        std::memcpy(&base_px, glyph_table + engine::kGlyphTableBase,       sizeof(base_px));
    }

    // Disabled globally or icon/blank font skipped
    if (!g_active_cfg.enabled || (tf.category == config::FontCategory::Skip && g_active_cfg.skip_icon_fonts)) {
        auto sit = tf.saved_sets.find(active_set);
        if (sit != tf.saved_sets.end() && sit->second.patched) {
            RestoreFontSetTex(active_set, sit->second);
            engine::InvalidateFontLruCache(font_ptr);
            tf.active_vector = false;
        }
        if (tf.slot) {
            tf.slot->active_set.store(active_set, std::memory_order_release);
            tf.slot->mode.store(2, std::memory_order_release);
            tls->font_ptr = font_ptr;
            tls->active_set = active_set;
            tls->slot = tf.slot;
            tls->global_gen = ggen;
            tls->epoch = tf.slot->epoch.load(std::memory_order_relaxed);
            tls->mode = 2;
        }
        return g_orig_get_char(font_ptr, codepoint);
    }

    const config::FontCategory eff_cat = (tf.category == config::FontCategory::Skip)
        ? config::FontCategory::Body : tf.category;
    const size_t cat_idx = static_cast<size_t>(eff_cat);
    if (cat_idx >= g_categories.size()) {
        return g_orig_get_char(font_ptr, codepoint);
    }

    CategoryState& cat_state = g_categories[cat_idx];
    engine::AtlasPage* atlas = cat_state.atlas.get();
    if (!atlas) {
        return g_orig_get_char(font_ptr, codepoint);
    }

    const bool is_map = (eff_cat == config::FontCategory::Map);
    // Seed detected UI scale immediately from font_ptr+0x50/0x54 before packing the first UI glyph.
    if (!is_map && g_detected_vp_w.load(std::memory_order_relaxed) == 0) {
        int32_t vp_w = 0;
        int32_t vp_h = 0;
        std::memcpy(&vp_w, reinterpret_cast<const uint8_t*>(font_ptr) + 0x50, sizeof(vp_w));
        std::memcpy(&vp_h, reinterpret_cast<const uint8_t*>(font_ptr) + 0x54, sizeof(vp_h));
        const uint32_t bb_w = overlay::GetWidth();
        const uint32_t bb_h = overlay::GetHeight();
        if (vp_w > 0 && vp_h > 0 && bb_w > 0 && bb_h > 0) {
            const float vp_sx = static_cast<float>(bb_w) / static_cast<float>(vp_w);
            const float vp_sy = static_cast<float>(bb_h) / static_cast<float>(vp_h);
            g_detected_vp_w.store(vp_w, std::memory_order_relaxed);
            g_detected_vp_h.store(vp_h, std::memory_order_relaxed);
            g_detected_ui_scale.store(std::max(vp_sx, vp_sy), std::memory_order_relaxed);
        }
        float want_scale = 1.0f;
        const int want_mode = DesiredUiRenderModeLocked(want_scale);
        if (SyncUiRenderModeLocked(want_mode, want_scale)) {
            atlas = cat_state.atlas.get();
            if (!atlas) {
                return g_orig_get_char(font_ptr, codepoint);
            }
        }
    }

    const int ui_mode = is_map ? 0 : g_active_ui_render_mode;
    const int ui_virt_div = (ui_mode == 2) ? 2 : 1;
    const float ui_render_scale = (ui_mode == 2) ? 2.0f : ((ui_mode == 1) ? g_active_ui_scale : 1.0f);
    const int32_t virt_atlas_w = atlas->Width() / ui_virt_div;
    const int32_t virt_atlas_h = atlas->Height() / ui_virt_div;

    // Non-destructive append of synthetic vector atlas page(s) starting at index orig_tex_count.
    // Map fonts reserve kMaxMapPages slots so overflow pages can be allocated lazily without reallocating extended_tex.
    SavedTex& saved = tf.saved_sets[active_set];
    if (!saved.patched) {
        const int32_t extra_pages = is_map ? kMaxMapPages : 1;
        saved.orig_tex_data = tex_data;
        saved.orig_tex_count = tex_count;
        saved.vector_page_idx = tex_count;
        saved.extended_tex.resize(static_cast<size_t>(tex_count) + static_cast<size_t>(extra_pages));
        std::memcpy(saved.extended_tex.data(), tex_data,
                    static_cast<size_t>(tex_count) * sizeof(engine::STexture));
        if (is_map) {
            for (int32_t p = 0; p < kMaxMapPages; ++p) {
                saved.extended_tex[static_cast<size_t>(tex_count + p)] = {
                    MapHandleForPage(p), atlas->Width(), atlas->Height()
                };
            }
        } else {
            saved.extended_tex[static_cast<size_t>(tex_count)] = {
                atlas->SyntheticHandle(), virt_atlas_w, virt_atlas_h
            };
        }

        engine::STexture* ext_ptr = saved.extended_tex.data();
        const int32_t new_count = tex_count + extra_pages;
        // Write pointer FIRST, then count with release fence.
        std::memcpy(active_set + engine::kFontSetTexturesData,  &ext_ptr,   sizeof(ext_ptr));
        std::atomic_thread_fence(std::memory_order_release);
        std::memcpy(active_set + engine::kFontSetTexturesCount, &new_count, sizeof(new_count));
        saved.patched = true;
    } else if (saved.vector_page_idx >= 0) {
        const int32_t extra_pages = is_map ? kMaxMapPages : 1;
        for (int32_t p = 0; p < extra_pages; ++p) {
            const size_t slot_idx = static_cast<size_t>(saved.vector_page_idx + p);
            if (slot_idx >= saved.extended_tex.size()) break;
            auto& vp = saved.extended_tex[slot_idx];
            const int32_t want_hnd = is_map ? MapHandleForPage(p) : atlas->SyntheticHandle();
            const int32_t want_w = is_map ? atlas->Width() : virt_atlas_w;
            const int32_t want_h = is_map ? atlas->Height() : virt_atlas_h;
            if (vp.tex_handle != want_hnd || vp.width != want_w || vp.height != want_h) {
                vp.tex_handle = want_hnd;
                vp.width = want_w;
                vp.height = want_h;
            }
        }
    }

    if (!saved.probed) {
        saved.probed = true;
        saved.orig_fallback_sc = g_orig_get_char(font_ptr, 0xFFFFu);
        // Probe Kaiserreich kr_texture_font banner glyph (codepoint 10112, 300x80)
        const engine::SCharacter* kr_probe = g_orig_get_char(font_ptr, 10112u);
        if (kr_probe && kr_probe != saved.orig_fallback_sc &&
            kr_probe->width >= 100 &&
            kr_probe->page_index >= 0 && kr_probe->page_index < saved.orig_tex_count) {
            saved.texture_icon_page = kr_probe->page_index;
            log::Infof("Detected mod texture icon page %d on '%s' (KR/mod sprites preserved)",
                       saved.texture_icon_page, tf.name.c_str());
        }
    }
    tf.active_vector = true;

    auto update_tls = [&](uint32_t pool_idx) {
        if (tf.slot) {
            if (tf.slot->active_set.load(std::memory_order_relaxed) != active_set) {
                tf.slot->BumpEpoch();
                tf.slot->active_set.store(active_set, std::memory_order_release);
            }
            const uint32_t ep = tf.slot->epoch.load(std::memory_order_relaxed);
            tf.slot->mode.store(1, std::memory_order_release);
            if (pool_idx != CharPool::kInvalidIndex) {
                tf.slot->StoreGlyph(ep, codepoint, pool_idx);
            }
            tls->font_ptr = font_ptr;
            tls->active_set = active_set;
            tls->slot = tf.slot;
            tls->global_gen = ggen;
            tls->epoch = ep;
            tls->mode = 1;
        }
    };

    // Automatic mod embedded-icon / sprite / PUA pass-through:
    // Preserves KR kr_texture_font banners & circled icons, TNO PUA glyphs, etc.
    // Also captures vanilla xadvance for UI compact-fit anti-wrapping.
    int32_t orig_xadvance = 0;
    if (!is_map && saved.orig_tex_count >= 1) {
        const engine::SCharacter* orig = g_orig_get_char(font_ptr, codepoint);
        if (orig && orig != saved.orig_fallback_sc) {
            if (orig->xadvance > 0) {
                orig_xadvance = orig->xadvance;
            }
            if (orig->page_index >= 0 && orig->page_index < saved.orig_tex_count) {
                const bool is_mod_icon =
                    (saved.texture_icon_page >= 0 && orig->page_index == saved.texture_icon_page) ||
                    (orig->width > line_h * 2 + 12) ||
                    (orig->height > line_h * 2 + 12) ||
                    (codepoint >= 0xE000u && codepoint <= 0xF8FFu && (orig->width > 0 || orig->height > 0)) ||
                    (orig->xadvance == 0 && orig->width >= line_h);
                if (is_mod_icon) {
                    const uint64_t icon_key = (static_cast<uint64_t>(static_cast<uint32_t>(orig->page_index)) << 32) |
                                              static_cast<uint64_t>(codepoint);
                    auto iit = tf.preserved_icon_map.find(icon_key);
                    if (iit != tf.preserved_icon_map.end()) {
                        const uint32_t existing_idx = iit->second;
                        update_tls(existing_idx);
                        return g_char_pool.Get(existing_idx);
                    }
                    engine::SCharacter copy = *orig;
                    copy.kern_data = nullptr;
                    copy.kern_cap = 0;
                    copy.kern_count = 0;
                    copy.kern_alloc = nullptr;
                    const uint32_t pool_idx = g_char_pool.Alloc(copy);
                    if (pool_idx != CharPool::kInvalidIndex) {
                        tf.preserved_icon_map.emplace(icon_key, pool_idx);
                        ++g_preserved_icon_count;
                        update_tls(pool_idx);
                        return g_char_pool.Get(pool_idx);
                    }
                    return const_cast<engine::SCharacter*>(orig);
                }
            }
        }
    }

    const fonts::GlyphInkMode ink_mode = EffectiveInkMode(tf, g_active_cfg);
    const config::CategoryStyle& style = g_active_cfg.StyleFor(eff_cat);
    const int32_t hires_scale = (is_map && saved.line_height_patched) ? saved.hires_scale : 1;
    const float em_px = ComputeEmPx(style, line_h, base_px);
    const float eff_outline = (ink_mode == fonts::GlyphInkMode::DarkTextNoOutline)
        ? 0.0f
        : std::clamp(style.outline * static_cast<float>(hires_scale), 0.0f, 6.0f);
    const float eff_yoff = style.y_offset * static_cast<float>(hires_scale);

    // For persistent Map atlas, key only by (cat, page_idx, line_h, cp) so baked UV slots stay stable.
    GlyphKey key;
    key.cat = static_cast<int32_t>(eff_cat);
    key.page_idx = saved.vector_page_idx;
    key.ss = (ui_mode << 16) | static_cast<int32_t>(std::lround(ui_render_scale * 100.0f));
    key.line_h = line_h;
    key.cp = codepoint;
    if (!is_map) {
        key.em_q = static_cast<int32_t>(std::lround(em_px * 4.0f));
        key.outline_q = static_cast<int32_t>(std::lround(eff_outline * 10.0f));
        key.yoff_q = static_cast<int32_t>(std::lround(eff_yoff * 4.0f));
        key.ls_q = static_cast<int32_t>(std::lround(style.letter_spacing * 4.0f));
        key.orig_adv = g_active_cfg.fit_orig_advance ? orig_xadvance : 0;
    }

    auto git = cat_state.glyph_map.find(key);
    if (git != cat_state.glyph_map.end()) {
        const uint32_t pool_idx = git->second;
        update_tls(pool_idx);
        return g_char_pool.Get(pool_idx);
    }

    // Check pool capacity BEFORE rasterizing/packing to avoid wasted atlas space.
    if (!g_char_pool.HasCapacity()) {
        const ULONGLONG now_tick = GetTickCount64();
        if (now_tick - g_last_pool_warn_tick >= 10000ULL) {
            g_last_pool_warn_tick = now_tick;
            log::Warnf("CharPool exhausted (allocated=%u, reusable=%u); falling back to original bitmap font",
                       g_char_pool.AllocatedCount(), g_char_pool.ReusableCount());
        }
        return g_orig_get_char(font_ptr, codepoint);
    }

    // Cache miss: rasterize via DirectWrite into CPU memory
    const bool use_ct = !is_map && (ui_mode != 2) && (g_fast_cleartype_mode.load(std::memory_order_acquire) != 0);
    fonts::RasterizedGlyph rg = fonts::RasterizeGlyph(
        style.family,
        style.weight,
        em_px,
        line_h,
        eff_outline,
        eff_yoff,
        g_active_cfg.gamma,
        g_active_cfg.pixel_snap,
        g_active_cfg.map_opacity,
        ink_mode,
        codepoint,
        use_ct,
        ui_render_scale,
        (ui_mode == 2));

    engine::SCharacter sc = {};
    sc.page_index = saved.vector_page_idx;
    sc.x = 0;
    sc.y = 0;
    sc.width = rg.width / ui_virt_div;
    sc.height = rg.height / ui_virt_div;
    sc.xoffset = rg.xoffset;
    sc.yoffset = rg.yoffset;
    sc.xadvance = rg.xadvance;

    const bool is_space = (codepoint == 0x20 || codepoint == 0xA0 || codepoint == 0x3000);
    if (!is_map) {
        int32_t base_adv = rg.xadvance;
        if (g_active_cfg.fit_orig_advance && orig_xadvance > 0 && (is_space || codepoint < 0x2E80u)) {
            const int32_t scaled_orig = std::max(
                1, static_cast<int32_t>(std::lround(static_cast<float>(orig_xadvance) * style.size_scale)));
            if (is_space) {
                base_adv = std::min(base_adv, scaled_orig);
            } else if (base_adv > scaled_orig) {
                const int32_t tightened = std::max(scaled_orig, base_adv - 2);
                if (ui_mode != 1) {
                    sc.xoffset -= (base_adv - tightened) / 2;
                }
                base_adv = tightened;
            }
        }
        sc.xadvance = std::max(1, base_adv + static_cast<int32_t>(std::lround(style.letter_spacing)));
    } else if (!is_space) {
        const int32_t ls_px = static_cast<int32_t>(std::lround(style.letter_spacing * static_cast<float>(hires_scale)));
        sc.xadvance = std::max(std::max(8, rg.xadvance / 2), rg.xadvance + ls_px);
    }

    const uint8_t border_rgb = BorderRgbForMode(ink_mode, eff_outline, use_ct);
    int32_t used_map_page = 0;
    int32_t packed_x = 0;
    int32_t packed_y = 0;
    if (rg.width > 0 && rg.height > 0 && !rg.rgba.empty()) {
        if (is_map) {
            used_map_page = g_active_map_page;
            engine::AtlasPage* pack_atlas = MapAtlasBySlot(used_map_page);
            bool packed = pack_atlas && pack_atlas->Pack(rg.rgba.data(), rg.width, rg.height, packed_x, packed_y, border_rgb);
            while (!packed && g_active_map_page + 1 < kMaxMapPages) {
                const int32_t prev_page = g_active_map_page;
                ++g_active_map_page;
                used_map_page = g_active_map_page;
                auto& ov = g_map_overflow_atlases[static_cast<size_t>(used_map_page - 1)];
                if (!ov) {
                    ov = std::make_unique<engine::AtlasPage>(4096, atlas->Height(), MapHandleForPage(used_map_page), true, 8);
                    g_map_tex_ptrs[static_cast<size_t>(used_map_page)].store(ov->GfxTexPtr(), std::memory_order_release);
                    log::Infof("Map font atlas page %d full; allocated overflow page %d (4096x%d)",
                               prev_page, used_map_page, atlas->Height());
                }
                packed = ov->Pack(rg.rgba.data(), rg.width, rg.height, packed_x, packed_y, border_rgb);
            }
            if (!packed) {
                // Never wipe the persistent Map atlas (3D baked UVs cannot be rebuilt).
                log::Warn("All Map font atlas pages full; keeping existing glyphs intact");
                sc.width = 0;
                sc.height = 0;
            } else {
                sc.page_index = saved.vector_page_idx + used_map_page;
            }
        } else {
            if (!atlas->Pack(rg.rgba.data(), rg.width, rg.height, packed_x, packed_y, border_rgb)) {
                log::Warnf("Font atlas for category '%s' full; resetting page and caches",
                           config::CategoryToSection(eff_cat));
                atlas->Clear();
                RetireCategoryPoolLocked(cat_state);
                for (auto& [fptr, tfont] : g_tracked_fonts) {
                    const config::FontCategory ec = (tfont.category == config::FontCategory::Skip)
                        ? config::FontCategory::Body : tfont.category;
                    if (ec == eff_cat) {
                        if (tfont.slot) tfont.slot->BumpEpoch();
                        engine::InvalidateFontLruCache(fptr);
                    }
                }
                g_global_gen.fetch_add(1, std::memory_order_release);

                if (!atlas->Pack(rg.rgba.data(), rg.width, rg.height, packed_x, packed_y, border_rgb)) {
                    sc.width = 0;
                    sc.height = 0;
                }
            }
        }
        sc.x = packed_x / ui_virt_div;
        sc.y = packed_y / ui_virt_div;
    }

    const uint32_t pool_idx = g_char_pool.Alloc(sc);
    if (pool_idx == CharPool::kInvalidIndex) {
        const ULONGLONG now_tick = GetTickCount64();
        if (now_tick - g_last_pool_warn_tick >= 10000ULL) {
            g_last_pool_warn_tick = now_tick;
            log::Warn("CharPool exhausted; falling back to original bitmap font");
        }
        return g_orig_get_char(font_ptr, codepoint);
    }

    if (is_map && sc.width > 0 && sc.height > 0) {
        g_map_records.push_back({
            codepoint, line_h, base_px, packed_x, packed_y, rg.width, rg.height,
            hires_scale, used_map_page, pool_idx, tf.is_mapname_shader
        });
    }

    cat_state.glyph_map.emplace(key, pool_idx);
    update_tls(pool_idx);
    return g_char_pool.Get(pool_idx);
}

engine::SCharacter* __fastcall HookedGetCharacter(void* font_ptr, uint32_t codepoint) {
    // 1. Never intercept control characters (< 0x20): \n, \r, color/icon markers 0x11..0x1A.
    if (codepoint < 0x20 || !font_ptr || !g_fast_enabled.load(std::memory_order_relaxed)) {
        return g_orig_get_char(font_ptr, codepoint);
    }

    uint8_t* active_set = engine::GetActiveFontSet(font_ptr);
    if (!active_set) {
        return g_orig_get_char(font_ptr, codepoint);
    }

    thread_local TlsFontCache tls;
    const uint32_t ggen = g_global_gen.load(std::memory_order_acquire);

    if (tls.font_ptr == font_ptr && tls.active_set == active_set && tls.global_gen == ggen) {
        if (tls.mode == 2) {
            return g_orig_get_char(font_ptr, codepoint);
        }
        if (tls.mode == 1 && tls.slot) {
            if (engine::SCharacter* hit = tls.slot->LookupGlyph(tls.epoch, codepoint)) {
                return hit;
            }
        }
    }

    return SlowGetCharacter(font_ptr, active_set, codepoint, &tls);
}

engine::GfxTextureDX11* __fastcall HookedGetTexture(void* tex_handler, int32_t handle) {
    if (!g_shutting_down.load(std::memory_order_relaxed) && handle <= engine::kSyntheticHandleBase) {
        engine::AtlasPage* atlas = AtlasForHandle(handle);
        ID3D11Device* dev = overlay::GetDevice();
        ID3D11DeviceContext* ctx = overlay::GetContext();
        if (atlas && dev && ctx) {
            return atlas->EnsureGpuAndFlush(dev, ctx);
        }
        return nullptr;
    }
    return g_orig_get_tex(tex_handler, handle);
}

void __fastcall HookedGfxSetTextureDX11(void* gfx_ctx, uint32_t count,
                                          engine::GfxTextureDX11** textures,
                                          uint32_t stage_mask, int32_t start_slot,
                                          void** samplers) {
    if (g_shutting_down.load(std::memory_order_relaxed) ||
        !g_fast_enabled.load(std::memory_order_relaxed) ||
        (stage_mask & 1u) == 0 || !textures || count == 0 || count > 8) {
        g_orig_set_tex(gfx_ctx, count, textures, stage_mask, start_slot, samplers);
        return;
    }

    const auto* map0 = g_map_tex_ptrs[0].load(std::memory_order_relaxed);
    const auto* map1 = g_map_tex_ptrs[1].load(std::memory_order_relaxed);
    const auto* map2 = g_map_tex_ptrs[2].load(std::memory_order_relaxed);
    const auto* map3 = g_map_tex_ptrs[3].load(std::memory_order_relaxed);
    const auto* ui0 = g_ui_tex_ptrs[0].load(std::memory_order_relaxed);
    const auto* ui1 = g_ui_tex_ptrs[1].load(std::memory_order_relaxed);
    const auto* ui2 = g_ui_tex_ptrs[2].load(std::memory_order_relaxed);

    const int active_mode = g_fast_ui_render_mode.load(std::memory_order_relaxed);
    const bool want_map = g_fast_map_aniso.load(std::memory_order_relaxed);
    const bool want_ui_linear = (active_mode == 2);
    const bool want_ui_point = (active_mode != 2) &&
                               (g_fast_ui_point_sample.load(std::memory_order_relaxed) ||
                                g_fast_cleartype_mode.load(std::memory_order_relaxed) != 0) &&
                               g_tls_allow_ui_point_sample;
    const bool want_ui = want_ui_linear || want_ui_point;
    const engine::GfxTextureDX11* blit_rt = g_tls_blit_rt_ptr;

    if (!want_map && !want_ui && !blit_rt) {
        g_orig_set_tex(gfx_ctx, count, textures, stage_mask, start_slot, samplers);
        return;
    }

    bool any_override = false;
    void* custom_samplers[8] = {};

    for (uint32_t i = 0; i < count; ++i) {
        const auto* tex = textures[i];
        const bool is_blit_rt = (tex && blit_rt && tex == blit_rt);
        const bool is_map_tex = (tex && (tex == map0 || tex == map1 || tex == map2 || tex == map3));
        const bool is_ui_tex = (tex && (tex == ui0 || tex == ui1 || tex == ui2));
        if (is_blit_rt || (is_map_tex && want_map) || (is_ui_tex && want_ui)) {
            if (!g_point_samplers_ready.load(std::memory_order_acquire) ||
                !g_linear_samplers_ready.load(std::memory_order_acquire) ||
                !g_map_aniso_samplers_ready.load(std::memory_order_acquire)) {
                EnsureSamplersCreated(overlay::GetDevice());
            }
            if (!any_override) {
                for (uint32_t j = 0; j < count; ++j) {
                    custom_samplers[j] = samplers ? samplers[j] : nullptr;
                }
                any_override = true;
            }
            const uint32_t slot = (samplers && samplers[i])
                ? *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(samplers[i]) + 0x10)
                : static_cast<uint32_t>(start_slot + static_cast<int32_t>(i));
            if (slot < 16) {
                if (is_blit_rt && g_point_samplers_ready.load(std::memory_order_acquire)) {
                    custom_samplers[i] = &g_point_samplers[slot];
                    g_ui_point_binds.fetch_add(1, std::memory_order_relaxed);
                } else if (is_map_tex && g_map_aniso_samplers_ready.load(std::memory_order_acquire)) {
                    custom_samplers[i] = &g_map_aniso_samplers[slot];
                    g_map_aniso_binds.fetch_add(1, std::memory_order_relaxed);
                } else if (is_ui_tex && want_ui_linear && g_linear_samplers_ready.load(std::memory_order_acquire)) {
                    custom_samplers[i] = &g_linear_samplers[slot];
                } else if (is_ui_tex && want_ui_point && g_point_samplers_ready.load(std::memory_order_acquire)) {
                    custom_samplers[i] = &g_point_samplers[slot];
                    g_ui_point_binds.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }

    if (any_override) {
        g_orig_set_tex(gfx_ctx, count, textures, stage_mask, start_slot, custom_samplers);
        return;
    }
    g_orig_set_tex(gfx_ctx, count, textures, stage_mask, start_slot, samplers);
}

void __fastcall HookedGfxDrawDX11(void* gfx_ctx, int32_t vertex_count, uint32_t start_vertex) {
    if (g_shutting_down.load(std::memory_order_relaxed) || !gfx_ctx) {
        g_orig_gfx_draw(gfx_ctx, vertex_count, start_vertex);
        return;
    }

    const engine::GfxTextureDX11* bound_t0 = nullptr;
    std::memcpy(&bound_t0, reinterpret_cast<const uint8_t*>(gfx_ctx) + 0x20, sizeof(bound_t0));

    const auto* ui0 = g_ui_tex_ptrs[0].load(std::memory_order_relaxed);
    const auto* ui1 = g_ui_tex_ptrs[1].load(std::memory_order_relaxed);
    const auto* ui2 = g_ui_tex_ptrs[2].load(std::memory_order_relaxed);
    const bool is_ui_font_atlas = bound_t0 && (bound_t0 == ui0 || bound_t0 == ui1 || bound_t0 == ui2);
    if (!is_ui_font_atlas) {
        ui_upscaler::ScopedBind upscale(gfx_ctx);
        g_orig_gfx_draw(gfx_ctx, vertex_count, start_vertex);
        return;
    }

    if (!g_fast_enabled.load(std::memory_order_relaxed)) {
        g_orig_gfx_draw(gfx_ctx, vertex_count, start_vertex);
        return;
    }

    const int active_mode = g_fast_ui_render_mode.load(std::memory_order_relaxed);
    const int ct_mode = g_fast_cleartype_mode.load(std::memory_order_relaxed);
    const bool want_scissor_expand = (g_tls_relax_scissor_l > 0 || g_tls_relax_scissor_r > 0);
    if (!want_scissor_expand && active_mode != 2 && ct_mode == 0 && g_logged_ui_probe.load(std::memory_order_relaxed)) {
        g_orig_gfx_draw(gfx_ctx, vertex_count, start_vertex);
        return;
    }

    ID3D11DeviceContext* d3d = nullptr;
    std::memcpy(&d3d, reinterpret_cast<const uint8_t*>(gfx_ctx) + 0x2A0, sizeof(d3d));
    if (!d3d) {
        d3d = overlay::GetContext();
    }
    if (!d3d) {
        g_orig_gfx_draw(gfx_ctx, vertex_count, start_vertex);
        return;
    }

    if (!g_logged_ui_probe.exchange(true, std::memory_order_relaxed)) {
        D3D11_VIEWPORT vp = {};
        UINT n = 1;
        d3d->RSGetViewports(&n, &vp);
        const int32_t rsw = (n > 0) ? static_cast<int32_t>(std::lround(vp.Width)) : 0;
        const int32_t rsh = (n > 0) ? static_cast<int32_t>(std::lround(vp.Height)) : 0;
        g_rs_vp_w.store(rsw, std::memory_order_relaxed);
        g_rs_vp_h.store(rsh, std::memory_order_relaxed);
        log::Infof("UI render probe: RSViewport=%dx%d, FontVP=%dx%d, BackBuffer=%ux%u, MatScale=%.2f, EffScale=%.2f, UiMode=%d",
                   rsw, rsh,
                   g_detected_vp_w.load(std::memory_order_relaxed),
                   g_detected_vp_h.load(std::memory_order_relaxed),
                   overlay::GetWidth(), overlay::GetHeight(),
                   g_detected_mat_scale.load(std::memory_order_relaxed),
                   g_detected_ui_scale.load(std::memory_order_relaxed),
                   active_mode);
    }

    ScopedScissorExpand scissor_expand(d3d, g_tls_relax_scissor_l, g_tls_relax_scissor_r, overlay::GetWidth());

    if (active_mode == 2) {
        if (g_ps_hidpi_2x) {
            ID3D11PixelShader* saved_ps = nullptr;
            d3d->PSGetShader(&saved_ps, nullptr, nullptr);
            d3d->PSSetShader(g_ps_hidpi_2x, nullptr, 0);

            g_orig_gfx_draw(gfx_ctx, vertex_count, start_vertex);

            d3d->PSSetShader(saved_ps, nullptr, 0);
            if (saved_ps) saved_ps->Release();

            g_ui_hidpi_draws.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        g_orig_gfx_draw(gfx_ctx, vertex_count, start_vertex);
        return;
    }

    if (ct_mode == 0) {
        g_orig_gfx_draw(gfx_ctx, vertex_count, start_vertex);
        return;
    }

    if (g_tls_allow_ui_cleartype && (ct_mode == 1 || ct_mode == 2) && g_blend_cleartype) {
        ID3D11PixelShader* ct_ps = (ct_mode == 2) ? g_ps_cleartype_bgr : g_ps_cleartype_rgb;
        if (ct_ps) {
            ID3D11PixelShader* saved_ps = nullptr;
            ID3D11BlendState* saved_blend = nullptr;
            FLOAT saved_factor[4] = {};
            UINT saved_mask = 0;

            d3d->PSGetShader(&saved_ps, nullptr, nullptr);
            d3d->OMGetBlendState(&saved_blend, saved_factor, &saved_mask);

            d3d->PSSetShader(ct_ps, nullptr, 0);
            d3d->OMSetBlendState(g_blend_cleartype, saved_factor, saved_mask);

            g_orig_gfx_draw(gfx_ctx, vertex_count, start_vertex);

            d3d->PSSetShader(saved_ps, nullptr, 0);
            d3d->OMSetBlendState(saved_blend, saved_factor, saved_mask);
            if (saved_ps) saved_ps->Release();
            if (saved_blend) saved_blend->Release();

            g_ui_cleartype_draws.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }

    if (g_ps_cleartype_gray) {
        ID3D11PixelShader* saved_ps = nullptr;
        d3d->PSGetShader(&saved_ps, nullptr, nullptr);
        d3d->PSSetShader(g_ps_cleartype_gray, nullptr, 0);

        g_orig_gfx_draw(gfx_ctx, vertex_count, start_vertex);

        d3d->PSSetShader(saved_ps, nullptr, 0);
        if (saved_ps) saved_ps->Release();

        g_ui_cleartype_fallback_draws.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    g_orig_gfx_draw(gfx_ctx, vertex_count, start_vertex);
}

bool LookupFontAtlasDims(void* font_ptr, float& out_w, float& out_h) {
    if (!font_ptr) return false;
    for (const auto& slot : g_font_slots) {
        if (slot.font_ptr.load(std::memory_order_relaxed) == font_ptr) {
            if (slot.mode.load(std::memory_order_acquire) != 1 || slot.cat_idx == 2) {
                return false;
            }
            const size_t ui_idx = (slot.cat_idx == 1) ? 1 : ((slot.cat_idx == 3) ? 2 : 0);
            const int32_t aw = g_ui_atlas_w[ui_idx].load(std::memory_order_acquire);
            const int32_t ah = g_ui_atlas_h[ui_idx].load(std::memory_order_acquire);
            if (aw > 0 && ah > 0) {
                out_w = static_cast<float>(aw);
                out_h = static_cast<float>(ah);
                return true;
            }
            return false;
        }
    }
    return false;
}

bool TransformQuads2D(const Hoi4TextVertex* src, int32_t count,
                      float atlas_w, float atlas_h,
                      float sx, float sy, bool snap_phys,
                      std::vector<Hoi4TextVertex>& out,
                      uint64_t& transformed_quads) {
    transformed_quads = 0;
    out.assign(src, src + count);
    for (int32_t q = 0; q + 6 <= count; q += 6) {
        Hoi4TextVertex* v = out.data() + q;
        float min_x = v[0].x, max_x = v[0].x;
        float min_y = v[0].y, max_y = v[0].y;
        float min_u = v[0].u, max_u = v[0].u;
        float min_v = v[0].v, max_v = v[0].v;
        for (int k = 1; k < 6; ++k) {
            min_x = std::min(min_x, v[k].x); max_x = std::max(max_x, v[k].x);
            min_y = std::min(min_y, v[k].y); max_y = std::max(max_y, v[k].y);
            min_u = std::min(min_u, v[k].u); max_u = std::max(max_u, v[k].u);
            min_v = std::min(min_v, v[k].v); max_v = std::max(max_v, v[k].v);
        }
        const float w = max_x - min_x;
        const float h = max_y - min_y;
        const float du = max_u - min_u;
        const float dv = max_v - min_v;
        if (w > 0.5f && h > 0.5f && du > 0.0f && dv > 0.0f &&
            std::fabs(du * atlas_w - w) < 0.08f &&
            std::fabs(dv * atlas_h - h) < 0.08f) {
            float nx0, nx1, ny0, ny1;
            if (snap_phys) {
                const float px0 = std::round(min_x * sx);
                const float py1 = std::round(max_y * sy);
                nx0 = px0 / sx;
                nx1 = (px0 + w) / sx;
                ny1 = py1 / sy;
                ny0 = (py1 - h) / sy;
            } else {
                nx0 = min_x;
                nx1 = min_x + (w / sx);
                ny1 = max_y;
                ny0 = max_y - (h / sy);
            }
            for (int k = 0; k < 6; ++k) {
                v[k].x = (std::fabs(v[k].x - min_x) <= std::fabs(v[k].x - max_x)) ? nx0 : nx1;
                v[k].y = (std::fabs(v[k].y - min_y) <= std::fabs(v[k].y - max_y)) ? ny0 : ny1;
            }
            ++transformed_quads;
        }
    }
    return transformed_quads > 0;
}

void __fastcall HookedUpdateVertexBufferDX11(void* gfx_ctx, void* vb, const void* vertices,
                                             int32_t count, int32_t offset, int32_t map_flags) {
    if (!g_shutting_down.load(std::memory_order_relaxed) &&
        g_fast_enabled.load(std::memory_order_relaxed) &&
        g_fast_ui_render_mode.load(std::memory_order_relaxed) == 1 &&
        (g_tls_native_dpi_2d || g_tls_in_vfunc10) &&
        vb && vertices) {
        int32_t stride = 0;
        int32_t max_verts = 0;
        std::memcpy(&stride, reinterpret_cast<const uint8_t*>(vb) + 0x50, sizeof(stride));
        std::memcpy(&max_verts, reinterpret_cast<const uint8_t*>(vb) + 0x54, sizeof(max_verts));
        const int32_t eff_count = (count < 0) ? max_verts : count;
        if (stride == 28 && eff_count >= 6 && (eff_count % 6) == 0 && eff_count <= 65536) {
            float atlas_w = 0.0f;
            float atlas_h = 0.0f;
            if (LookupFontAtlasDims(g_tls_draw_font, atlas_w, atlas_h)) {
                thread_local std::vector<Hoi4TextVertex> scratch;
                const auto* src = reinterpret_cast<const Hoi4TextVertex*>(vertices);
                if (g_tls_native_dpi_2d) {
                    uint64_t tq = 0;
                    if (TransformQuads2D(src, eff_count, atlas_w, atlas_h,
                                         g_tls_scale_x, g_tls_scale_y, g_tls_native_dpi_snap,
                                         scratch, tq)) {
                        g_ui_native_dpi_quads.fetch_add(tq, std::memory_order_relaxed);
                        g_orig_update_vb(gfx_ctx, vb, scratch.data(), count, offset, map_flags);
                        return;
                    }
                } else if (g_tls_in_vfunc10) {
                    const float inv_sx = (g_tls_scale_x > 0.1f) ? (1.0f / g_tls_scale_x) : 1.0f;
                    const float inv_sy = (g_tls_scale_y > 0.1f) ? (1.0f / g_tls_scale_y) : 1.0f;
                    scratch.assign(src, src + eff_count);
                    bool any = false;
                    for (int32_t q = 0; q + 6 <= eff_count; q += 6) {
                        Hoi4TextVertex* v = scratch.data() + q;
                        // In vfunc_10: v[0]=BL, v[1]=TL, v[2]=BR, v[3]=TR, v[4]=BR, v[5]=TL
                        const float dx_r = v[3].x - v[1].x;
                        const float dy_r = v[3].y - v[1].y;
                        const float dz_r = v[3].z - v[1].z;
                        const float dx_d = v[0].x - v[1].x;
                        const float dy_d = v[0].y - v[1].y;
                        const float dz_d = v[0].z - v[1].z;
                        if (std::fabs(v[1].u - v[5].u) < 1e-6f && std::fabs(v[1].v - v[5].v) < 1e-6f &&
                            std::fabs(v[2].u - v[4].u) < 1e-6f && std::fabs(v[2].v - v[4].v) < 1e-6f) {
                            const float rx = dx_r * inv_sx, ry = dy_r * inv_sx, rz = dz_r * inv_sx;
                            const float dx = dx_d * inv_sy, dy = dy_d * inv_sy, dz = dz_d * inv_sy;
                            v[0].x = v[1].x + dx; v[0].y = v[1].y + dy; v[0].z = v[1].z + dz;
                            v[3].x = v[1].x + rx; v[3].y = v[1].y + ry; v[3].z = v[1].z + rz;
                            v[2].x = v[1].x + rx + dx; v[2].y = v[1].y + ry + dy; v[2].z = v[1].z + rz + dz;
                            v[4].x = v[2].x; v[4].y = v[2].y; v[4].z = v[2].z;
                            v[5].x = v[1].x; v[5].y = v[1].y; v[5].z = v[1].z;
                            any = true;
                        }
                    }
                    if (any) {
                        g_orig_update_vb(gfx_ctx, vb, scratch.data(), count, offset, map_flags);
                        return;
                    }
                }
            }
        }
    }
    g_orig_update_vb(gfx_ctx, vb, vertices, count, offset, map_flags);
}

void* __fastcall HookedCreateVertexBufferDX11(void* gfx_device, const void* init_data,
                                              int32_t vertex_count, int32_t vertex_stride,
                                              uint8_t is_dynamic, const void* debug_name) {
    if (!g_shutting_down.load(std::memory_order_relaxed) &&
        g_fast_enabled.load(std::memory_order_relaxed) &&
        g_fast_ui_render_mode.load(std::memory_order_relaxed) == 1 &&
        g_tls_in_vfunc09 && init_data && vertex_stride == 28 &&
        vertex_count >= 6 && (vertex_count % 6) == 0 && vertex_count <= 65536) {
        float atlas_w = 0.0f;
        float atlas_h = 0.0f;
        if (LookupFontAtlasDims(g_tls_draw_font, atlas_w, atlas_h)) {
            thread_local std::vector<Hoi4TextVertex> scratch;
            uint64_t tq = 0;
            if (TransformQuads2D(reinterpret_cast<const Hoi4TextVertex*>(init_data), vertex_count,
                                 atlas_w, atlas_h, g_tls_scale_x, g_tls_scale_y, g_tls_vfunc09_rt_active,
                                 scratch, tq)) {
                g_ui_native_dpi_quads.fetch_add(tq, std::memory_order_relaxed);
                return g_orig_create_vb(gfx_device, scratch.data(), vertex_count, vertex_stride, is_dynamic, debug_name);
            }
        }
    }
    return g_orig_create_vb(gfx_device, init_data, vertex_count, vertex_stride, is_dynamic, debug_name);
}

engine::GfxTextureDX11* __fastcall HookedGfxCreateRenderTargetDX11(
    void* gfx_dev, int32_t width, int32_t height, int32_t format,
    int32_t depth_flag, int32_t msaa_samples, const void* debug_name) {
    if (!g_shutting_down.load(std::memory_order_relaxed) &&
        g_fast_enabled.load(std::memory_order_relaxed) &&
        g_tls_in_vfunc09 && g_tls_vfunc09_want_upscale &&
        width > 0 && height > 0) {
        const int32_t phys_w = static_cast<int32_t>(std::lround(static_cast<float>(width) * g_tls_vfunc09_vp_sx));
        const int32_t phys_h = static_cast<int32_t>(std::lround(static_cast<float>(height) * g_tls_vfunc09_vp_sy));
        if (phys_w > width && phys_h > height && phys_w <= 8192 && phys_h <= 8192) {
            engine::GfxTextureDX11* rt = g_orig_create_rt(
                gfx_dev, phys_w, phys_h, format, depth_flag, msaa_samples, debug_name);
            if (rt) {
                RegisterTooltipRt(rt, width, height, phys_w, phys_h);
                g_tls_vfunc09_rt_active = true;
                g_tls_scale_x = static_cast<float>(phys_w) / static_cast<float>(width);
                g_tls_scale_y = static_cast<float>(phys_h) / static_cast<float>(height);
                if (g_fast_ui_render_mode.load(std::memory_order_relaxed) == 1) {
                    g_tls_allow_ui_point_sample = true;
                    g_tls_allow_ui_cleartype = g_tls_vfunc09_allow_ct;
                }
                g_ui_tooltip_rt_upscaled.fetch_add(1, std::memory_order_relaxed);
                if (!g_logged_tooltip_rt_upscale.exchange(true, std::memory_order_relaxed)) {
                    log::Infof("Upscaled tooltip RT: %dx%d -> %dx%d (scale=%.2fx, ct=%d)",
                               width, height, phys_w, phys_h, g_tls_scale_x,
                               g_tls_vfunc09_allow_ct ? 1 : 0);
                }
                return rt;
            }
        }
    }
    return g_orig_create_rt(gfx_dev, width, height, format, depth_flag, msaa_samples, debug_name);
}

void __fastcall HookedGfxGetTextureDescDX11(const engine::GfxTextureDX11* tex, uint32_t* out_desc) {
    if (g_shutting_down.load(std::memory_order_relaxed) || !g_tls_in_vfunc09 || !tex || !out_desc) {
        g_orig_get_tex_desc(tex, out_desc);
        return;
    }
    g_orig_get_tex_desc(tex, out_desc);
    if (g_tls_vfunc09_want_upscale) {
        int32_t lw = 0, lh = 0, pw = 0, ph = 0;
        if (LookupTooltipRt(tex, lw, lh, pw, ph) &&
            std::lround(static_cast<float>(lw) * g_tls_vfunc09_vp_sx) == pw &&
            std::lround(static_cast<float>(lh) * g_tls_vfunc09_vp_sy) == ph) {
            out_desc[0] = static_cast<uint32_t>(lw);
            out_desc[1] = static_cast<uint32_t>(lh);
            g_tls_vfunc09_rt_active = true;
            g_tls_scale_x = static_cast<float>(pw) / static_cast<float>(lw);
            g_tls_scale_y = static_cast<float>(ph) / static_cast<float>(lh);
            if (g_fast_ui_render_mode.load(std::memory_order_relaxed) == 1) {
                g_tls_allow_ui_point_sample = true;
                g_tls_allow_ui_cleartype = g_tls_vfunc09_allow_ct;
            }
        } else {
            // Force vfunc_09 to destroy stale 1.0x or old-scale RT and recreate at current Native-DPI.
            out_desc[0] = 0;
            out_desc[1] = 0;
        }
    }
}

void __fastcall HookedGfxDestroyTextureDX11(engine::GfxTextureDX11* tex) {
    if (tex) {
        UnregisterTooltipRt(tex);
    }
    g_orig_destroy_tex(tex);
}

void __fastcall HookedCTextSpriteRender(void* self, void* gfx_ctx, void* shader_bundle, void* cb0,
                                        const float* world_mat, float time, float anim_time,
                                        int32_t frame, void* extra) {
    if (!g_shutting_down.load(std::memory_order_relaxed) &&
        g_fast_enabled.load(std::memory_order_relaxed) &&
        self) {
        const engine::GfxTextureDX11* rt = nullptr;
        std::memcpy(&rt, reinterpret_cast<const uint8_t*>(self) + 0x230, sizeof(rt));
        int32_t lw = 0, lh = 0, pw = 0, ph = 0;
        if (rt && LookupTooltipRt(rt, lw, lh, pw, ph)) {
            const int32_t vp_w = g_detected_vp_w.load(std::memory_order_relaxed);
            const int32_t vp_h = g_detected_vp_h.load(std::memory_order_relaxed);
            const uint32_t bb_w = overlay::GetWidth();
            const uint32_t bb_h = overlay::GetHeight();
            float rot = 0.0f;
            int32_t num_frames = 1;
            std::memcpy(&rot, reinterpret_cast<const uint8_t*>(self) + 0x120, sizeof(rot));
            std::memcpy(&num_frames, reinterpret_cast<const uint8_t*>(self) + 0x248, sizeof(num_frames));

            const bool unit_mat = (world_mat != nullptr &&
                                   std::fabs(world_mat[0] - 1.0f) < 0.002f &&
                                   std::fabs(world_mat[5] - 1.0f) < 0.002f &&
                                   std::fabs(world_mat[1]) < 0.002f &&
                                   std::fabs(world_mat[4]) < 0.002f &&
                                   std::fabs(world_mat[15] - 1.0f) < 0.002f);

            if (unit_mat && std::fabs(rot) < 0.001f && num_frames <= 1 &&
                vp_w > 0 && vp_h > 0 && bb_w > 0 && bb_h > 0) {
                const float vp_sx = static_cast<float>(bb_w) / static_cast<float>(vp_w);
                const float vp_sy = static_cast<float>(bb_h) / static_cast<float>(vp_h);
                float snapped[16];
                std::memcpy(snapped, world_mat, sizeof(snapped));
                snapped[0]  = static_cast<float>(pw) / (static_cast<float>(lw) * vp_sx);
                snapped[5]  = static_cast<float>(ph) / (static_cast<float>(lh) * vp_sy);
                snapped[12] = std::round(world_mat[12] * vp_sx) / vp_sx;
                snapped[13] = std::round(world_mat[13] * vp_sy) / vp_sy;

                const engine::GfxTextureDX11* const prev_blit_rt = g_tls_blit_rt_ptr;
                g_tls_blit_rt_ptr = rt;
                g_orig_text_sprite_render(self, gfx_ctx, shader_bundle, cb0, snapped, time, anim_time, frame, extra);
                g_tls_blit_rt_ptr = prev_blit_rt;
                g_ui_tooltip_rt_blits.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
    }
    g_orig_text_sprite_render(self, gfx_ctx, shader_bundle, cb0, world_mat, time, anim_time, frame, extra);
}

void* __fastcall HookedRenderTextToTex(void* font_ptr, void* p2, void* p3, int32_t* p4, int32_t* p5,
                                       void* p6, void* p7, int32_t p8, int32_t p9, int32_t* p10,
                                       int32_t p11, uint8_t p12, int32_t p13, void* p14, uint8_t p15) {
    if (!g_shutting_down.load(std::memory_order_relaxed) &&
        g_fast_enabled.load(std::memory_order_relaxed) &&
        font_ptr) {
        g_ui_vfunc09_calls.fetch_add(1, std::memory_order_relaxed);
        if (!g_logged_vfunc09.exchange(true, std::memory_order_relaxed)) {
            log::Infof("vfunc_09 RenderTextToTexture called (font=0x%p)", font_ptr);
        }

        int32_t vp_w = 0;
        int32_t vp_h = 0;
        std::memcpy(&vp_w, reinterpret_cast<const uint8_t*>(font_ptr) + 0x50, sizeof(vp_w));
        std::memcpy(&vp_h, reinterpret_cast<const uint8_t*>(font_ptr) + 0x54, sizeof(vp_h));
        const uint32_t bb_w = overlay::GetWidth();
        const uint32_t bb_h = overlay::GetHeight();
        float vp_sx = g_fast_active_ui_scale.load(std::memory_order_relaxed);
        float vp_sy = vp_sx;
        if (vp_w > 0 && vp_h > 0 && bb_w > 0 && bb_h > 0) {
            vp_sx = static_cast<float>(bb_w) / static_cast<float>(vp_w);
            vp_sy = static_cast<float>(bb_h) / static_cast<float>(vp_h);
        }

        const int active_mode = g_fast_ui_render_mode.load(std::memory_order_relaxed);
        const bool want_upscale = (active_mode == 1 || active_mode == 2) &&
                                  (std::max(vp_sx, vp_sy) > 1.02f) &&
                                  (g_target_create_rt != nullptr);
        bool allow_ct = false;
        if (active_mode == 1 && g_fast_cleartype_mode.load(std::memory_order_relaxed) != 0 && p7 != nullptr) {
            const auto* bg_tex = reinterpret_cast<const engine::GfxTextureDX11*>(p7);
            if (bg_tex->width >= 24 && bg_tex->height >= 24) {
                allow_ct = true;
            }
        }

        const bool prev_in = g_tls_in_vfunc09;
        void* const prev_font = g_tls_draw_font;
        const float prev_sx = g_tls_scale_x;
        const float prev_sy = g_tls_scale_y;
        const bool prev_pt = g_tls_allow_ui_point_sample;
        const bool prev_ct = g_tls_allow_ui_cleartype;
        const bool prev_want_upscale = g_tls_vfunc09_want_upscale;
        const bool prev_rt_active = g_tls_vfunc09_rt_active;
        const bool prev_allow_ct = g_tls_vfunc09_allow_ct;
        const float prev_vp_sx = g_tls_vfunc09_vp_sx;
        const float prev_vp_sy = g_tls_vfunc09_vp_sy;

        g_tls_in_vfunc09 = true;
        g_tls_draw_font = font_ptr;
        g_tls_scale_x = vp_sx;
        g_tls_scale_y = vp_sy;
        g_tls_allow_ui_point_sample = false;
        g_tls_allow_ui_cleartype = false;
        g_tls_vfunc09_want_upscale = want_upscale;
        g_tls_vfunc09_rt_active = false;
        g_tls_vfunc09_allow_ct = allow_ct;
        g_tls_vfunc09_vp_sx = vp_sx;
        g_tls_vfunc09_vp_sy = vp_sy;

        void* ret = g_orig_render_text_to_tex(font_ptr, p2, p3, p4, p5, p6, p7, p8, p9, p10, p11, p12, p13, p14, p15);

        g_tls_vfunc09_vp_sy = prev_vp_sy;
        g_tls_vfunc09_vp_sx = prev_vp_sx;
        g_tls_vfunc09_allow_ct = prev_allow_ct;
        g_tls_vfunc09_rt_active = prev_rt_active;
        g_tls_vfunc09_want_upscale = prev_want_upscale;
        g_tls_allow_ui_cleartype = prev_ct;
        g_tls_allow_ui_point_sample = prev_pt;
        g_tls_in_vfunc09 = prev_in;
        g_tls_draw_font = prev_font;
        g_tls_scale_x = prev_sx;
        g_tls_scale_y = prev_sy;
        return ret;
    }
    return g_orig_render_text_to_tex(font_ptr, p2, p3, p4, p5, p6, p7, p8, p9, p10, p11, p12, p13, p14, p15);
}

void __fastcall HookedDrawText3D(void* font_ptr, void* p2, int32_t p3, int32_t p4,
                                 void* p5, void* p6, void* p7, float p8, float p9,
                                 void* p10, void* p11, int32_t p12) {
    if (!g_shutting_down.load(std::memory_order_relaxed) &&
        g_fast_enabled.load(std::memory_order_relaxed) &&
        font_ptr && g_fast_ui_render_mode.load(std::memory_order_relaxed) == 1) {
        const bool prev_in = g_tls_in_vfunc10;
        void* const prev_font = g_tls_draw_font;
        const float prev_sx = g_tls_scale_x;
        const float prev_sy = g_tls_scale_y;
        const float s = g_fast_active_ui_scale.load(std::memory_order_relaxed);
        g_tls_in_vfunc10 = true;
        g_tls_draw_font = font_ptr;
        g_tls_scale_x = s;
        g_tls_scale_y = s;
        g_orig_draw_text_3d(font_ptr, p2, p3, p4, p5, p6, p7, p8, p9, p10, p11, p12);
        g_tls_in_vfunc10 = prev_in;
        g_tls_draw_font = prev_font;
        g_tls_scale_x = prev_sx;
        g_tls_scale_y = prev_sy;
        return;
    }
    g_orig_draw_text_3d(font_ptr, p2, p3, p4, p5, p6, p7, p8, p9, p10, p11, p12);
}

void __fastcall HookedTruncateOrWrapText(void* font_ptr, void* in_str, void* out_str,
                                        int32_t max_width, int32_t max_height, int32_t* border,
                                        uint8_t f30, uint8_t f38, uint8_t f40, uint8_t parse_codes) {
    if (!g_shutting_down.load(std::memory_order_relaxed) &&
        g_tls_vfunc19_relax_w > max_width) {
        max_width = g_tls_vfunc19_relax_w;
        g_ui_topbar_relaxed_settexts.fetch_add(1, std::memory_order_relaxed);
    }
    g_orig_truncate_wrap(font_ptr, in_str, out_str, max_width, max_height, border, f30, f38, f40, parse_codes);
}

void __fastcall HookedInstantTextSetText(void* obj, void* new_text) {
    if (!g_shutting_down.load(std::memory_order_relaxed) &&
        g_fast_enabled.load(std::memory_order_relaxed) &&
        g_fast_topbar_no_wrap.load(std::memory_order_relaxed) &&
        obj && new_text) {
        const auto* p = reinterpret_cast<const uint8_t*>(obj);
        float world_x = 0.0f;
        float world_y = 0.0f;
        int32_t local_y = 0;
        int32_t parent_h = 0;
        int32_t max_w = 0;
        int32_t max_h = 0;
        int32_t anchor = 0;
        uint8_t flags = 0;
        std::memcpy(&world_x,  p + 0xC0,  sizeof(world_x));
        std::memcpy(&world_y,  p + 0xC4,  sizeof(world_y));
        std::memcpy(&local_y,  p + 0x204, sizeof(local_y));
        std::memcpy(&parent_h, p + 0x21C, sizeof(parent_h));
        std::memcpy(&max_w,    p + 0x220, sizeof(max_w));
        std::memcpy(&max_h,    p + 0x224, sizeof(max_h));
        std::memcpy(&anchor,   p + 0x228, sizeof(anchor));
        std::memcpy(&flags,    p + 0x238, sizeof(flags));

        if (max_w > 0 && max_w <= 240 && max_h > 0 && max_h <= 36) {
            const bool unpositioned_ctor_truncate = ((flags & 0x20u) != 0) &&
                                                    (world_x == 0.0f && world_y == 0.0f);
            if (!unpositioned_ctor_truncate) {
                const float screen_y = ComputeScreenYDown(world_y, local_y, 0, parent_h, anchor);
                if (screen_y >= -12.0f && screen_y <= 82.0f &&
                    IsShortSingleLineMsvcString(new_text, 96)) {
                    const int32_t prev_w = g_tls_vfunc19_relax_w;
                    g_tls_vfunc19_relax_w = max_w + ComputeTopbarExtraWidth(max_w);
                    g_orig_instant_set_text(obj, new_text);
                    g_tls_vfunc19_relax_w = prev_w;
                    return;
                }
            }
        }
    }
    g_orig_instant_set_text(obj, new_text);
}

void __fastcall HookedDrawText2D(void* font_ptr, void* text_str,
                                 int32_t align_x, int32_t align_y, int32_t anchor,
                                 const float* matrix, int32_t* rect, int32_t* border,
                                 int32_t* parent_sz, int32_t shader_id, uint8_t parse_codes) {
    if (!g_shutting_down.load(std::memory_order_relaxed) &&
        g_fast_enabled.load(std::memory_order_relaxed) &&
        font_ptr) {
        int32_t vp_w = 0;
        int32_t vp_h = 0;
        std::memcpy(&vp_w, reinterpret_cast<const uint8_t*>(font_ptr) + 0x50, sizeof(vp_w));
        std::memcpy(&vp_h, reinterpret_cast<const uint8_t*>(font_ptr) + 0x54, sizeof(vp_h));
        const uint32_t bb_w = overlay::GetWidth();
        const uint32_t bb_h = overlay::GetHeight();

        const bool is_1to1 = (bb_w > 0 && bb_h > 0 &&
                              static_cast<uint32_t>(vp_w) == bb_w &&
                              static_cast<uint32_t>(vp_h) == bb_h);
        g_ui_1to1_detected.store(is_1to1, std::memory_order_relaxed);

        bool unit_mat = true;
        float mat_sx = 1.0f;
        float mat_sy = 1.0f;
        if (matrix != nullptr) {
            mat_sx = std::fabs(matrix[0]);
            mat_sy = std::fabs(matrix[5]);
            unit_mat = (std::fabs(matrix[0] - 1.0f) < 0.002f &&
                        std::fabs(matrix[5] - 1.0f) < 0.002f &&
                        std::fabs(matrix[1]) < 0.002f &&
                        std::fabs(matrix[4]) < 0.002f &&
                        std::fabs(matrix[15] - 1.0f) < 0.002f);
        }

        float vp_sx = 1.0f;
        float vp_sy = 1.0f;
        const int active_mode = g_fast_ui_render_mode.load(std::memory_order_relaxed);
        if (vp_w > 0 && vp_h > 0 && bb_w > 0 && bb_h > 0) {
            vp_sx = static_cast<float>(bb_w) / static_cast<float>(vp_w);
            vp_sy = static_cast<float>(bb_h) / static_cast<float>(vp_h);
            float eff_scale = std::max(vp_sx, vp_sy);
            const bool valid_axis_mat = (matrix == nullptr) ||
                (std::fabs(matrix[1]) < 0.002f &&
                 std::fabs(matrix[4]) < 0.002f &&
                 mat_sx >= 0.5f && mat_sx <= 4.0f &&
                 std::fabs(mat_sx - mat_sy) < 0.05f);
            if (valid_axis_mat) {
                eff_scale = std::max(vp_sx * mat_sx, vp_sy * mat_sy);
                g_detected_mat_scale.store(mat_sx, std::memory_order_relaxed);
            }
            g_detected_vp_w.store(vp_w, std::memory_order_relaxed);
            g_detected_vp_h.store(vp_h, std::memory_order_relaxed);
            g_detected_ui_scale.store(eff_scale, std::memory_order_relaxed);

            const int hidpi_mode = g_fast_ui_hidpi_mode.load(std::memory_order_relaxed);
            const int want_mode = (hidpi_mode == 2) ? 2 :
                                  ((hidpi_mode == 1 && eff_scale > 1.02f) ? (g_target_update_vb ? 1 : 2) : 0);
            if (want_mode != active_mode ||
                (want_mode == 1 && std::fabs(eff_scale - g_fast_active_ui_scale.load(std::memory_order_relaxed)) > 0.015f)) {
                g_need_ui_rebuild.store(true, std::memory_order_release);
            }
        }

        int32_t relaxed_rect[4] = {};
        int32_t* pass_rect = rect;
        LONG scissor_pad_l = 0;
        LONG scissor_pad_r = 0;
        if (g_fast_topbar_no_wrap.load(std::memory_order_relaxed) &&
            unit_mat && matrix != nullptr && rect != nullptr &&
            rect[2] > 0 && rect[2] <= 240 && rect[3] > 0 && rect[3] <= 36) {
            const int32_t border_y = border ? border[1] : 0;
            const int32_t parent_h = parent_sz ? parent_sz[1] : vp_h;
            const float screen_y = ComputeScreenYDown(matrix[13], rect[1], border_y, parent_h, anchor);
            if (screen_y >= -12.0f && screen_y <= 82.0f &&
                IsShortSingleLineMsvcString(text_str, 96)) {
                const int32_t extra_w = ComputeTopbarExtraWidth(rect[2]);
                relaxed_rect[0] = rect[0];
                relaxed_rect[1] = rect[1];
                relaxed_rect[2] = rect[2] + extra_w;
                relaxed_rect[3] = rect[3];
                if (align_x == 1) {
                    relaxed_rect[0] -= extra_w;
                    scissor_pad_l = static_cast<LONG>(std::lround(static_cast<float>(extra_w) * vp_sx)) + 2;
                } else if (align_x == 2) {
                    relaxed_rect[0] -= extra_w / 2;
                    const LONG half_pad = static_cast<LONG>(std::lround(static_cast<float>(extra_w / 2) * vp_sx)) + 2;
                    scissor_pad_l = half_pad;
                    scissor_pad_r = half_pad;
                } else {
                    scissor_pad_r = static_cast<LONG>(std::lround(static_cast<float>(extra_w) * vp_sx)) + 2;
                }
                pass_rect = relaxed_rect;
                g_ui_topbar_relaxed_draws.fetch_add(1, std::memory_order_relaxed);
            }
        }

        const int ct_mode = g_fast_cleartype_mode.load(std::memory_order_relaxed);
        if (active_mode == 1) {
            float snapped[16];
            const float* pass_mat = matrix;
            if (unit_mat && matrix != nullptr && vp_sx > 0.1f && vp_sy > 0.1f) {
                std::memcpy(snapped, matrix, sizeof(snapped));
                snapped[12] = std::round(matrix[12] * vp_sx) / vp_sx;
                snapped[13] = std::round(matrix[13] * vp_sy) / vp_sy;
                pass_mat = snapped;
                g_ui_snapped_draws.fetch_add(1, std::memory_order_relaxed);
            }

            void* const prev_font = g_tls_draw_font;
            const bool prev_n2d = g_tls_native_dpi_2d;
            const bool prev_nsnap = g_tls_native_dpi_snap;
            const float prev_sx = g_tls_scale_x;
            const float prev_sy = g_tls_scale_y;
            const bool prev_pt = g_tls_allow_ui_point_sample;
            const bool prev_ct = g_tls_allow_ui_cleartype;
            ScopedTlsScissorPad scissor_guard(scissor_pad_l, scissor_pad_r);

            g_tls_draw_font = font_ptr;
            g_tls_native_dpi_2d = true;
            g_tls_native_dpi_snap = unit_mat;
            g_tls_scale_x = vp_sx;
            g_tls_scale_y = vp_sy;
            g_tls_allow_ui_point_sample = unit_mat;
            g_tls_allow_ui_cleartype = (unit_mat && ct_mode != 0);

            g_orig_draw_text_2d(font_ptr, text_str, align_x, align_y, anchor,
                                pass_mat, pass_rect, border, parent_sz, shader_id, parse_codes);

            g_tls_allow_ui_cleartype = prev_ct;
            g_tls_allow_ui_point_sample = prev_pt;
            g_tls_scale_y = prev_sy;
            g_tls_scale_x = prev_sx;
            g_tls_native_dpi_snap = prev_nsnap;
            g_tls_native_dpi_2d = prev_n2d;
            g_tls_draw_font = prev_font;
            return;
        }

        const bool want_1to1 = (active_mode == 0) &&
                               (g_fast_ui_point_sample.load(std::memory_order_relaxed) || (ct_mode != 0));
        if (want_1to1 && is_1to1 && unit_mat) {
            float snapped[16];
            const float* pass_mat = matrix;
            if (matrix != nullptr) {
                std::memcpy(snapped, matrix, sizeof(snapped));
                snapped[12] = std::round(matrix[12]);
                snapped[13] = std::round(matrix[13]);
                pass_mat = snapped;
            }
            g_ui_snapped_draws.fetch_add(1, std::memory_order_relaxed);
            const bool prev_pt = g_tls_allow_ui_point_sample;
            const bool prev_ct = g_tls_allow_ui_cleartype;
            ScopedTlsScissorPad scissor_guard(scissor_pad_l, scissor_pad_r);
            g_tls_allow_ui_point_sample = true;
            g_tls_allow_ui_cleartype = (ct_mode != 0);
            g_orig_draw_text_2d(font_ptr, text_str, align_x, align_y, anchor,
                                pass_mat, pass_rect, border, parent_sz, shader_id, parse_codes);
            g_tls_allow_ui_cleartype = prev_ct;
            g_tls_allow_ui_point_sample = prev_pt;
            return;
        }

        ScopedTlsScissorPad scissor_guard(scissor_pad_l, scissor_pad_r);
        g_orig_draw_text_2d(font_ptr, text_str, align_x, align_y, anchor,
                            matrix, pass_rect, border, parent_sz, shader_id, parse_codes);
        return;
    }
    g_orig_draw_text_2d(font_ptr, text_str, align_x, align_y, anchor,
                        matrix, rect, border, parent_sz, shader_id, parse_codes);
}

void __fastcall HookedGetTextSize(void* font_ptr, const uint32_t* text_utf32,
                                  int32_t text_len, int32_t max_width,
                                  int32_t* border, int32_t* out_size, uint8_t flags) {
    if (!g_shutting_down.load(std::memory_order_relaxed) &&
        g_fast_enabled.load(std::memory_order_relaxed) &&
        g_fast_map_hires.load(std::memory_order_relaxed) &&
        font_ptr) {
        thread_local void* tls_checked_font = nullptr;
        if (tls_checked_font != font_ptr) {
            bool need_slow = true;
            for (const auto& slot : g_font_slots) {
                if (slot.font_ptr.load(std::memory_order_relaxed) == font_ptr) {
                    if (slot.map_checked.load(std::memory_order_acquire) != 0 && slot.cat_idx != 2) {
                        need_slow = false;
                        tls_checked_font = font_ptr;
                    }
                    break;
                }
            }
            if (need_slow) {
                EnsureMapHiResPatched(font_ptr);
            }
        }
    }
    g_orig_get_text_size(font_ptr, text_utf32, text_len, max_width, border, out_size, flags);
}

void __fastcall HookedFontDtor(void* font_ptr) {
    if (!g_shutting_down.load(std::memory_order_relaxed) && font_ptr) {
        std::lock_guard<std::mutex> lock(g_engine_mutex);
        auto it = g_tracked_fonts.find(font_ptr);
        if (it != g_tracked_fonts.end()) {
            RestoreAllFontSets(it->second);
            if (it->second.slot) {
                it->second.slot->mode.store(0, std::memory_order_release);
                it->second.slot->map_checked.store(0, std::memory_order_release);
                it->second.slot->font_ptr.store(nullptr, std::memory_order_release);
                it->second.slot->active_set.store(nullptr, std::memory_order_release);
                it->second.slot->BumpEpoch();
            }
            g_tracked_fonts.erase(it);
            g_global_gen.fetch_add(1, std::memory_order_release);
        }
    }
    g_orig_dtor(font_ptr);
}

} // namespace

bool InstallHooks(const rtti::VTableInfo* cbitmapfont_vt) {
    if (g_hooks_active.load()) return true;

    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    size_t get_char_cnt = 0;
    size_t get_tex_cnt = 0;

    const uintptr_t get_char_va = rtti::ScanPatternUnique(kSigGetCharacter, &get_char_cnt);
    const uintptr_t get_tex_va  = rtti::ScanPatternUnique(kSigGetTexture, &get_tex_cnt);
    const uintptr_t dtor_va     = ResolveDtorFromVTable(cbitmapfont_vt);

    if (!get_char_va) {
        g_status_note = "GetCharacter signature mismatch (count=" + std::to_string(get_char_cnt) + "); sleeping safely";
        log::Warn(g_status_note);
        return false;
    }
    if (!get_tex_va) {
        g_status_note = "GetTexture signature mismatch (count=" + std::to_string(get_tex_cnt) + "); sleeping safely";
        log::Warn(g_status_note);
        return false;
    }
    if (!dtor_va) {
        g_status_note = "~CBitmapFont resolve failed from vtable[0]; sleeping safely";
        log::Warn(g_status_note);
        return false;
    }

    g_get_char_rva = get_char_va - base;
    g_get_tex_rva  = get_tex_va - base;
    g_dtor_rva     = dtor_va - base;

    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
        g_status_note = "MH_Initialize failed";
        log::Errorf("FontEngine MH_Initialize failed: %d", static_cast<int>(st));
        return false;
    }

    g_target_get_char = reinterpret_cast<void*>(get_char_va);
    g_target_get_tex  = reinterpret_cast<void*>(get_tex_va);
    g_target_dtor     = reinterpret_cast<void*>(dtor_va);

    auto hook_one = [](void* target, void* detour, void** orig, const char* name) -> bool {
        MH_STATUS s = MH_CreateHook(target, detour, orig);
        if (s != MH_OK) {
            log::Errorf("MH_CreateHook(%s) failed: %d", name, static_cast<int>(s));
            return false;
        }
        s = MH_EnableHook(target);
        if (s != MH_OK) {
            log::Errorf("MH_EnableHook(%s) failed: %d", name, static_cast<int>(s));
            return false;
        }
        return true;
    };

    if (!hook_one(g_target_get_char, reinterpret_cast<void*>(&HookedGetCharacter),
                  reinterpret_cast<void**>(&g_orig_get_char), "GetCharacter") ||
        !hook_one(g_target_get_tex, reinterpret_cast<void*>(&HookedGetTexture),
                  reinterpret_cast<void**>(&g_orig_get_tex), "GetTexture") ||
        !hook_one(g_target_dtor, reinterpret_cast<void*>(&HookedFontDtor),
                  reinterpret_cast<void**>(&g_orig_dtor), "~CBitmapFont")) {
        g_status_note = "MinHook attach failed";
        return false;
    }

    size_t set_tex_cnt = 0;
    const uintptr_t set_tex_va = rtti::ScanPatternUnique(kSigGfxSetTextureDX11, &set_tex_cnt);
    if (set_tex_va) {
        g_target_set_tex = reinterpret_cast<void*>(set_tex_va);
        if (hook_one(g_target_set_tex, reinterpret_cast<void*>(&HookedGfxSetTextureDX11),
                     reinterpret_cast<void**>(&g_orig_set_tex), "DX11_SetTex")) {
            g_set_tex_dx11_rva = set_tex_va - base;
        } else {
            g_target_set_tex = nullptr;
        }
    } else {
        log::Warnf("DX11_SetTex signature mismatch (count=%zu); sampler overrides disabled", set_tex_cnt);
    }

    if (cbitmapfont_vt && cbitmapfont_vt->slots.size() > 18) {
        const uintptr_t draw_2d_va = base + cbitmapfont_vt->slots[11];
        const uintptr_t get_ts_va  = base + cbitmapfont_vt->slots[18];

        g_target_draw_text_2d = reinterpret_cast<void*>(draw_2d_va);
        if (hook_one(g_target_draw_text_2d, reinterpret_cast<void*>(&HookedDrawText2D),
                     reinterpret_cast<void**>(&g_orig_draw_text_2d), "DrawText2D")) {
            g_draw_2d_rva = cbitmapfont_vt->slots[11];
        } else {
            g_target_draw_text_2d = nullptr;
        }

        g_target_get_text_size = reinterpret_cast<void*>(get_ts_va);
        if (hook_one(g_target_get_text_size, reinterpret_cast<void*>(&HookedGetTextSize),
                     reinterpret_cast<void**>(&g_orig_get_text_size), "GetTextSize")) {
            g_get_text_size_rva = cbitmapfont_vt->slots[18];
        } else {
            g_target_get_text_size = nullptr;
        }
    } else {
        log::Warn("CBitmapFont vtable missing slots 11/18; UI snap and Map 2x early patch disabled");
    }

    size_t gfx_draw_cnt = 0;
    const uintptr_t gfx_draw_va = rtti::ScanPatternUnique(kSigGfxDrawDX11, &gfx_draw_cnt);
    if (gfx_draw_va) {
        g_target_gfx_draw = reinterpret_cast<void*>(gfx_draw_va);
        if (hook_one(g_target_gfx_draw, reinterpret_cast<void*>(&HookedGfxDrawDX11),
                     reinterpret_cast<void**>(&g_orig_gfx_draw), "GfxDrawDX11")) {
            g_gfx_draw_dx11_rva = gfx_draw_va - base;
        } else {
            g_target_gfx_draw = nullptr;
        }
    } else {
        log::Warnf("GfxDrawDX11 signature mismatch (count=%zu); RGB ClearType disabled", gfx_draw_cnt);
    }

    size_t update_vb_cnt = 0;
    const uintptr_t update_vb_va = rtti::ScanPatternUnique(kSigGfxUpdateVertexBufferDX11, &update_vb_cnt);
    if (update_vb_va) {
        g_target_update_vb = reinterpret_cast<void*>(update_vb_va);
        if (hook_one(g_target_update_vb, reinterpret_cast<void*>(&HookedUpdateVertexBufferDX11),
                     reinterpret_cast<void**>(&g_orig_update_vb), "UpdateVB_DX11")) {
            g_update_vb_dx11_rva = update_vb_va - base;
        } else {
            g_target_update_vb = nullptr;
        }
    } else {
        log::Warnf("UpdateVB_DX11 signature mismatch (count=%zu); Native-DPI 1:1 will fall back to HiDPI 2x", update_vb_cnt);
    }

    size_t create_vb_cnt = 0;
    const uintptr_t create_vb_va = rtti::ScanPatternUnique(kSigGfxCreateVertexBufferDX11, &create_vb_cnt);
    if (create_vb_va) {
        g_target_create_vb = reinterpret_cast<void*>(create_vb_va);
        if (hook_one(g_target_create_vb, reinterpret_cast<void*>(&HookedCreateVertexBufferDX11),
                     reinterpret_cast<void**>(&g_orig_create_vb), "CreateVB_DX11")) {
            g_create_vb_dx11_rva = create_vb_va - base;
        } else {
            g_target_create_vb = nullptr;
        }
    } else {
        log::Warnf("CreateVB_DX11 signature mismatch (count=%zu); vfunc_09 Native-DPI rescale disabled", create_vb_cnt);
    }

    if (cbitmapfont_vt && cbitmapfont_vt->slots.size() > 10) {
        const uintptr_t vf09_va = base + cbitmapfont_vt->slots[9];
        const uintptr_t vf10_va = base + cbitmapfont_vt->slots[10];

        g_target_render_text_to_tex = reinterpret_cast<void*>(vf09_va);
        if (!hook_one(g_target_render_text_to_tex, reinterpret_cast<void*>(&HookedRenderTextToTex),
                      reinterpret_cast<void**>(&g_orig_render_text_to_tex), "RenderTextToTex")) {
            g_target_render_text_to_tex = nullptr;
        }

        g_target_draw_text_3d = reinterpret_cast<void*>(vf10_va);
        if (!hook_one(g_target_draw_text_3d, reinterpret_cast<void*>(&HookedDrawText3D),
                      reinterpret_cast<void**>(&g_orig_draw_text_3d), "DrawText3D")) {
            g_target_draw_text_3d = nullptr;
        }
    }

    if (cbitmapfont_vt && cbitmapfont_vt->slots.size() > 19) {
        const uintptr_t vf19_va = base + cbitmapfont_vt->slots[19];
        g_target_truncate_wrap = reinterpret_cast<void*>(vf19_va);
        if (hook_one(g_target_truncate_wrap, reinterpret_cast<void*>(&HookedTruncateOrWrapText),
                     reinterpret_cast<void**>(&g_orig_truncate_wrap), "TruncateOrWrapText")) {
            g_truncate_wrap_rva = cbitmapfont_vt->slots[19];
        } else {
            g_target_truncate_wrap = nullptr;
        }
    } else {
        log::Warn("CBitmapFont vtable missing slot 19; topbar SetText anti-wrap disabled");
    }

    size_t set_text_cnt = 0;
    const uintptr_t set_text_va = rtti::ScanPatternUnique(kSigInstantTextSetText, &set_text_cnt);
    if (set_text_va) {
        g_target_instant_set_text = reinterpret_cast<void*>(set_text_va);
        if (hook_one(g_target_instant_set_text, reinterpret_cast<void*>(&HookedInstantTextSetText),
                     reinterpret_cast<void**>(&g_orig_instant_set_text), "InstantTextSetText")) {
            g_instant_set_text_rva = set_text_va - base;
        } else {
            g_target_instant_set_text = nullptr;
        }
    } else {
        log::Warnf("InstantTextSetText signature mismatch (count=%zu); topbar SetText anti-wrap disabled", set_text_cnt);
    }

    size_t create_rt_cnt = 0;
    size_t destroy_tex_cnt = 0;
    size_t get_tex_desc_cnt = 0;
    size_t ts_render_cnt = 0;
    const uintptr_t create_rt_va    = rtti::ScanPatternUnique(kSigGfxCreateRenderTargetDX11, &create_rt_cnt);
    const uintptr_t destroy_tex_va  = rtti::ScanPatternUnique(kSigGfxDestroyTextureDX11, &destroy_tex_cnt);
    const uintptr_t get_tex_desc_va = rtti::ScanPatternUnique(kSigGfxGetTextureDescDX11, &get_tex_desc_cnt);
    const uintptr_t ts_render_va    = rtti::ScanPatternUnique(kSigCTextSpriteRender, &ts_render_cnt);

    if (create_rt_va && destroy_tex_va && get_tex_desc_va) {
        g_target_create_rt    = reinterpret_cast<void*>(create_rt_va);
        g_target_destroy_tex  = reinterpret_cast<void*>(destroy_tex_va);
        g_target_get_tex_desc = reinterpret_cast<void*>(get_tex_desc_va);
        if (hook_one(g_target_create_rt, reinterpret_cast<void*>(&HookedGfxCreateRenderTargetDX11),
                     reinterpret_cast<void**>(&g_orig_create_rt), "CreateRT_DX11") &&
            hook_one(g_target_destroy_tex, reinterpret_cast<void*>(&HookedGfxDestroyTextureDX11),
                     reinterpret_cast<void**>(&g_orig_destroy_tex), "DestroyTex_DX11") &&
            hook_one(g_target_get_tex_desc, reinterpret_cast<void*>(&HookedGfxGetTextureDescDX11),
                     reinterpret_cast<void**>(&g_orig_get_tex_desc), "GetTexDesc_DX11")) {
            g_create_rt_dx11_rva = create_rt_va - base;
        } else {
            if (g_target_create_rt)    { MH_DisableHook(g_target_create_rt);    MH_RemoveHook(g_target_create_rt);    g_target_create_rt = nullptr; }
            if (g_target_destroy_tex)  { MH_DisableHook(g_target_destroy_tex);  MH_RemoveHook(g_target_destroy_tex);  g_target_destroy_tex = nullptr; }
            if (g_target_get_tex_desc) { MH_DisableHook(g_target_get_tex_desc); MH_RemoveHook(g_target_get_tex_desc); g_target_get_tex_desc = nullptr; }
        }
    } else {
        log::Warnf("Tooltip RT signatures mismatch (CreateRT=%zu, DestroyTex=%zu, GetTexDesc=%zu); Native-DPI tooltip RT disabled",
                   create_rt_cnt, destroy_tex_cnt, get_tex_desc_cnt);
    }

    if (ts_render_va) {
        g_target_text_sprite_render = reinterpret_cast<void*>(ts_render_va);
        if (hook_one(g_target_text_sprite_render, reinterpret_cast<void*>(&HookedCTextSpriteRender),
                     reinterpret_cast<void**>(&g_orig_text_sprite_render), "CTextSpriteRender")) {
            g_text_sprite_render_rva = ts_render_va - base;
        } else {
            g_target_text_sprite_render = nullptr;
        }
    } else {
        log::Warnf("CTextSpriteRender signature mismatch (count=%zu); 1:1 tooltip blit snap disabled", ts_render_cnt);
    }

    {
        std::lock_guard<std::mutex> lock(g_engine_mutex);
        g_active_cfg = config::Get();
        EnsureCategoriesInitialized();
        g_hooks_active.store(true, std::memory_order_release);
        UpdateFastEnabledLocked();
    }

    g_status_note = "Active (v1.0.0: Native-DPI 1:1 + Tooltip RT + Balanced ClearType + Topbar No-Wrap + Map 2x + UI Sprite Upscaler)";
    log::Infof("FontEngine hooks active: GetCharacter=0x%llX, GetTexture=0x%llX, ~CBitmapFont=0x%llX, Draw2D=0x%llX, TextSize=0x%llX, SetTexDX11=0x%llX, GfxDrawDX11=0x%llX, UpdateVB=0x%llX, CreateVB=0x%llX, CreateRT=0x%llX, TextSpriteRender=0x%llX, TruncWrap=0x%llX, InstantSetText=0x%llX",
               static_cast<unsigned long long>(g_get_char_rva),
               static_cast<unsigned long long>(g_get_tex_rva),
               static_cast<unsigned long long>(g_dtor_rva),
               static_cast<unsigned long long>(g_draw_2d_rva),
               static_cast<unsigned long long>(g_get_text_size_rva),
               static_cast<unsigned long long>(g_set_tex_dx11_rva),
               static_cast<unsigned long long>(g_gfx_draw_dx11_rva),
               static_cast<unsigned long long>(g_update_vb_dx11_rva),
               static_cast<unsigned long long>(g_create_vb_dx11_rva),
               static_cast<unsigned long long>(g_create_rt_dx11_rva),
               static_cast<unsigned long long>(g_text_sprite_render_rva),
               static_cast<unsigned long long>(g_truncate_wrap_rva),
               static_cast<unsigned long long>(g_instant_set_text_rva));
    return true;
}

void OnDeviceReady() {
    ID3D11Device* dev = overlay::GetDevice();
    EnsureSamplersCreated(dev);
    EnsureClearTypePipelineCreated(dev);
    std::lock_guard<std::mutex> lock(g_engine_mutex);
    g_active_cfg = config::Get();
    EnsureCategoriesInitialized();
    InvalidateAllTrackedLruLocked();
    UpdateFastEnabledLocked();
    g_global_gen.fetch_add(1, std::memory_order_release);
    log::Info("FontEngine notified DX11 device ready");
}

void OnConfigChanged(uint32_t dirty_mask) {
    if (dirty_mask == 0) return;

    std::lock_guard<std::mutex> lock(g_engine_mutex);
    g_active_cfg = config::Get();
    EnsureCategoriesInitialized();
    UpdateFastEnabledLocked();

    // Fast path for live sampler toggles (no atlas clear, no epoch bump)
    if (dirty_mask == kDirtySampler) {
        log::Infof("FontEngine sampler toggles applied (ui_point=%d, map_aniso=%d, topbar_no_wrap=%d)",
                   g_active_cfg.ui_point_sample ? 1 : 0,
                   g_active_cfg.map_mipmaps_aniso ? 1 : 0,
                   g_active_cfg.topbar_no_wrap ? 1 : 0);
        return;
    }

    float want_scale = 1.0f;
    const int want_mode = DesiredUiRenderModeLocked(want_scale);
    const bool switched_ss = SyncUiRenderModeLocked(want_mode, want_scale);
    const bool global_changed = (dirty_mask & kDirtyGlobal) != 0;

    // 2D UI categories: O(1) atlas reset (no memset, no full GPU upload) + CharPool quarantine recycle
    if (!switched_ss) {
        static const size_t k2DCats[] = { 0, 1, 3 };
        for (size_t ci : k2DCats) {
            if (global_changed || (dirty_mask & (1u << static_cast<uint32_t>(ci)))) {
                if (g_categories[ci].atlas) {
                    g_categories[ci].atlas->Clear();
                }
                RetireCategoryPoolLocked(g_categories[ci]);
                for (auto& [font_ptr, tf] : g_tracked_fonts) {
                    const config::FontCategory eff_cat = (tf.category == config::FontCategory::Skip)
                        ? config::FontCategory::Body : tf.category;
                    if (static_cast<size_t>(eff_cat) == ci) {
                        if (tf.slot) tf.slot->BumpEpoch();
                        engine::InvalidateFontLruCache(font_ptr);
                    }
                }
            }
        }
    }

    // Persistent Map category: NEVER clear atlas pixels or glyph_map.
    // Re-rasterize baked glyph slots in-place (across primary + overflow pages) and update spacing.
    if ((dirty_mask & kDirtyMap) && !g_map_records.empty()) {
        const config::CategoryStyle& map_style = g_active_cfg.map;
        const float ls_scaled = map_style.letter_spacing;
        for (const auto& rec : g_map_records) {
            engine::AtlasPage* target_atlas = MapAtlasBySlot(rec.page_slot);
            if (!target_atlas) continue;
            const float em_px = ComputeEmPx(map_style, rec.line_h, rec.base_px);
            const fonts::GlyphInkMode mode = rec.is_mapname_shader
                ? ((g_active_cfg.map_style == 1) ? fonts::GlyphInkMode::MapEmbossedLight
                                                 : fonts::GlyphInkMode::MapEmbossedDark)
                : fonts::GlyphInkMode::NormalWhite;
            const float eff_outline = std::clamp(map_style.outline * static_cast<float>(rec.hires_scale), 0.0f, 6.0f);
            const float eff_yoff = map_style.y_offset * static_cast<float>(rec.hires_scale);
            const uint8_t border_rgb = BorderRgbForMode(mode, eff_outline, false);
            fonts::RasterizedGlyph rg = fonts::RasterizeGlyph(
                map_style.family,
                map_style.weight,
                em_px,
                rec.line_h,
                eff_outline,
                eff_yoff,
                g_active_cfg.gamma,
                false, // never grid-snap 3D spline map glyphs
                g_active_cfg.map_opacity,
                mode,
                rec.cp,
                false,
                1.0f,
                false);
            target_atlas->UpdateInPlace(
                rec.slot_x, rec.slot_y, rec.slot_w, rec.slot_h,
                rg.rgba.data(), rg.width, rg.height, border_rgb);

            if (rec.pool_idx != CharPool::kInvalidIndex &&
                rec.cp != 0x20 && rec.cp != 0xA0 && rec.cp != 0x3000) {
                if (engine::SCharacter* sc = g_char_pool.Get(rec.pool_idx)) {
                    const int32_t ls_px = static_cast<int32_t>(std::lround(ls_scaled * static_cast<float>(rec.hires_scale)));
                    sc->xadvance = std::max(std::max(8, rg.xadvance / 2), rg.xadvance + ls_px);
                }
            }
        }
    }

    // Handle global enable/disable and skip_icon_fonts toggles
    if (global_changed) {
        for (auto& [font_ptr, tf] : g_tracked_fonts) {
            const bool should_restore = !g_active_cfg.enabled ||
                                        (tf.category == config::FontCategory::Skip && g_active_cfg.skip_icon_fonts);
            if (should_restore) {
                RestoreAllFontSets(tf);
            }
            if (tf.slot) {
                tf.slot->mode.store(should_restore ? 2 : 0, std::memory_order_release);
                tf.slot->BumpEpoch();
            }
            engine::InvalidateFontLruCache(font_ptr);
        }
    }

    g_global_gen.fetch_add(1, std::memory_order_release);

    const ULONGLONG now_tick = GetTickCount64();
    if (global_changed || (now_tick - g_last_config_log_tick) >= 1500ULL) {
        g_last_config_log_tick = now_tick;
        log::Infof("FontEngine config applied (mask=0x%02X, map_style=%d, pixel_snap=%d, icons_preserved=%zu)",
                   dirty_mask, g_active_cfg.map_style, g_active_cfg.pixel_snap ? 1 : 0, g_preserved_icon_count);
    }
}

void PollPendingRebuild() {
    if (g_need_ui_rebuild.exchange(false, std::memory_order_acq_rel)) {
        OnConfigChanged(kDirtyBody | kDirtyHeading | kDirtyTypewriter);
    }
}

void Shutdown() {
    g_shutting_down.store(true, std::memory_order_release);
    g_fast_enabled.store(false, std::memory_order_release);

    auto unhook = [](void*& target) {
        if (target) {
            MH_DisableHook(target);
            MH_RemoveHook(target);
            target = nullptr;
        }
    };
    unhook(g_target_get_char);
    unhook(g_target_get_tex);
    unhook(g_target_dtor);
    unhook(g_target_set_tex);
    unhook(g_target_draw_text_2d);
    unhook(g_target_get_text_size);
    unhook(g_target_gfx_draw);
    unhook(g_target_update_vb);
    unhook(g_target_create_vb);
    unhook(g_target_create_rt);
    unhook(g_target_destroy_tex);
    unhook(g_target_get_tex_desc);
    unhook(g_target_text_sprite_render);
    unhook(g_target_render_text_to_tex);
    unhook(g_target_draw_text_3d);
    unhook(g_target_truncate_wrap);
    unhook(g_target_instant_set_text);

    ClearTooltipRtTable();
    ReleaseClearTypePipeline();
    ReleaseSamplers();

    std::lock_guard<std::mutex> lock(g_engine_mutex);
    for (auto& [font_ptr, tf] : g_tracked_fonts) {
        RestoreAllFontSets(tf);
    }
    g_tracked_fonts.clear();
    g_map_records.clear();
    for (auto& p : g_ui_tex_ptrs) p.store(nullptr, std::memory_order_relaxed);
    for (auto& p : g_map_tex_ptrs) p.store(nullptr, std::memory_order_relaxed);
    for (auto& ov : g_map_overflow_atlases) {
        if (ov) {
            ov->ReleaseGpu();
            ov.reset();
        }
    }
    g_active_map_page = 0;
    for (auto& slot : g_font_slots) {
        slot.font_ptr.store(nullptr, std::memory_order_relaxed);
        slot.active_set.store(nullptr, std::memory_order_relaxed);
        slot.mode.store(0, std::memory_order_relaxed);
        slot.map_checked.store(0, std::memory_order_relaxed);
    }
    for (auto& cat : g_categories) {
        cat.glyph_map.clear();
        if (cat.atlas) {
            cat.atlas->ReleaseGpu();
            cat.atlas.reset();
        }
    }
    g_char_pool.Clear();
    g_hooks_active.store(false, std::memory_order_release);
    fonts::ShutdownRasterizer();
}

bool IsUpscaledTooltipRt(const void* gfx_tex) {
    if (!gfx_tex || g_shutting_down.load(std::memory_order_relaxed)) return false;
    int32_t lw = 0, lh = 0, pw = 0, ph = 0;
    return LookupTooltipRt(gfx_tex, lw, lh, pw, ph);
}

EngineDiagnostics GetDiagnostics() {
    EngineDiagnostics d;
    d.hooks_active = g_hooks_active.load(std::memory_order_relaxed);
    d.get_char_rva = g_get_char_rva;
    d.get_tex_rva  = g_get_tex_rva;
    d.dtor_rva     = g_dtor_rva;
    d.draw_2d_rva       = g_draw_2d_rva;
    d.get_text_size_rva = g_get_text_size_rva;
    d.set_tex_dx11_rva  = g_set_tex_dx11_rva;
    d.gfx_draw_dx11_rva = g_gfx_draw_dx11_rva;
    d.update_vb_dx11_rva = g_update_vb_dx11_rva;
    d.create_vb_dx11_rva = g_create_vb_dx11_rva;
    d.create_rt_dx11_rva = g_create_rt_dx11_rva;
    d.text_sprite_render_rva = g_text_sprite_render_rva;
    d.truncate_wrap_rva = g_truncate_wrap_rva;
    d.instant_set_text_rva = g_instant_set_text_rva;
    d.cleartype_shaders_ready = g_cleartype_gpu_ready.load(std::memory_order_relaxed);
    d.hidpi_shader_ready = g_hidpi_gpu_ready.load(std::memory_order_relaxed);
    d.ui_render_mode    = g_fast_ui_render_mode.load(std::memory_order_relaxed);
    d.ui_supersample    = (d.ui_render_mode == 2) ? 2 : 1;
    d.active_ui_scale   = g_fast_active_ui_scale.load(std::memory_order_relaxed);
    d.detected_ui_scale = g_detected_ui_scale.load(std::memory_order_relaxed);
    d.detected_vp_w     = g_detected_vp_w.load(std::memory_order_relaxed);
    d.detected_vp_h     = g_detected_vp_h.load(std::memory_order_relaxed);
    d.detected_mat_scale = g_detected_mat_scale.load(std::memory_order_relaxed);
    d.rs_vp_w           = g_rs_vp_w.load(std::memory_order_relaxed);
    d.rs_vp_h           = g_rs_vp_h.load(std::memory_order_relaxed);
    d.map_hires_active  = g_map_hires_active.load(std::memory_order_relaxed);
    d.map_orig_lh       = g_map_orig_lh.load(std::memory_order_relaxed);
    d.map_eff_lh        = g_map_eff_lh.load(std::memory_order_relaxed);
    d.ui_1to1_detected  = g_ui_1to1_detected.load(std::memory_order_relaxed);
    d.ui_snapped_draws  = g_ui_snapped_draws.load(std::memory_order_relaxed);
    d.ui_point_binds    = g_ui_point_binds.load(std::memory_order_relaxed);
    d.ui_cleartype_draws = g_ui_cleartype_draws.load(std::memory_order_relaxed);
    d.ui_cleartype_fallback_draws = g_ui_cleartype_fallback_draws.load(std::memory_order_relaxed);
    d.ui_hidpi_draws    = g_ui_hidpi_draws.load(std::memory_order_relaxed);
    d.ui_native_dpi_quads = g_ui_native_dpi_quads.load(std::memory_order_relaxed);
    d.ui_vfunc09_calls  = g_ui_vfunc09_calls.load(std::memory_order_relaxed);
    d.ui_tooltip_rt_upscaled = g_ui_tooltip_rt_upscaled.load(std::memory_order_relaxed);
    d.ui_tooltip_rt_blits = g_ui_tooltip_rt_blits.load(std::memory_order_relaxed);
    d.ui_topbar_relaxed_draws = g_ui_topbar_relaxed_draws.load(std::memory_order_relaxed);
    d.ui_topbar_relaxed_settexts = g_ui_topbar_relaxed_settexts.load(std::memory_order_relaxed);
    d.ui_topbar_scissor_expands = g_ui_topbar_scissor_expands.load(std::memory_order_relaxed);
    d.map_aniso_binds   = g_map_aniso_binds.load(std::memory_order_relaxed);
    d.status_note  = g_status_note;

    std::lock_guard<std::mutex> lock(g_engine_mutex);
    d.preserved_icon_glyphs = g_preserved_icon_count;
    d.char_pool_allocated   = g_char_pool.AllocatedCount();
    d.char_pool_reusable    = g_char_pool.ReusableCount();
    for (size_t i = 0; i < g_categories.size(); ++i) {
        if (g_categories[i].atlas) {
            d.atlases.push_back({ static_cast<config::FontCategory>(i), 0, g_categories[i].atlas->GetStats() });
            if (i == 2) {
                for (size_t p = 0; p < g_map_overflow_atlases.size(); ++p) {
                    if (g_map_overflow_atlases[p]) {
                        d.atlases.push_back({ config::FontCategory::Map, static_cast<int32_t>(p + 1),
                                              g_map_overflow_atlases[p]->GetStats() });
                    }
                }
            }
        }
    }
    d.fonts.reserve(g_tracked_fonts.size());
    for (const auto& [_, tf] : g_tracked_fonts) {
        d.fonts.push_back({
            tf.name, tf.category, tf.orig_line_height, tf.orig_base, tf.dark_ink, tf.active_vector
        });
    }
    std::sort(d.fonts.begin(), d.fonts.end(), [](const TrackedFontInfo& a, const TrackedFontInfo& b) {
        if (a.category != b.category) return static_cast<int>(a.category) < static_cast<int>(b.category);
        return a.name < b.name;
    });
    return d;
}

} // namespace hvf::font_engine
