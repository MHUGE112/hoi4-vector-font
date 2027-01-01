#pragma once

#include "core/config.h"
#include "core/rtti_scanner.h"
#include "fonts/dx11_atlas.h"

#include <cstdint>
#include <string>
#include <vector>

namespace hvf::font_engine {

struct TrackedFontInfo {
    std::string name;
    config::FontCategory category = config::FontCategory::Body;
    int32_t line_height = 0;
    int32_t base = 0;
    bool dark_ink = false;
    bool active_vector = false;
};

struct CategoryAtlasDiag {
    config::FontCategory category = config::FontCategory::Body;
    int32_t page_num = 0; // 0 for primary page, 1..3 for overflow Map pages
    engine::AtlasStats stats;
};

struct EngineDiagnostics {
    bool hooks_active = false;
    uintptr_t get_char_rva = 0;
    uintptr_t get_tex_rva = 0;
    uintptr_t dtor_rva = 0;
    uintptr_t draw_2d_rva = 0;
    uintptr_t get_text_size_rva = 0;
    uintptr_t set_tex_dx11_rva = 0;
    uintptr_t gfx_draw_dx11_rva = 0;
    uintptr_t update_vb_dx11_rva = 0;
    uintptr_t create_vb_dx11_rva = 0;
    uintptr_t create_rt_dx11_rva = 0;
    uintptr_t text_sprite_render_rva = 0;
    uintptr_t truncate_wrap_rva = 0;
    uintptr_t instant_set_text_rva = 0;
    bool cleartype_shaders_ready = false;
    bool hidpi_shader_ready = false;
    int32_t ui_supersample = 1;
    int32_t ui_render_mode = 0; // 0 = 1x, 1 = Native-DPI 1:1, 2 = HiDPI 2x RGSS
    float active_ui_scale = 1.0f;
    float detected_ui_scale = 1.0f;
    int32_t detected_vp_w = 0;
    int32_t detected_vp_h = 0;
    float detected_mat_scale = 1.0f;
    int32_t rs_vp_w = 0;
    int32_t rs_vp_h = 0;
    size_t preserved_icon_glyphs = 0;
    bool map_hires_active = false;
    int32_t map_orig_lh = 0;
    int32_t map_eff_lh = 0;
    bool ui_1to1_detected = false;
    uint64_t ui_snapped_draws = 0;
    uint64_t ui_point_binds = 0;
    uint64_t ui_cleartype_draws = 0;
    uint64_t ui_cleartype_fallback_draws = 0;
    uint64_t ui_hidpi_draws = 0;
    uint64_t ui_native_dpi_quads = 0;
    uint64_t ui_vfunc09_calls = 0;
    uint64_t ui_tooltip_rt_upscaled = 0;
    uint64_t ui_tooltip_rt_blits = 0;
    uint64_t ui_topbar_relaxed_draws = 0;
    uint64_t ui_topbar_relaxed_settexts = 0;
    uint64_t ui_topbar_scissor_expands = 0;
    uint64_t map_aniso_binds = 0;
    uint32_t char_pool_allocated = 0;
    uint32_t char_pool_reusable = 0;
    std::string status_note;
    std::vector<CategoryAtlasDiag> atlases;
    std::vector<TrackedFontInfo> fonts;
};

constexpr uint32_t kDirtyBody       = 1u << 0;
constexpr uint32_t kDirtyHeading    = 1u << 1;
constexpr uint32_t kDirtyMap        = 1u << 2;
constexpr uint32_t kDirtyTypewriter = 1u << 3;
constexpr uint32_t kDirtyGlobal     = 1u << 4; // enabled / skip_icon_fonts toggle
constexpr uint32_t kDirtySampler    = 1u << 5; // ui_point_sample / map_mipmaps_aniso toggle (no atlas reset)
constexpr uint32_t kDirtyAll        = 0x3Fu;

// Installs CBitmapFont::GetCharacter, CTextureHandler::GetTexture, and CBitmapFont::~CBitmapFont hooks.
// Requires MH_Initialize() to have already been called (will call it safely if needed).
bool InstallHooks(const rtti::VTableInfo* cbitmapfont_vt);

// Called once the real DX11 device/context becomes available.
void OnDeviceReady();

// Called on the main render thread (inside HookedPresent) whenever user changes any setting.
// Applies per-category invalidation (O(1) clear for 2D atlases, in-place re-rasterize for Map).
void OnConfigChanged(uint32_t dirty_mask = kDirtyAll);

// Called each frame inside HookedPresent to apply deferred UI scale atlas rebuilds safely.
void PollPendingRebuild();

void Shutdown();

// Lock-free query used by ui_upscaler to skip redundant sharpening on already native-DPI tooltip RTs.
bool IsUpscaledTooltipRt(const void* gfx_tex);

EngineDiagnostics GetDiagnostics();

} // namespace hvf::font_engine
