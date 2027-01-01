#include "hooks/ui_upscaler.h"
#include "core/config.h"
#include "core/log.h"
#include "core/rtti_scanner.h"
#include "fonts/font_engine.h"

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <MinHook.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

namespace hvf::ui_upscaler {

namespace {

// Verified unique AOB patterns for hoi4.exe v1.20.2.1
constexpr const char* kSigGfxCreatePixelShaderDX11 =
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 50 49 8B E8 48 8B FA 48 8B F1 33 DB 8B 81 88 00 00 00";
constexpr const char* kSigGfxDrawIndexedDX11 =
    "48 89 5C 24 08 57 48 83 EC 20 41 8B F9 8B DA 85 D2 7F 03 8B 59 04";

using GfxCreatePixelShaderDX11Fn = uint8_t(__fastcall*)(
    void* gfx_dev, void* gfx_shader, const char* hlsl_src, uint32_t flags);
using GfxDrawIndexedDX11Fn = void(__fastcall*)(
    void* gfx_ctx, int32_t index_count, uint32_t unused_r8, int32_t base_vertex);

enum class UiPsKind : uint8_t {
    None = 0,
    BtnUp,
    BtnDisable,
    BtnOverAnim,
    BtnDownAnim,
    BtnOverFlat,
    BtnDownFlat,
    BtnOpaqueUp,
    BtnOpaqueDisable,
    BtnOpaqueOverAnim,
    BtnOpaqueDownAnim,
    BtnMaskedUpZw,
    BtnMaskedUpXy,
    BtnMaskedDisableZw,
    BtnMaskedDisableXy,
    BtnMaskedOverZw,
    BtnMaskedOverXy,
    BtnMaskedDownZw,
    BtnMaskedDownXy,
    FlagUp,
    FlagOver,
    FlagDown,
    FlagDisable,
    Count
};

constexpr size_t kKindCount = static_cast<size_t>(UiPsKind::Count);

GfxCreatePixelShaderDX11Fn g_orig_create_ps = nullptr;
GfxDrawIndexedDX11Fn       g_orig_draw_indexed = nullptr;

void* g_target_create_ps = nullptr;
void* g_target_draw_indexed = nullptr;

uintptr_t g_create_ps_rva = 0;
uintptr_t g_draw_indexed_rva = 0;

std::atomic<bool> g_hooks_active{ false };
std::atomic<bool> g_shaders_ready{ false };
std::atomic<bool> g_shutting_down{ false };
std::atomic<bool> g_fast_enabled{ false };
std::atomic<bool> g_cb_dirty{ true };
std::atomic<float> g_cfg_sharpness{ 0.55f };
std::atomic<float> g_cfg_bicubic_mix{ 1.0f };

std::atomic<uint32_t> g_classified_total{ 0 };
std::atomic<uint32_t> g_classified_buttons{ 0 };
std::atomic<uint32_t> g_classified_masked{ 0 };
std::atomic<uint32_t> g_classified_flags{ 0 };
std::atomic<uint64_t> g_upscaled_draws{ 0 };
std::atomic<bool> g_logged_first_btn{ false };
std::atomic<bool> g_logged_first_mask{ false };
std::atomic<bool> g_logged_first_flag{ false };

// Fixed lock-free 512-slot open-addressed table mapping (GfxShaderDX11*, ID3D11PixelShader*) -> UiPsKind.
constexpr size_t kPsTableSize = 512;
constexpr size_t kPsTableMask = kPsTableSize - 1;
struct ShaderEntry {
    std::atomic<uintptr_t> shader_ptr{ 0 };
    std::atomic<uintptr_t> orig_ps{ 0 };
    std::atomic<uint8_t> kind{ 0 };
};
std::array<ShaderEntry, kPsTableSize> g_ps_table{};
std::mutex g_ps_table_mutex;

// Cached sampler address-mode lookup (32 slots, rarely changes).
struct SamplerWrapEntry {
    std::atomic<uintptr_t> ptr{ 0 };
    std::atomic<uint8_t> is_wrap{ 0 }; // 0 = unknown, 1 = clamp, 2 = wrap
};
std::array<SamplerWrapEntry, 32> g_sampler_wrap_cache{};

// Internal GPU resources
std::mutex g_gpu_mutex;
std::array<ID3D11PixelShader*, kKindCount> g_upscale_ps{};
ID3D11Buffer* g_cb_ui_upscale = nullptr;
ID3D11SamplerState* g_lin_clamp_sampler = nullptr;
ID3D11SamplerState* g_lin_wrap_sampler = nullptr;

struct alignas(16) UiUpscaleCB {
    float sharpness;
    float bicubic_mix;
    float pad0;
    float pad1;
};

constexpr const char* kHlslUiUpscaleCommon = R"(
Texture2D BaseTex : register(t0);
Texture2D FlagMaskTex : register(t1);
Texture2D BtnMaskTex : register(t5);
SamplerState HvfLinSampler : register(s7);
SamplerState FlagMaskSampler : register(s1);
SamplerState BtnMaskSampler : register(s5);

cbuffer dx11_cb0 : register(b0) {
    float4x4 WorldViewProjectionMatrix;
    float4 Color;
    float2 Offset;
    float2 NextOffset;
    float Time;
    float AnimationTime;
    float2 CbPad;
};

cbuffer HvfUiUpscaleCB : register(b3) {
    float HvfSharpness;
    float HvfBicubicMix;
    float2 HvfPad;
};

float4 SamplePremul(float2 uv) {
    float4 c = BaseTex.Sample(HvfLinSampler, uv);
    return float4(c.rgb * c.a, c.a);
}

float4 SampleUpscaledUI(float2 uv, bool ignore_alpha) {
    uint tw = 1, th = 1;
    BaseTex.GetDimensions(tw, th);
    float2 tex_size = float2(max((float)tw, 1.0f), max((float)th, 1.0f));
    float2 inv_size = 1.0f / tex_size;

    float4 lin_c = BaseTex.Sample(HvfLinSampler, uv);
    if (tw <= 4 || th <= 4) {
        return lin_c;
    }

    float2 du = ddx(uv) * tex_size;
    float2 dv = ddy(uv) * tex_size;
    float footprint = max(length(du), length(dv));
    // Only upscale/sharpen when texture is actually magnified (>= ~1.0x)
    float scale_w = saturate((1.04f - footprint) / 0.12f);
    if (scale_w <= 0.001f) {
        return lin_c;
    }

    // 5-tap optimized Catmull-Rom bicubic (premultiplied alpha to eliminate dark edge halos)
    float4 base_col = lin_c;
    if (HvfBicubicMix > 0.01f) {
        float2 sp = uv * tex_size;
        float2 tc = floor(sp - 0.5f) + 0.5f;
        float2 f = sp - tc;
        float2 f2 = f * f;
        float2 f3 = f2 * f;

        float2 w0 = f2 - 0.5f * (f3 + f);
        float2 w1 = 1.5f * f3 - 2.5f * f2 + 1.0f;
        float2 w3 = 0.5f * (f3 - f2);
        float2 w2 = 1.0f - w0 - w1 - w3;

        float2 w12 = w1 + w2;
        float2 tc12 = (tc + w2 / max(w12, 1e-4f)) * inv_size;
        float2 tc0 = (tc - 1.0f) * inv_size;
        float2 tc3 = (tc + 2.0f) * inv_size;

        float4 s0 = ignore_alpha ? BaseTex.Sample(HvfLinSampler, float2(tc12.x, tc0.y))  : SamplePremul(float2(tc12.x, tc0.y));
        float4 s1 = ignore_alpha ? BaseTex.Sample(HvfLinSampler, float2(tc0.x,  tc12.y)) : SamplePremul(float2(tc0.x,  tc12.y));
        float4 s2 = ignore_alpha ? BaseTex.Sample(HvfLinSampler, float2(tc12.x, tc12.y)) : SamplePremul(float2(tc12.x, tc12.y));
        float4 s3 = ignore_alpha ? BaseTex.Sample(HvfLinSampler, float2(tc3.x,  tc12.y)) : SamplePremul(float2(tc3.x,  tc12.y));
        float4 s4 = ignore_alpha ? BaseTex.Sample(HvfLinSampler, float2(tc12.x, tc3.y))  : SamplePremul(float2(tc12.x, tc3.y));

        float wt0 = w12.x * w0.y;
        float wt1 = w0.x  * w12.y;
        float wt2 = w12.x * w12.y;
        float wt3 = w3.x  * w12.y;
        float wt4 = w12.x * w3.y;
        float wsum = wt0 + wt1 + wt2 + wt3 + wt4;

        float4 bic = (s0 * wt0 + s1 * wt1 + s2 * wt2 + s3 * wt3 + s4 * wt4) / max(wsum, 1e-4f);
        if (ignore_alpha) {
            base_col = float4(lerp(lin_c.rgb, saturate(bic.rgb), HvfBicubicMix * scale_w), lin_c.a);
        } else {
            float a = saturate(bic.a);
            float3 rgb = (a > 1e-4f) ? saturate(bic.rgb / a) : lin_c.rgb;
            base_col = lerp(lin_c, float4(rgb, a), HvfBicubicMix * scale_w);
        }
    }

    float sharp = HvfSharpness * scale_w;
    if (sharp <= 0.005f) {
        return base_col;
    }

    // Alpha-safe AMD FidelityFX CAS (Contrast Adaptive Sharpening)
    float4 c_n = BaseTex.Sample(HvfLinSampler, uv + float2(0.0f, -inv_size.y));
    float4 c_s = BaseTex.Sample(HvfLinSampler, uv + float2(0.0f,  inv_size.y));
    float4 c_w = BaseTex.Sample(HvfLinSampler, uv + float2(-inv_size.x, 0.0f));
    float4 c_e = BaseTex.Sample(HvfLinSampler, uv + float2( inv_size.x, 0.0f));

    float3 r_c = base_col.rgb;
    float3 r_n = ignore_alpha ? c_n.rgb : ((c_n.a > 0.05f) ? c_n.rgb : r_c);
    float3 r_s = ignore_alpha ? c_s.rgb : ((c_s.a > 0.05f) ? c_s.rgb : r_c);
    float3 r_w = ignore_alpha ? c_w.rgb : ((c_w.a > 0.05f) ? c_w.rgb : r_c);
    float3 r_e = ignore_alpha ? c_e.rgb : ((c_e.a > 0.05f) ? c_e.rgb : r_c);

    float3 mn = min(r_c, min(min(r_n, r_s), min(r_w, r_e)));
    float3 mx = max(r_c, max(max(r_n, r_s), max(r_w, r_e)));

    // Anti-ringing contrast limiter
    float3 amp = saturate(min(mn, 1.0f - mx) / max(mx, 1e-4f));
    amp = sqrt(amp);
    float peak = -1.0f / lerp(8.0f, 5.0f, saturate(sharp));
    float3 w = amp * peak;
    float3 res = saturate((r_c + (r_n + r_s + r_w + r_e) * w) / max(1.0f + 4.0f * w, 1e-4f));
    return float4(res, base_col.a);
}

struct VS_OUT_BTN {
    float4 vPosition : SV_POSITION;
    float2 vTexCoord : TEXCOORD0;
};

struct VS_OUT_MASK {
    float4 vPosition : SV_POSITION;
    float2 vTexCoord : TEXCOORD0;
    float2 vMaskTexCoord : TEXCOORD2;
};

struct VS_OUT_FLAG {
    float4 vPosition : SV_POSITION;
    float4 vTexCoord : TEXCOORD0;
};

float3 ApplyBtnOverAnim(float3 rgb) {
    float t = 0.9f - saturate((Time - AnimationTime) * 4.0f);
    t = 0.81f - t * t;
    float3 mix_c = float3(0.15f, 0.15f, 0.15f) * t;
    return rgb + (0.5f + rgb) * mix_c;
}

float3 ApplyBtnDownAnim(float3 rgb) {
    float t = 0.9f - saturate((Time - AnimationTime) * 16.0f);
    t = 0.81f - t * t;
    float3 mix_c = float3(0.15f, 0.15f, 0.15f) * t;
    return rgb - (0.5f + rgb) * mix_c;
}

float3 ToGrey(float3 rgb) {
    float g = dot(rgb, float3(0.212671f, 0.715160f, 0.072169f));
    return float3(g, g, g);
}
)";

const char* ShaderBodyForKind(UiPsKind kind) {
    switch (kind) {
        case UiPsKind::BtnUp:
            return "float4 main(VS_OUT_BTN v) : SV_Target0 { return SampleUpscaledUI(v.vTexCoord, false) * Color; }";
        case UiPsKind::BtnDisable:
            return "float4 main(VS_OUT_BTN v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord, false); c.rgb = ToGrey(c.rgb); return c * Color; }";
        case UiPsKind::BtnOverAnim:
            return "float4 main(VS_OUT_BTN v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord, false) * Color; c.rgb = ApplyBtnOverAnim(c.rgb); return c; }";
        case UiPsKind::BtnDownAnim:
            return "float4 main(VS_OUT_BTN v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord, false) * Color; c.rgb = ApplyBtnDownAnim(c.rgb); return c; }";
        case UiPsKind::BtnOverFlat:
            return "float4 main(VS_OUT_BTN v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord, false) + float4(0.1f, 0.1f, 0.1f, 0.0f); return c * Color; }";
        case UiPsKind::BtnDownFlat:
            return "float4 main(VS_OUT_BTN v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord, false) - float4(0.1f, 0.1f, 0.1f, 0.0f); return c * Color; }";
        case UiPsKind::BtnOpaqueUp:
            return "float4 main(VS_OUT_BTN v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord, true) * Color; c.a = 1.0f; return c; }";
        case UiPsKind::BtnOpaqueDisable:
            return "float4 main(VS_OUT_BTN v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord, true); c.rgb = ToGrey(c.rgb); c *= Color; c.a = 1.0f; return c; }";
        case UiPsKind::BtnOpaqueOverAnim:
            return "float4 main(VS_OUT_BTN v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord, true); c.rgb = ApplyBtnOverAnim(c.rgb); c.a = 1.0f; return c; }";
        case UiPsKind::BtnOpaqueDownAnim:
            return "float4 main(VS_OUT_BTN v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord, true); c.rgb = ApplyBtnDownAnim(c.rgb); c.a = 1.0f; return c; }";
        case UiPsKind::BtnMaskedUpZw:
            return "float4 main(VS_OUT_MASK v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord, false); c.a *= BtnMaskTex.Sample(BtnMaskSampler, v.vMaskTexCoord).a; return c * Color; }";
        case UiPsKind::BtnMaskedUpXy:
            return "float4 main(VS_OUT_BTN v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord, false); c.a *= BtnMaskTex.Sample(BtnMaskSampler, v.vTexCoord).a; return c * Color; }";
        case UiPsKind::BtnMaskedDisableZw:
            return "float4 main(VS_OUT_MASK v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord, false); c.rgb = ToGrey(c.rgb); c.a *= BtnMaskTex.Sample(BtnMaskSampler, v.vMaskTexCoord).a; return c * Color; }";
        case UiPsKind::BtnMaskedDisableXy:
            return "float4 main(VS_OUT_BTN v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord, false); c.rgb = ToGrey(c.rgb); c.a *= BtnMaskTex.Sample(BtnMaskSampler, v.vTexCoord).a; return c * Color; }";
        case UiPsKind::BtnMaskedOverZw:
            return "float4 main(VS_OUT_MASK v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord, false); c.a *= BtnMaskTex.Sample(BtnMaskSampler, v.vMaskTexCoord).a; c *= Color; c.rgb = ApplyBtnOverAnim(c.rgb); return c; }";
        case UiPsKind::BtnMaskedOverXy:
            return "float4 main(VS_OUT_BTN v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord, false); c.a *= BtnMaskTex.Sample(BtnMaskSampler, v.vTexCoord).a; c *= Color; c.rgb = ApplyBtnOverAnim(c.rgb); return c; }";
        case UiPsKind::BtnMaskedDownZw:
            return "float4 main(VS_OUT_MASK v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord, false); c.a *= BtnMaskTex.Sample(BtnMaskSampler, v.vMaskTexCoord).a; c *= Color; c.rgb = ApplyBtnDownAnim(c.rgb); return c; }";
        case UiPsKind::BtnMaskedDownXy:
            return "float4 main(VS_OUT_BTN v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord, false); c.a *= BtnMaskTex.Sample(BtnMaskSampler, v.vTexCoord).a; c *= Color; c.rgb = ApplyBtnDownAnim(c.rgb); return c; }";
        case UiPsKind::FlagUp:
            return "float4 main(VS_OUT_FLAG v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord.xy, true); c.a = FlagMaskTex.Sample(FlagMaskSampler, v.vTexCoord.zw).a; return c; }";
        case UiPsKind::FlagOver:
            return "float4 main(VS_OUT_FLAG v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord.xy, true); c.rgb += 0.1f; c.a = FlagMaskTex.Sample(FlagMaskSampler, v.vTexCoord.zw).a; return c; }";
        case UiPsKind::FlagDown:
            return "float4 main(VS_OUT_FLAG v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord.xy, true); c.rgb -= 0.1f; c.a = FlagMaskTex.Sample(FlagMaskSampler, v.vTexCoord.zw).a; return c; }";
        case UiPsKind::FlagDisable:
            return "float4 main(VS_OUT_FLAG v) : SV_Target0 { float4 c = SampleUpscaledUI(v.vTexCoord.xy, true); c.rgb = ToGrey(c.rgb); c.a = FlagMaskTex.Sample(FlagMaskSampler, v.vTexCoord.zw).a; return c; }";
        default:
            return nullptr;
    }
}

bool HasPreprocessorDefine(const char* src, size_t max_len, const char* macro_name) {
    if (!src || !macro_name) return false;
    const size_t name_len = std::strlen(macro_name);
    const char* p = src;
    const char* end = src + max_len;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t')) ++p;
        if (static_cast<size_t>(end - p) >= 8 + name_len &&
            std::strncmp(p, "#define", 7) == 0 &&
            (p[7] == ' ' || p[7] == '\t')) {
            const char* q = p + 7;
            while (q < end && (*q == ' ' || *q == '\t')) ++q;
            if (static_cast<size_t>(end - q) >= name_len &&
                std::strncmp(q, macro_name, name_len) == 0) {
                const char* after = q + name_len;
                if (after >= end || *after == ' ' || *after == '\t' || *after == '\r' || *after == '\n') {
                    return true;
                }
            }
        }
        while (p < end && *p != '\n') ++p;
        if (p < end && *p == '\n') ++p;
    }
    return false;
}

const char* FindLastMain(const char* src, size_t len) {
    const char* last = nullptr;
    const char* p = src;
    const char* end = src + len;
    while (p + 5 <= end) {
        const char* hit = std::strstr(p, "main(");
        if (!hit || hit >= end) break;
        last = hit;
        p = hit + 5;
    }
    return last;
}

UiPsKind ClassifyUiPixelShaderFromHlsl(const char* hlsl_src) {
    if (!hlsl_src) return UiPsKind::None;
    const size_t len = strnlen(hlsl_src, 32769);
    if (len < 100 || len > 32768) {
        return UiPsKind::None;
    }

    const char* main_body = FindLastMain(hlsl_src, len);
    if (!main_body) {
        return UiPsKind::None;
    }
    const size_t pre_main_len = static_cast<size_t>(main_body - hlsl_src);
    const size_t body_len = len - pre_main_len;
    if (body_len > 2000) {
        return UiPsKind::None;
    }

    // Reject animated buttons & non-UI/3D/mod custom shaders
    if (HasPreprocessorDefine(hlsl_src, pre_main_len, "ANIMATED")) {
        return UiPsKind::None;
    }
    static const char* kDisqualifiers[] = {
        "EmblemTexture_Texture",
        "SealMaskTexture_Texture",
        "HairColor1",
        "EyeColor",
        "Over_Alpha",
        "vTexCoord2",
        "PortraitLeft",
        "PortraitCentre",
        "dx11_cb2",
        "FogOfWar",
        "DiffuseMap_Texture",
        "NormalMap_Texture",
    };
    for (const char* tok : kDisqualifiers) {
        if (std::strstr(hlsl_src, tok) != nullptr) {
            return UiPsKind::None;
        }
    }

    if (std::strstr(main_body, "lerp(") != nullptr ||
        std::strstr(main_body, "OutColor += Color") != nullptr) {
        return UiPsKind::None;
    }

    // Group 1: Country Flags (maskedflag.shader)
    if (std::strstr(hlsl_src, "BaseTexture_Texture : register(t0)") != nullptr &&
        std::strstr(hlsl_src, "MaskTexture_Texture : register(t1)") != nullptr &&
        std::strstr(hlsl_src, "register(t2)") == nullptr &&
        std::strstr(hlsl_src, "register(t5)") == nullptr &&
        std::strstr(hlsl_src, "vTexCoord : TEXCOORD0") != nullptr &&
        std::strstr(main_body, "v.vTexCoord.xy") != nullptr &&
        std::strstr(main_body, "v.vTexCoord.zw") != nullptr &&
        std::strstr(main_body, "OutColor.a = MaskColor.a") != nullptr) {
        if (std::strstr(main_body, "0.212671") != nullptr) {
            return UiPsKind::FlagDisable;
        }
        if (std::strstr(main_body, "+= float3(0.1") != nullptr ||
            std::strstr(main_body, "+= float3( 0.1") != nullptr) {
            return UiPsKind::FlagOver;
        }
        if (std::strstr(main_body, "-= float3(0.1") != nullptr ||
            std::strstr(main_body, "-= float3( 0.1") != nullptr) {
            return UiPsKind::FlagDown;
        }
        return UiPsKind::FlagUp;
    }

    // Group 2: Buttons / Panels / Icons / Portraits (buttonstate*.shader, static_button.shader)
    if (std::strstr(hlsl_src, "MapTexture_Texture : register(t0)") != nullptr &&
        std::strstr(hlsl_src, "cbuffer dx11_cb0 : register(b0)") != nullptr &&
        std::strstr(hlsl_src, "Color;") != nullptr &&
        std::strstr(main_body, "MapTexture") != nullptr &&
        std::strstr(main_body, "v.vTexCoord") != nullptr) {
        const bool is_masked = HasPreprocessorDefine(hlsl_src, pre_main_len, "MASKING");
        const bool is_opaque = (std::strstr(main_body, "OutColor.a = 1.0") != nullptr);
        const bool has_grey = (std::strstr(main_body, "0.212671") != nullptr);
        const bool has_anim_time = (std::strstr(main_body, "AnimationTime") != nullptr);
        const bool has_color_mul = (std::strstr(main_body, "*= Color") != nullptr ||
                                    std::strstr(main_body, "* Color") != nullptr);

        if (!is_masked) {
            if (has_anim_time && std::strstr(main_body, "0.15") != nullptr) {
                if (std::strstr(main_body, "* 4") != nullptr && std::strstr(main_body, "+=") != nullptr) {
                    return is_opaque ? UiPsKind::BtnOpaqueOverAnim : UiPsKind::BtnOverAnim;
                }
                if (std::strstr(main_body, "* 16") != nullptr && std::strstr(main_body, "-=") != nullptr) {
                    return is_opaque ? UiPsKind::BtnOpaqueDownAnim : UiPsKind::BtnDownAnim;
                }
            } else if (!has_anim_time && has_color_mul) {
                if (has_grey) {
                    return is_opaque ? UiPsKind::BtnOpaqueDisable : UiPsKind::BtnDisable;
                }
                if (std::strstr(main_body, "OutColor += MixColor") != nullptr) {
                    return is_opaque ? UiPsKind::None : UiPsKind::BtnOverFlat;
                }
                if (std::strstr(main_body, "OutColor -= MixColor") != nullptr) {
                    return is_opaque ? UiPsKind::None : UiPsKind::BtnDownFlat;
                }
                if (std::strstr(main_body, "MixColor") == nullptr) {
                    return is_opaque ? UiPsKind::BtnOpaqueUp : UiPsKind::BtnUp;
                }
            }
        } else if (!is_opaque && std::strstr(main_body, "MaskingTexture") != nullptr) {
            const bool mask_tc2 = (std::strstr(main_body, "v.vMaskingTexCoord") != nullptr);
            if (has_anim_time && std::strstr(main_body, "0.15") != nullptr) {
                if (std::strstr(main_body, "* 4") != nullptr && std::strstr(main_body, "+=") != nullptr) {
                    return mask_tc2 ? UiPsKind::BtnMaskedOverZw : UiPsKind::BtnMaskedOverXy;
                }
                if (std::strstr(main_body, "* 16") != nullptr && std::strstr(main_body, "-=") != nullptr) {
                    return mask_tc2 ? UiPsKind::BtnMaskedDownZw : UiPsKind::BtnMaskedDownXy;
                }
            } else if (!has_anim_time && has_color_mul) {
                if (has_grey) {
                    return mask_tc2 ? UiPsKind::BtnMaskedDisableZw : UiPsKind::BtnMaskedDisableXy;
                }
                if (std::strstr(main_body, "MixColor") == nullptr) {
                    return mask_tc2 ? UiPsKind::BtnMaskedUpZw : UiPsKind::BtnMaskedUpXy;
                }
            }
        }
    }

    return UiPsKind::None;
}

void AdjustCounters(UiPsKind kind, int delta) {
    if (kind == UiPsKind::None) return;
    if (delta > 0) {
        g_classified_total.fetch_add(1, std::memory_order_relaxed);
        if (kind >= UiPsKind::FlagUp) {
            g_classified_flags.fetch_add(1, std::memory_order_relaxed);
            if (!g_logged_first_flag.exchange(true, std::memory_order_relaxed)) {
                log::Infof("ui_upscaler classified first flag shader (kind=%u)", static_cast<unsigned>(kind));
            }
        } else if (kind >= UiPsKind::BtnMaskedUpZw) {
            g_classified_masked.fetch_add(1, std::memory_order_relaxed);
            if (!g_logged_first_mask.exchange(true, std::memory_order_relaxed)) {
                log::Infof("ui_upscaler classified first masked button shader (kind=%u)", static_cast<unsigned>(kind));
            }
        } else {
            g_classified_buttons.fetch_add(1, std::memory_order_relaxed);
            if (!g_logged_first_btn.exchange(true, std::memory_order_relaxed)) {
                log::Infof("ui_upscaler classified first button shader (kind=%u)", static_cast<unsigned>(kind));
            }
        }
    } else if (delta < 0) {
        auto dec = [](std::atomic<uint32_t>& c) {
            uint32_t cur = c.load(std::memory_order_relaxed);
            while (cur > 0 && !c.compare_exchange_weak(cur, cur - 1, std::memory_order_relaxed)) {}
        };
        dec(g_classified_total);
        if (kind >= UiPsKind::FlagUp) {
            dec(g_classified_flags);
        } else if (kind >= UiPsKind::BtnMaskedUpZw) {
            dec(g_classified_masked);
        } else {
            dec(g_classified_buttons);
        }
    }
}

void RegisterShader(void* gfx_shader, ID3D11PixelShader* ps, UiPsKind kind) {
    if (!gfx_shader) return;
    const uintptr_t s_key = reinterpret_cast<uintptr_t>(gfx_shader);
    const uintptr_t ps_key = reinterpret_cast<uintptr_t>(ps);
    const size_t base_h = (s_key >> 4) * 2654435761u;

    std::lock_guard<std::mutex> lock(g_ps_table_mutex);
    if (kind == UiPsKind::None || !ps) {
        for (size_t i = 0; i < 16; ++i) {
            const size_t idx = (base_h + i) & kPsTableMask;
            const uintptr_t cur = g_ps_table[idx].shader_ptr.load(std::memory_order_relaxed);
            if (cur == s_key) {
                const auto old_kind = static_cast<UiPsKind>(
                    g_ps_table[idx].kind.load(std::memory_order_relaxed));
                g_ps_table[idx].kind.store(static_cast<uint8_t>(UiPsKind::None), std::memory_order_relaxed);
                g_ps_table[idx].orig_ps.store(ps_key, std::memory_order_release);
                if (old_kind != UiPsKind::None) {
                    AdjustCounters(old_kind, -1);
                }
                return;
            }
            if (cur == 0) {
                return;
            }
        }
        return;
    }

    for (size_t i = 0; i < kPsTableSize; ++i) {
        const size_t idx = (base_h + i) & kPsTableMask;
        const uintptr_t cur = g_ps_table[idx].shader_ptr.load(std::memory_order_relaxed);
        if (cur == 0 || cur == s_key) {
            const auto old_kind = (cur == s_key)
                ? static_cast<UiPsKind>(g_ps_table[idx].kind.load(std::memory_order_relaxed))
                : UiPsKind::None;
            g_ps_table[idx].kind.store(static_cast<uint8_t>(kind), std::memory_order_relaxed);
            g_ps_table[idx].orig_ps.store(ps_key, std::memory_order_relaxed);
            g_ps_table[idx].shader_ptr.store(s_key, std::memory_order_release);
            if (old_kind != kind) {
                if (old_kind != UiPsKind::None) AdjustCounters(old_kind, -1);
                AdjustCounters(kind, +1);
            }
            return;
        }
    }
}

UiPsKind LookupShaderKind(void* bound_shader, ID3D11PixelShader* bound_ps) {
    if (!bound_shader || !bound_ps) return UiPsKind::None;
    const uintptr_t s_key = reinterpret_cast<uintptr_t>(bound_shader);
    const uintptr_t ps_key = reinterpret_cast<uintptr_t>(bound_ps);
    const size_t base_h = (s_key >> 4) * 2654435761u;
    for (size_t i = 0; i < 16; ++i) {
        const size_t idx = (base_h + i) & kPsTableMask;
        const uintptr_t cur = g_ps_table[idx].shader_ptr.load(std::memory_order_acquire);
        if (cur == s_key) {
            const uintptr_t cur_ps = g_ps_table[idx].orig_ps.load(std::memory_order_relaxed);
            if (cur_ps == ps_key) {
                return static_cast<UiPsKind>(g_ps_table[idx].kind.load(std::memory_order_relaxed));
            }
            return UiPsKind::None;
        }
        if (cur == 0) {
            return UiPsKind::None;
        }
    }
    return UiPsKind::None;
}

bool IsSamplerWrap(ID3D11SamplerState* s) {
    if (!s) return false;
    const uintptr_t key = reinterpret_cast<uintptr_t>(s);
    const size_t slot = ((key >> 4) * 2654435761u) & 31u;
    if (g_sampler_wrap_cache[slot].ptr.load(std::memory_order_acquire) == key) {
        return g_sampler_wrap_cache[slot].is_wrap.load(std::memory_order_relaxed) == 2;
    }
    D3D11_SAMPLER_DESC sd = {};
    s->GetDesc(&sd);
    const bool wrap = (sd.AddressU == D3D11_TEXTURE_ADDRESS_WRAP ||
                       sd.AddressV == D3D11_TEXTURE_ADDRESS_WRAP);
    g_sampler_wrap_cache[slot].is_wrap.store(wrap ? 2 : 1, std::memory_order_relaxed);
    g_sampler_wrap_cache[slot].ptr.store(key, std::memory_order_release);
    return wrap;
}

void UpdateFastState() {
    const auto& cfg = config::Get();
    g_cfg_sharpness.store(std::clamp(cfg.ui_sprite_sharpness, 0.0f, 1.0f), std::memory_order_relaxed);
    g_cfg_bicubic_mix.store(cfg.ui_sprite_bicubic ? 1.0f : 0.0f, std::memory_order_relaxed);
    g_cb_dirty.store(true, std::memory_order_release);
    const bool active = cfg.ui_sprite_upscale &&
                        !g_shutting_down.load(std::memory_order_relaxed) &&
                        g_shaders_ready.load(std::memory_order_acquire);
    g_fast_enabled.store(active, std::memory_order_release);
}

uint8_t __fastcall HookedGfxCreatePixelShaderDX11(
    void* gfx_dev, void* gfx_shader, const char* hlsl_src, uint32_t flags) {
    const uint8_t ok = g_orig_create_ps(gfx_dev, gfx_shader, hlsl_src, flags);
    if (ok && gfx_shader && hlsl_src && !g_shutting_down.load(std::memory_order_relaxed)) {
        ID3D11PixelShader* ps = nullptr;
        std::memcpy(&ps, reinterpret_cast<const uint8_t*>(gfx_shader) + 0x10, sizeof(ps));
        const UiPsKind kind = ClassifyUiPixelShaderFromHlsl(hlsl_src);
        RegisterShader(gfx_shader, ps, kind);
    }
    return ok;
}

void __fastcall HookedGfxDrawIndexedDX11(
    void* gfx_ctx, int32_t index_count, uint32_t unused_r8, int32_t base_vertex) {
    ScopedBind upscale(gfx_ctx);
    g_orig_draw_indexed(gfx_ctx, index_count, unused_r8, base_vertex);
}

} // namespace

ScopedBind::ScopedBind(void* gfx_ctx) {
    if (!g_fast_enabled.load(std::memory_order_relaxed) || !gfx_ctx) {
        return;
    }
    const auto* p = reinterpret_cast<const uint8_t*>(gfx_ctx);

    uint8_t ctx_ready = 0;
    std::memcpy(&ctx_ready, p + 0x298, sizeof(ctx_ready));
    if (!ctx_ready) {
        return;
    }

    ID3D11DeviceContext* ctx = nullptr;
    std::memcpy(&ctx, p + 0x2A0, sizeof(ctx));
    if (!ctx) {
        return;
    }

    const void* bound_t0 = nullptr;
    std::memcpy(&bound_t0, p + 0x20, sizeof(bound_t0));
    if (bound_t0 && font_engine::IsUpscaledTooltipRt(bound_t0)) {
        return;
    }

    void* bound_shader = nullptr;
    std::memcpy(&bound_shader, p + 0x220, sizeof(bound_shader));
    if (!bound_shader) {
        return;
    }

    ID3D11PixelShader* bound_ps = nullptr;
    std::memcpy(&bound_ps, reinterpret_cast<const uint8_t*>(bound_shader) + 0x10, sizeof(bound_ps));
    if (!bound_ps) {
        return;
    }

    const UiPsKind kind = LookupShaderKind(bound_shader, bound_ps);
    if (kind == UiPsKind::None) {
        return;
    }

    ID3D11PixelShader* ups_ps = g_upscale_ps[static_cast<size_t>(kind)];
    if (!ups_ps) {
        return;
    }

    if (g_cb_dirty.exchange(false, std::memory_order_acq_rel) && g_cb_ui_upscale) {
        UiUpscaleCB cb = {};
        cb.sharpness = g_cfg_sharpness.load(std::memory_order_relaxed);
        cb.bicubic_mix = g_cfg_bicubic_mix.load(std::memory_order_relaxed);
        ctx->UpdateSubresource(g_cb_ui_upscale, 0, nullptr, &cb, 0, 0);
    }
    if (g_cb_ui_upscale) {
        ctx->PSSetConstantBuffers(3, 1, &g_cb_ui_upscale);
    }

    ID3D11SamplerState* want_samp = g_lin_clamp_sampler;
    const void* bound_s0 = nullptr;
    std::memcpy(&bound_s0, p + 0xA0, sizeof(bound_s0));
    if (bound_s0) {
        ID3D11SamplerState* st = nullptr;
        std::memcpy(&st, bound_s0, sizeof(st));
        if (st) {
            want_samp = IsSamplerWrap(st) ? g_lin_wrap_sampler : g_lin_clamp_sampler;
        }
    }
    if (want_samp) {
        ctx->PSSetSamplers(7, 1, &want_samp);
    }

    ctx->PSSetShader(ups_ps, nullptr, 0);
    ctx_ = ctx;
    orig_ps_ = bound_ps;
}

ScopedBind::~ScopedBind() {
    if (ctx_ && orig_ps_) {
        ctx_->PSSetShader(orig_ps_, nullptr, 0);
        g_upscaled_draws.fetch_add(1, std::memory_order_relaxed);
    }
}

bool InstallHooks() {
    if (g_hooks_active.load(std::memory_order_acquire)) return true;

    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    size_t create_cnt = 0;
    size_t draw_idx_cnt = 0;
    const uintptr_t create_va = rtti::ScanPatternUnique(kSigGfxCreatePixelShaderDX11, &create_cnt);
    const uintptr_t draw_idx_va = rtti::ScanPatternUnique(kSigGfxDrawIndexedDX11, &draw_idx_cnt);

    if (!create_va || !draw_idx_va) {
        log::Warnf("ui_upscaler signature mismatch (CreatePS=%zu, DrawIndexed=%zu); disabled",
                   create_cnt, draw_idx_cnt);
        return false;
    }

    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
        log::Errorf("ui_upscaler MH_Initialize failed: %d", static_cast<int>(st));
        return false;
    }

    g_target_create_ps = reinterpret_cast<void*>(create_va);
    g_target_draw_indexed = reinterpret_cast<void*>(draw_idx_va);

    st = MH_CreateHook(g_target_create_ps, reinterpret_cast<void*>(&HookedGfxCreatePixelShaderDX11),
                       reinterpret_cast<void**>(&g_orig_create_ps));
    if (st != MH_OK) {
        log::Errorf("ui_upscaler MH_CreateHook(GfxCreatePixelShaderDX11) failed: %d", static_cast<int>(st));
        g_target_create_ps = nullptr;
        g_target_draw_indexed = nullptr;
        return false;
    }

    st = MH_CreateHook(g_target_draw_indexed, reinterpret_cast<void*>(&HookedGfxDrawIndexedDX11),
                       reinterpret_cast<void**>(&g_orig_draw_indexed));
    if (st != MH_OK) {
        log::Errorf("ui_upscaler MH_CreateHook(GfxDrawIndexedDX11) failed: %d", static_cast<int>(st));
        MH_RemoveHook(g_target_create_ps);
        g_target_create_ps = nullptr;
        g_target_draw_indexed = nullptr;
        return false;
    }

    MH_QueueEnableHook(g_target_create_ps);
    MH_QueueEnableHook(g_target_draw_indexed);
    st = MH_ApplyQueued();
    if (st != MH_OK) {
        log::Errorf("ui_upscaler MH_ApplyQueued failed: %d", static_cast<int>(st));
        MH_RemoveHook(g_target_create_ps);
        MH_RemoveHook(g_target_draw_indexed);
        g_target_create_ps = nullptr;
        g_target_draw_indexed = nullptr;
        return false;
    }

    g_create_ps_rva = create_va - base;
    g_draw_indexed_rva = draw_idx_va - base;
    g_hooks_active.store(true, std::memory_order_release);
    log::Infof("UI sprite upscaler hooks active (CreatePS=0x%llX, DrawIndexed=0x%llX)",
               static_cast<unsigned long long>(g_create_ps_rva),
               static_cast<unsigned long long>(g_draw_indexed_rva));
    return true;
}

void OnDeviceReady(ID3D11Device* device) {
    if (!device || g_shaders_ready.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_gpu_mutex);
    if (g_shaders_ready.load(std::memory_order_relaxed)) {
        return;
    }

    if (!g_cb_ui_upscale) {
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = sizeof(UiUpscaleCB);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        device->CreateBuffer(&bd, nullptr, &g_cb_ui_upscale);
    }

    auto make_lin_sampler = [&](D3D11_TEXTURE_ADDRESS_MODE mode, ID3D11SamplerState** out_s) {
        if (*out_s) return;
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = mode;
        sd.AddressV = mode;
        sd.AddressW = mode;
        sd.MaxAnisotropy = 1;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MinLOD = 0.0f;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        device->CreateSamplerState(&sd, out_s);
    };
    make_lin_sampler(D3D11_TEXTURE_ADDRESS_CLAMP, &g_lin_clamp_sampler);
    make_lin_sampler(D3D11_TEXTURE_ADDRESS_WRAP, &g_lin_wrap_sampler);

    int compiled = 0;
    for (size_t i = 1; i < kKindCount; ++i) {
        if (g_upscale_ps[i]) {
            ++compiled;
            continue;
        }
        const char* body = ShaderBodyForKind(static_cast<UiPsKind>(i));
        if (!body) continue;
        std::string src = std::string(kHlslUiUpscaleCommon) + "\n" + body + "\n";
        ID3DBlob* blob = nullptr;
        ID3DBlob* err = nullptr;
        HRESULT hr = D3DCompile(src.data(), src.size(), "HVF_UI_Upscale", nullptr, nullptr,
                                "main", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
        if (FAILED(hr) || !blob) {
            if (err) {
                log::Errorf("ui_upscaler D3DCompile(kind=%zu) failed: %s",
                            i, static_cast<const char*>(err->GetBufferPointer()));
                err->Release();
            }
            if (blob) blob->Release();
            continue;
        }
        if (err) err->Release();
        hr = device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_upscale_ps[i]);
        blob->Release();
        if (SUCCEEDED(hr) && g_upscale_ps[i]) {
            ++compiled;
        } else {
            log::Errorf("ui_upscaler CreatePixelShader(kind=%zu) failed: 0x%08lX",
                        i, static_cast<unsigned long>(hr));
        }
    }

    if (compiled > 0 && g_cb_ui_upscale && g_lin_clamp_sampler && g_lin_wrap_sampler) {
        g_shaders_ready.store(true, std::memory_order_release);
        UpdateFastState();
        log::Infof("UI sprite upscaler ready (%d/%zu shaders compiled; classified btn=%u mask=%u flag=%u)",
                   compiled, kKindCount - 1,
                   g_classified_buttons.load(std::memory_order_relaxed),
                   g_classified_masked.load(std::memory_order_relaxed),
                   g_classified_flags.load(std::memory_order_relaxed));
    }
}

void OnConfigChanged() {
    UpdateFastState();
}

void Shutdown() {
    g_shutting_down.store(true, std::memory_order_release);
    g_fast_enabled.store(false, std::memory_order_release);

    log::Infof("ui_upscaler shutdown stats: btn=%u mask=%u flag=%u draws=%llu",
               g_classified_buttons.load(std::memory_order_relaxed),
               g_classified_masked.load(std::memory_order_relaxed),
               g_classified_flags.load(std::memory_order_relaxed),
               static_cast<unsigned long long>(g_upscaled_draws.load(std::memory_order_relaxed)));

    auto unhook = [](void*& target) {
        if (target) {
            MH_DisableHook(target);
            MH_RemoveHook(target);
            target = nullptr;
        }
    };
    unhook(g_target_create_ps);
    unhook(g_target_draw_indexed);

    std::lock_guard<std::mutex> lock(g_gpu_mutex);
    g_shaders_ready.store(false, std::memory_order_release);
    for (auto& ps : g_upscale_ps) {
        if (ps) { ps->Release(); ps = nullptr; }
    }
    if (g_cb_ui_upscale) { g_cb_ui_upscale->Release(); g_cb_ui_upscale = nullptr; }
    if (g_lin_clamp_sampler) { g_lin_clamp_sampler->Release(); g_lin_clamp_sampler = nullptr; }
    if (g_lin_wrap_sampler) { g_lin_wrap_sampler->Release(); g_lin_wrap_sampler = nullptr; }
    g_hooks_active.store(false, std::memory_order_release);
}

UpscalerDiagnostics GetDiagnostics() {
    UpscalerDiagnostics d;
    d.hooks_active = g_hooks_active.load(std::memory_order_relaxed);
    d.shaders_ready = g_shaders_ready.load(std::memory_order_relaxed);
    d.create_ps_rva = g_create_ps_rva;
    d.draw_indexed_rva = g_draw_indexed_rva;
    d.classified_shaders = g_classified_total.load(std::memory_order_relaxed);
    d.classified_buttons = g_classified_buttons.load(std::memory_order_relaxed);
    d.classified_masked = g_classified_masked.load(std::memory_order_relaxed);
    d.classified_flags = g_classified_flags.load(std::memory_order_relaxed);
    d.upscaled_draws = g_upscaled_draws.load(std::memory_order_relaxed);
    return d;
}

} // namespace hvf::ui_upscaler
