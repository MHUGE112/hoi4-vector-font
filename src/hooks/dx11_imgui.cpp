#include "hooks/dx11_imgui.h"
#include "core/config.h"
#include "core/log.h"
#include "core/paths.h"
#include "fonts/dwrite_enum.h"
#include "fonts/dwrite_rasterizer.h"
#include "fonts/font_engine.h"
#include "hooks/ui_upscaler.h"

#include <windows.h>
#include <shellapi.h>
#include <d3d11.h>
#include <dxgi.h>

#include <MinHook.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace hvf::overlay {

namespace {

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

PresentFn g_orig_present = nullptr;
ResizeBuffersFn g_orig_resize = nullptr;
void* g_present_target = nullptr;
void* g_resize_target = nullptr;

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
std::atomic<ID3D11Device*> g_device_atomic{ nullptr };
std::atomic<ID3D11DeviceContext*> g_context_atomic{ nullptr };
std::atomic<uint32_t> g_width_atomic{ 0 };
std::atomic<uint32_t> g_height_atomic{ 0 };
ID3D11RenderTargetView* g_rtv = nullptr;
HWND g_hwnd = nullptr;
WNDPROC g_orig_wndproc = nullptr;

UINT g_width = 0;
UINT g_height = 0;

bool g_imgui_ready = false;
std::atomic<bool> g_visible{ false };
std::atomic<bool> g_shutting_down{ false };
std::mutex g_mutex;
std::mutex g_rtti_mutex;

std::vector<RttiStatus> g_rtti_statuses;

// Fonts (public ImGui API only; glyph ranges must remain alive for atlas build)
ImFont* g_font_regular = nullptr;
ImFont* g_font_bold = nullptr;
ImFont* g_font_small = nullptr;
ImVector<ImWchar> g_full_glyph_ranges;
ImVector<ImWchar> g_ui_glyph_ranges;

// UI state
int g_active_page = 0;      // 0..3 = Body/Heading/Map/Typewriter, 4 = Render, 5 = Diagnostics
int g_prev_active_page = -1;
char g_search_buf[4][128] = {};
std::string g_status_toast;
double g_toast_expire_time = 0.0;
uint32_t g_pending_dirty_mask = 0;
double g_last_slider_flush_time = 0.0;
std::unordered_map<ImGuiID, float> g_toggle_anim;

// Grand Strategy Atelier palette (Obsidian Slate + Warm Champagne Brass)
constexpr ImU32 kColWindowBg      = IM_COL32(17, 20, 27, 248);
constexpr ImU32 kColSidebarBg     = IM_COL32(13, 15, 20, 250);
constexpr ImU32 kColHeaderBg      = IM_COL32(20, 24, 33, 252);
constexpr ImU32 kColFooterBg      = IM_COL32(14, 17, 23, 252);
constexpr ImU32 kColCardBg        = IM_COL32(23, 27, 36, 255);
constexpr ImU32 kColCardBorder    = IM_COL32(38, 44, 58, 255);
constexpr ImU32 kColRecessedBg    = IM_COL32(15, 18, 25, 255);
constexpr ImU32 kColRecessedBdr   = IM_COL32(42, 48, 64, 255);
constexpr ImU32 kColDivider       = IM_COL32(36, 41, 54, 255);

constexpr ImU32 kColBrass         = IM_COL32(212, 168, 87, 255);
constexpr ImU32 kColBrassBright   = IM_COL32(228, 187, 110, 255);
constexpr ImU32 kColBrassDeep     = IM_COL32(163, 122, 50, 255);
constexpr ImU32 kColBrassSoft     = IM_COL32(212, 168, 87, 36);
constexpr ImU32 kColBrassSoftBdr  = IM_COL32(212, 168, 87, 120);
constexpr ImU32 kColBrassText     = IM_COL32(245, 230, 196, 255);

constexpr ImU32 kColEmerald       = IM_COL32(63, 169, 120, 255);
constexpr ImU32 kColEmeraldText   = IM_COL32(76, 195, 138, 255);
constexpr ImU32 kColAmber         = IM_COL32(230, 172, 69, 255);
constexpr ImU32 kColCoral         = IM_COL32(224, 93, 93, 255);
constexpr ImU32 kColTrackOff      = IM_COL32(38, 44, 58, 255);
constexpr ImU32 kColTrackHover    = IM_COL32(50, 58, 76, 255);

constexpr ImU32 kColTextPrimary   = IM_COL32(239, 242, 247, 255);
constexpr ImU32 kColTextSecondary = IM_COL32(183, 192, 206, 255);
constexpr ImU32 kColTextMuted     = IM_COL32(118, 129, 149, 255);
constexpr ImU32 kColHoverBg       = IM_COL32(32, 38, 52, 255);

std::string ToLowerUtf8(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

const char* WeightLabel(int weight) {
    if (weight <= 150) return "极细";
    if (weight <= 250) return "特细";
    if (weight <= 350) return "细体";
    if (weight <= 450) return "常规";
    if (weight <= 550) return "中等";
    if (weight <= 650) return "半粗";
    if (weight <= 750) return "粗体";
    if (weight <= 850) return "特粗";
    return "黑体";
}

void ShowToast(std::string msg) {
    g_status_toast = std::move(msg);
    if (g_imgui_ready) {
        g_toast_expire_time = ImGui::GetTime() + 3.0;
    }
}

void ReleaseRenderTarget() {
    if (g_rtv) {
        g_rtv->Release();
        g_rtv = nullptr;
    }
}

void CreateRenderTarget(IDXGISwapChain* swap_chain) {
    if (!swap_chain || !g_device) return;
    ReleaseRenderTarget();

    ID3D11Texture2D* back_buffer = nullptr;
    HRESULT hr = swap_chain->GetBuffer(0, IID_PPV_ARGS(&back_buffer));
    if (SUCCEEDED(hr) && back_buffer) {
        D3D11_TEXTURE2D_DESC desc = {};
        back_buffer->GetDesc(&desc);
        g_width = desc.Width;
        g_height = desc.Height;
        g_width_atomic.store(g_width, std::memory_order_relaxed);
        g_height_atomic.store(g_height, std::memory_order_relaxed);

        hr = g_device->CreateRenderTargetView(back_buffer, nullptr, &g_rtv);
        back_buffer->Release();
        if (FAILED(hr)) {
            log::Errorf("CreateRenderTargetView failed: 0x%08lX", static_cast<unsigned long>(hr));
        }
    }
}

bool FileExistsA(const char* path) {
    DWORD attr = GetFileAttributesA(path);
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

void LoadChineseImGuiFont(ImGuiIO& io) {
    static const char* kRegularCandidates[] = {
        "C:\\Windows\\Fonts\\msyh.ttc",
        "C:\\Windows\\Fonts\\msyh.ttf",
        "C:\\Windows\\Fonts\\simhei.ttf",
        "C:\\Windows\\Fonts\\simsun.ttc",
    };
    static const char* kBoldCandidates[] = {
        "C:\\Windows\\Fonts\\msyhbd.ttc",
        "C:\\Windows\\Fonts\\msyh.ttc",
        "C:\\Windows\\Fonts\\simhei.ttf",
    };

    const char* regular_path = nullptr;
    for (const char* path : kRegularCandidates) {
        if (FileExistsA(path)) {
            regular_path = path;
            break;
        }
    }

    const char* bold_path = nullptr;
    for (const char* path : kBoldCandidates) {
        if (FileExistsA(path)) {
            bold_path = path;
            break;
        }
    }

    if (regular_path) {
        static const ImWchar kArrowRanges[] = { 0x2190, 0x21FF, 0 };
        static const ImWchar kUiExtraRanges[] = {
            0x00A0, 0x00FF, // · × etc.
            0x2000, 0x206F, // “ ” — … etc.
            0x2190, 0x21FF, // arrows
            0x3000, 0x303F, // CJK punctuation
            0xFF00, 0xFFEF, // fullwidth ASCII/punctuation
            0
        };
        // Explicit backup for every UI glyph that may be missing from ImGui's simplified common table
        static const char* kExtraUiGlyphs =
            "·×“”帧耗渲染息喘提降频延迟队列时钟豁免骤阈挡栏锐清晰糊字型体粗斜描边阴影"
            "缩偏移距排版测诊断状启禁用关默认保重载刷新览目搜索键稳跟手滑块卡预配置兼"
            "容国策图标肖像旗边框标题正文地图大打机悬停示窗口像素灰度次饱和锯齿各向异性"
            "双三次自适应保护折行裁剪宽补偏锚点对齐实时开关控制切隐移拖动滚轮盘推演走表"
            "均衡极致流畅激待暂速累计每秒次地址虚槽位捕获已就绪未找到激活"
            "冗屏廓擎栅楷槛烁焙矢辑逻钮";

        g_full_glyph_ranges.clear();
        {
            ImFontGlyphRangesBuilder builder;
            builder.AddRanges(io.Fonts->GetGlyphRangesChineseFull());
            builder.AddRanges(kArrowRanges);
            builder.AddText(kExtraUiGlyphs);
            builder.BuildRanges(&g_full_glyph_ranges);
        }

        g_ui_glyph_ranges.clear();
        {
            ImFontGlyphRangesBuilder builder;
            builder.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
            builder.AddRanges(kUiExtraRanges);
            builder.AddText(kExtraUiGlyphs);
            for (const auto& f : fonts::GetFamilies()) {
                builder.AddText(f.display_zh.c_str());
                builder.AddText(f.canonical_en.c_str());
            }
            for (const auto& cf : fonts::GetCustomFontFiles()) {
                builder.AddText(cf.c_str());
            }
            builder.BuildRanges(&g_ui_glyph_ranges);
        }

        g_font_regular = io.Fonts->AddFontFromFileTTF(
            regular_path, 16.5f, nullptr, g_full_glyph_ranges.Data);
        g_font_small = io.Fonts->AddFontFromFileTTF(
            regular_path, 14.5f, nullptr, g_ui_glyph_ranges.Data);
        log::Infof("ImGui loaded CJK UI font: %s", regular_path);
    } else {
        log::Warn("No system CJK font found for ImGui; falling back to default bitmap font");
        g_font_regular = io.Fonts->AddFontDefault();
        g_font_small = g_font_regular;
    }

    if (bold_path) {
        g_font_bold = io.Fonts->AddFontFromFileTTF(
            bold_path, 19.5f, nullptr, g_ui_glyph_ranges.Data);
    } else {
        g_font_bold = g_font_regular;
    }
}

void ApplyCleanTheme() {
    ImGui::StyleColorsDark();
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 10.0f;
    s.ChildRounding = 8.0f;
    s.FrameRounding = 6.0f;
    s.PopupRounding = 7.0f;
    s.GrabRounding = 6.0f;
    s.ScrollbarRounding = 8.0f;
    s.TabRounding = 6.0f;
    s.WindowBorderSize = 1.0f;
    s.ChildBorderSize = 1.0f;
    s.FrameBorderSize = 1.0f;
    s.PopupBorderSize = 1.0f;
    s.ScrollbarSize = 10.0f;
    s.GrabMinSize = 12.0f;
    s.WindowPadding = ImVec2(14.0f, 12.0f);
    s.FramePadding = ImVec2(10.0f, 6.0f);
    s.ItemSpacing = ImVec2(8.0f, 8.0f);
    s.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
    s.CellPadding = ImVec2(8.0f, 5.0f);

    ImVec4* c = s.Colors;
    c[ImGuiCol_Text]                 = ImColor(kColTextPrimary);
    c[ImGuiCol_TextDisabled]         = ImColor(kColTextMuted);
    c[ImGuiCol_WindowBg]             = ImColor(kColWindowBg);
    c[ImGuiCol_ChildBg]              = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_PopupBg]              = ImVec4(0.09f, 0.11f, 0.15f, 0.98f);
    c[ImGuiCol_Border]               = ImColor(kColCardBorder);
    c[ImGuiCol_BorderShadow]         = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_FrameBg]              = ImColor(kColRecessedBg);
    c[ImGuiCol_FrameBgHovered]       = ImVec4(0.11f, 0.13f, 0.18f, 1.0f);
    c[ImGuiCol_FrameBgActive]        = ImVec4(0.13f, 0.16f, 0.22f, 1.0f);
    c[ImGuiCol_Button]               = ImVec4(0.13f, 0.16f, 0.21f, 1.0f);
    c[ImGuiCol_ButtonHovered]        = ImVec4(0.18f, 0.21f, 0.28f, 1.0f);
    c[ImGuiCol_ButtonActive]         = ImVec4(0.22f, 0.26f, 0.34f, 1.0f);
    c[ImGuiCol_Header]               = ImColor(kColBrassSoft);
    c[ImGuiCol_HeaderHovered]        = ImVec4(0.83f, 0.66f, 0.34f, 0.22f);
    c[ImGuiCol_HeaderActive]         = ImVec4(0.83f, 0.66f, 0.34f, 0.30f);
    c[ImGuiCol_SliderGrab]           = ImColor(kColBrass);
    c[ImGuiCol_SliderGrabActive]     = ImColor(kColBrassBright);
    c[ImGuiCol_CheckMark]            = ImColor(kColBrassBright);
    c[ImGuiCol_ScrollbarBg]          = ImVec4(0.05f, 0.06f, 0.09f, 0.45f);
    c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.24f, 0.28f, 0.36f, 0.85f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.35f, 0.40f, 0.50f, 0.95f);
    c[ImGuiCol_ScrollbarGrabActive]  = ImColor(kColBrass);
    c[ImGuiCol_Separator]            = ImColor(kColDivider);
    c[ImGuiCol_TableHeaderBg]        = ImVec4(0.09f, 0.11f, 0.15f, 1.0f);
    c[ImGuiCol_TableBorderStrong]    = ImColor(kColCardBorder);
    c[ImGuiCol_TableBorderLight]     = ImVec4(0.14f, 0.17f, 0.22f, 0.70f);
    c[ImGuiCol_TableRowBg]           = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_TableRowBgAlt]        = ImVec4(1.0f, 1.0f, 1.0f, 0.025f);
}

LRESULT CALLBACK HookedWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (!g_shutting_down.load()) {
        const int hotkey = config::Get().overlay_hotkey;
        if (msg == WM_KEYDOWN && static_cast<int>(wparam) == hotkey && ((lparam & (1LL << 30)) == 0)) {
            bool next = !g_visible.load();
            g_visible.store(next);
            log::Infof("Overlay toggled -> %s", next ? "VISIBLE" : "HIDDEN");
            return 0;
        }

        if (g_imgui_ready && g_visible.load()) {
            if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wparam, lparam)) {
                return TRUE;
            }
            ImGuiIO& io = ImGui::GetIO();
            if (io.WantCaptureMouse) {
                switch (msg) {
                    case WM_LBUTTONDOWN:
                    case WM_LBUTTONUP:
                    case WM_LBUTTONDBLCLK:
                    case WM_RBUTTONDOWN:
                    case WM_RBUTTONUP:
                    case WM_RBUTTONDBLCLK:
                    case WM_MBUTTONDOWN:
                    case WM_MBUTTONUP:
                    case WM_MOUSEWHEEL:
                    case WM_MOUSEHWHEEL:
                    case WM_MOUSEMOVE:
                        return 0;
                    default:
                        break;
                }
            }
            if (io.WantCaptureKeyboard) {
                switch (msg) {
                    case WM_KEYDOWN:
                    case WM_KEYUP:
                    case WM_SYSKEYDOWN:
                    case WM_SYSKEYUP:
                    case WM_CHAR:
                        return 0;
                    default:
                        break;
                }
            }
        }
    }

    return g_orig_wndproc ? CallWindowProcW(g_orig_wndproc, hwnd, msg, wparam, lparam)
                          : DefWindowProcW(hwnd, msg, wparam, lparam);
}

void InitImGui(IDXGISwapChain* swap_chain) {
    if (g_imgui_ready) return;

    HRESULT hr = swap_chain->GetDevice(IID_PPV_ARGS(&g_device));
    if (FAILED(hr) || !g_device) {
        log::Errorf("swap_chain->GetDevice failed: 0x%08lX", static_cast<unsigned long>(hr));
        return;
    }
    g_device->GetImmediateContext(&g_context);
    g_device_atomic.store(g_device);
    g_context_atomic.store(g_context);
    font_engine::OnDeviceReady();
    ui_upscaler::OnDeviceReady(g_device);

    DXGI_SWAP_CHAIN_DESC desc = {};
    if (FAILED(swap_chain->GetDesc(&desc)) || !desc.OutputWindow) {
        log::Error("swap_chain->GetDesc failed");
        return;
    }
    g_hwnd = desc.OutputWindow;

    CreateRenderTarget(swap_chain);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // do not write imgui.ini into game root
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    ApplyCleanTheme();
    LoadChineseImGuiFont(io);

    ImGui_ImplWin32_Init(g_hwnd);
    ImGui_ImplDX11_Init(g_device, g_context);

    g_orig_wndproc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&HookedWndProc)));

    g_imgui_ready = true;
    log::Infof("DX11 ImGui overlay initialized (%ux%u, HWND=0x%p, hotkey=%s)",
               g_width, g_height, g_hwnd,
               config::VkCodeToName(config::Get().overlay_hotkey).c_str());
}

// ============================================================================
// Custom Vector Widgets (Public imgui.h + ImDrawList only)
// ============================================================================

void HelpTooltip(const char* desc) {
    if (!desc || !desc[0]) return;
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(11.0f, 9.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 7.0f);
        ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.09f, 0.11f, 0.15f, 0.98f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.32f, 0.27f, 0.19f, 0.90f));
        ImGui::BeginTooltip();
        if (g_font_small) ImGui::PushFont(g_font_small);
        ImGui::PushTextWrapPos(360.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, ImColor(kColTextPrimary).Value);
        ImGui::TextUnformatted(desc);
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
        if (g_font_small) ImGui::PopFont();
        ImGui::EndTooltip();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(2);
    }
}

bool ToggleSwitch(const char* id, bool* v, bool use_emerald = true) {
    constexpr float kW = 38.0f;
    constexpr float kH = 20.0f;
    constexpr float kR = 7.5f;

    ImGui::PushID(id);
    const ImGuiID anim_id = ImGui::GetID("anim");
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton("##sw", ImVec2(kW, kH));
    if (pressed) {
        *v = !(*v);
    }
    const bool hovered = ImGui::IsItemHovered();
    ImGui::PopID();

    float& t = g_toggle_anim[anim_id];
    const float target = *v ? 1.0f : 0.0f;
    const float dt = std::min(ImGui::GetIO().DeltaTime, 0.05f);
    if (std::fabs(target - t) < 0.005f) {
        t = target;
    } else {
        t += (target - t) * std::min(1.0f, dt * 14.0f);
    }

    auto lerp_col = [](ImU32 a, ImU32 b, float f) -> ImU32 {
        const ImVec4 va = ImGui::ColorConvertU32ToFloat4(a);
        const ImVec4 vb = ImGui::ColorConvertU32ToFloat4(b);
        return ImGui::ColorConvertFloat4ToU32(ImVec4(
            va.x + (vb.x - va.x) * f,
            va.y + (vb.y - va.y) * f,
            va.z + (vb.z - va.z) * f,
            va.w + (vb.w - va.w) * f));
    };

    const ImU32 on_col = use_emerald ? kColEmerald : kColBrass;
    const ImU32 off_col = hovered ? kColTrackHover : kColTrackOff;
    const ImU32 track_col = lerp_col(off_col, on_col, t);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, ImVec2(pos.x + kW, pos.y + kH), track_col, kH * 0.5f);
    if (!(*v) || hovered) {
        dl->AddRect(pos, ImVec2(pos.x + kW, pos.y + kH),
                    hovered ? kColBrassSoftBdr : IM_COL32(60, 68, 86, 120),
                    kH * 0.5f, 0, 1.0f);
    }

    const float pad = 2.5f;
    const float cx = pos.x + pad + kR + t * (kW - (pad + kR) * 2.0f);
    const float cy = pos.y + kH * 0.5f;
    dl->AddCircleFilled(ImVec2(cx, cy + 1.0f), kR, IM_COL32(0, 0, 0, 75), 18);
    dl->AddCircleFilled(ImVec2(cx, cy), kR, IM_COL32(250, 250, 252, 255), 18);
    return pressed;
}

bool ToggleRow(const char* id, const char* title, const char* subtitle, bool* v,
               const char* tooltip, bool use_emerald = true) {
    ImGui::PushID(id);
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float row_h = (subtitle && subtitle[0]) ? 40.0f : 30.0f;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    ImGui::SetCursorScreenPos(pos);
    const bool row_clicked = ImGui::InvisibleButton("##row_hit", ImVec2(std::max(10.0f, avail_w - 44.0f), row_h));
    const bool row_hovered = ImGui::IsItemHovered();
    if (tooltip) HelpTooltip(tooltip);
    if (row_clicked) {
        *v = !(*v);
    }

    if (row_hovered) {
        dl->AddRectFilled(ImVec2(pos.x - 6.0f, pos.y - 1.0f),
                          ImVec2(pos.x + avail_w + 6.0f, pos.y + row_h + 1.0f),
                          IM_COL32(255, 255, 255, 10), 6.0f);
    }

    const float text_y = (subtitle && subtitle[0]) ? (pos.y + 2.0f) : (pos.y + (row_h - ImGui::GetTextLineHeight()) * 0.5f);
    dl->AddText(ImVec2(pos.x, text_y), *v ? kColTextPrimary : kColTextSecondary, title);
    if (subtitle && subtitle[0]) {
        ImFont* sf = g_font_small ? g_font_small : ImGui::GetFont();
        const float sf_sz = sf->FontSize;
        dl->AddText(sf, sf_sz, ImVec2(pos.x, pos.y + 20.0f), kColTextMuted, subtitle);
    }

    ImGui::SetCursorScreenPos(ImVec2(pos.x + avail_w - 38.0f, pos.y + (row_h - 20.0f) * 0.5f));
    const bool sw_changed = ToggleSwitch("##sw", v, use_emerald);
    if (tooltip) HelpTooltip(tooltip);

    ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + row_h + 4.0f));
    ImGui::Dummy(ImVec2(0.0f, 0.0f));
    ImGui::PopID();
    return row_clicked || sw_changed;
}

bool SegmentedControl(const char* id, int* value, const char* const* labels, int count,
                      const char* const* tooltips = nullptr, float height = 30.0f) {
    if (count <= 0) return false;
    ImGui::PushID(id);
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const float pad = 3.0f;
    const float seg_w = (avail_w - pad * 2.0f) / static_cast<float>(count);
    ImDrawList* dl = ImGui::GetWindowDrawList();

    dl->AddRectFilled(pos, ImVec2(pos.x + avail_w, pos.y + height), kColRecessedBg, 7.0f);
    dl->AddRect(pos, ImVec2(pos.x + avail_w, pos.y + height), kColCardBorder, 7.0f, 0, 1.0f);

    bool changed = false;
    ImFont* fnt = g_font_small ? g_font_small : ImGui::GetFont();
    const float fnt_sz = fnt->FontSize;

    for (int i = 0; i < count; ++i) {
        const ImVec2 sp(pos.x + pad + seg_w * static_cast<float>(i), pos.y + pad);
        const ImVec2 se(sp.x + seg_w, pos.y + height - pad);
        ImGui::SetCursorScreenPos(sp);
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##seg", ImVec2(std::max(1.0f, seg_w), height - pad * 2.0f))) {
            if (*value != i) {
                *value = i;
                changed = true;
            }
        }
        const bool hovered = ImGui::IsItemHovered();
        if (tooltips && tooltips[i]) {
            HelpTooltip(tooltips[i]);
        }
        ImGui::PopID();

        const bool selected = (*value == i);
        if (selected) {
            dl->AddRectFilled(sp, se, kColBrassSoft, 5.0f);
            dl->AddRect(sp, se, kColBrassSoftBdr, 5.0f, 0, 1.0f);
        } else if (hovered) {
            dl->AddRectFilled(sp, se, IM_COL32(255, 255, 255, 14), 5.0f);
        }

        const ImVec2 tsz = fnt->CalcTextSizeA(fnt_sz, FLT_MAX, 0.0f, labels[i]);
        const ImVec2 tp(std::floor(sp.x + (seg_w - tsz.x) * 0.5f),
                        std::floor(sp.y + (height - pad * 2.0f - tsz.y) * 0.5f));
        dl->AddText(fnt, fnt_sz, tp,
                    selected ? kColBrassText : (hovered ? kColTextPrimary : kColTextSecondary),
                    labels[i]);
    }

    ImGui::SetCursorScreenPos(ImVec2(pos.x, pos.y + height + 6.0f));
    ImGui::Dummy(ImVec2(0.0f, 0.0f));
    ImGui::PopID();
    return changed;
}

bool StyledSliderInt(const char* id, const char* label, const char* val_text,
                     int* value, int min_v, int max_v, const char* tooltip, bool* out_deactivated) {
    ImGui::PushID(id);
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const ImVec2 row_pos = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    dl->AddText(row_pos, kColTextSecondary, label);
    ImFont* sf = g_font_small ? g_font_small : ImGui::GetFont();
    const float sf_sz = sf->FontSize;
    const ImVec2 vsz = sf->CalcTextSizeA(sf_sz, FLT_MAX, 0.0f, val_text);
    const ImVec2 pill_min(row_pos.x + avail_w - vsz.x - 14.0f, row_pos.y - 1.0f);
    const ImVec2 pill_max(row_pos.x + avail_w, row_pos.y + ImGui::GetTextLineHeight() + 1.0f);
    dl->AddRectFilled(pill_min, pill_max, kColBrassSoft, 4.0f);
    dl->AddText(sf, sf_sz,
                ImVec2(std::floor(pill_min.x + 7.0f),
                       std::floor(pill_min.y + (pill_max.y - pill_min.y - vsz.y) * 0.5f)),
                kColBrassBright, val_text);

    ImGui::SetCursorScreenPos(ImVec2(row_pos.x, row_pos.y + ImGui::GetTextLineHeight() + 4.0f));
    ImGui::SetNextItemWidth(avail_w);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f, 3.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImColor(kColRecessedBg).Value);
    ImGui::PushStyleColor(ImGuiCol_Border, ImColor(kColRecessedBdr).Value);
    const bool changed = ImGui::SliderInt("##sl", value, min_v, max_v, "");
    if (out_deactivated) *out_deactivated = ImGui::IsItemDeactivatedAfterEdit();
    if (tooltip) HelpTooltip(tooltip);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    ImGui::PopID();
    return changed;
}

bool StyledSliderFloat(const char* id, const char* label, const char* val_text,
                       float* value, float min_v, float max_v, const char* tooltip, bool* out_deactivated) {
    ImGui::PushID(id);
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const ImVec2 row_pos = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    dl->AddText(row_pos, kColTextSecondary, label);
    ImFont* sf = g_font_small ? g_font_small : ImGui::GetFont();
    const float sf_sz = sf->FontSize;
    const ImVec2 vsz = sf->CalcTextSizeA(sf_sz, FLT_MAX, 0.0f, val_text);
    const ImVec2 pill_min(row_pos.x + avail_w - vsz.x - 14.0f, row_pos.y - 1.0f);
    const ImVec2 pill_max(row_pos.x + avail_w, row_pos.y + ImGui::GetTextLineHeight() + 1.0f);
    dl->AddRectFilled(pill_min, pill_max, kColBrassSoft, 4.0f);
    dl->AddText(sf, sf_sz,
                ImVec2(std::floor(pill_min.x + 7.0f),
                       std::floor(pill_min.y + (pill_max.y - pill_min.y - vsz.y) * 0.5f)),
                kColBrassBright, val_text);

    ImGui::SetCursorScreenPos(ImVec2(row_pos.x, row_pos.y + ImGui::GetTextLineHeight() + 4.0f));
    ImGui::SetNextItemWidth(avail_w);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f, 3.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImColor(kColRecessedBg).Value);
    ImGui::PushStyleColor(ImGuiCol_Border, ImColor(kColRecessedBdr).Value);
    const bool changed = ImGui::SliderFloat("##sl", value, min_v, max_v, "");
    if (out_deactivated) *out_deactivated = ImGui::IsItemDeactivatedAfterEdit();
    if (tooltip) HelpTooltip(tooltip);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
    ImGui::Dummy(ImVec2(0.0f, 2.0f));
    ImGui::PopID();
    return changed;
}

void DrawCardHeader(const char* title, const char* badge) {
    if (!title || !title[0]) return;
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    dl->AddRectFilled(ImVec2(p.x, p.y + 3.0f), ImVec2(p.x + 3.0f, p.y + 15.0f), kColBrass, 2.0f);
    dl->AddText(ImVec2(p.x + 10.0f, p.y), kColTextPrimary, title);
    if (badge && badge[0]) {
        ImFont* sf = g_font_small ? g_font_small : ImGui::GetFont();
        const float sf_sz = sf->FontSize;
        const ImVec2 bsz = sf->CalcTextSizeA(sf_sz, FLT_MAX, 0.0f, badge);
        dl->AddText(sf, sf_sz, ImVec2(p.x + avail_w - bsz.x, p.y + 1.0f), kColTextMuted, badge);
    }
    const float line_y = p.y + 23.0f;
    dl->AddLine(ImVec2(p.x, line_y), ImVec2(p.x + avail_w, line_y), kColDivider, 1.0f);
    ImGui::SetCursorScreenPos(ImVec2(p.x, line_y + 9.0f));
    ImGui::Dummy(ImVec2(0.0f, 0.0f));
}

bool CardBegin(const char* id, const char* title, const char* badge = nullptr, float fixed_h = 0.0f) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImColor(kColCardBg).Value);
    ImGui::PushStyleColor(ImGuiCol_Border, ImColor(kColCardBorder).Value);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 12.0f));
    ImGuiChildFlags cflags = ImGuiChildFlags_Borders;
    if (fixed_h <= 0.0f) {
        cflags |= ImGuiChildFlags_AutoResizeY;
    }
    const bool open = ImGui::BeginChild(id, ImVec2(0.0f, fixed_h), cflags,
                                        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (open && title) {
        DrawCardHeader(title, badge);
    }
    return open;
}

void CardEnd() {
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

bool NavItem(const char* id, const char* title, const char* sub, bool active) {
    ImGui::PushID(id);
    const float w = ImGui::GetContentRegionAvail().x;
    const float h = 36.0f;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton("##nav", ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    ImGui::PopID();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (active) {
        dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), kColBrassSoft, 7.0f);
        dl->AddRect(pos, ImVec2(pos.x + w, pos.y + h), kColBrassSoftBdr, 7.0f, 0, 1.0f);
        dl->AddRectFilled(ImVec2(pos.x + 1.0f, pos.y + 8.0f),
                          ImVec2(pos.x + 4.0f, pos.y + h - 8.0f),
                          kColBrassBright, 2.0f);
    } else if (hovered) {
        dl->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), kColHoverBg, 7.0f);
    }

    const float ty = std::floor(pos.y + (h - ImGui::GetTextLineHeight()) * 0.5f);
    dl->AddText(ImVec2(pos.x + 14.0f, ty),
                active ? kColBrassText : (hovered ? kColTextPrimary : kColTextSecondary),
                title);
    if (sub && sub[0]) {
        ImFont* sf = g_font_small ? g_font_small : ImGui::GetFont();
        const float sf_sz = sf->FontSize;
        const ImVec2 ssz = sf->CalcTextSizeA(sf_sz, FLT_MAX, 0.0f, sub);
        dl->AddText(sf, sf_sz,
                    ImVec2(std::floor(pos.x + w - ssz.x - 10.0f),
                           std::floor(pos.y + (h - ssz.y) * 0.5f)),
                    active ? kColBrassBright : kColTextMuted,
                    sub);
    }
    return pressed;
}

bool PresetCard(const char* id, const char* title, const char* desc, ImU32 accent, float width, const char* tooltip) {
    ImGui::PushID(id);
    constexpr float h = 68.0f;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton("##preset", ImVec2(width, h));
    const bool hovered = ImGui::IsItemHovered();
    if (tooltip) HelpTooltip(tooltip);
    ImGui::PopID();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + h),
                      hovered ? IM_COL32(31, 37, 49, 255) : kColRecessedBg, 8.0f);
    dl->AddRect(pos, ImVec2(pos.x + width, pos.y + h),
                hovered ? kColBrassSoftBdr : kColCardBorder, 8.0f, 0, 1.0f);
    dl->AddRectFilled(ImVec2(pos.x + 10.0f, pos.y),
                      ImVec2(pos.x + width - 10.0f, pos.y + 3.0f),
                      accent, 2.0f);

    dl->AddText(ImVec2(pos.x + 12.0f, pos.y + 12.0f),
                hovered ? kColBrassText : kColTextPrimary, title);
    ImFont* sf = g_font_small ? g_font_small : ImGui::GetFont();
    const float sf_sz = sf->FontSize;
    dl->AddText(sf, sf_sz, ImVec2(pos.x + 12.0f, pos.y + 35.0f),
                kColTextMuted, desc, nullptr, width - 24.0f);
    return pressed;
}

void StatCard(const char* label, const char* value, const char* sub, ImU32 accent_col, float width) {
    constexpr float h = 72.0f;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(width, h));

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + h), kColCardBg, 8.0f);
    dl->AddRect(pos, ImVec2(pos.x + width, pos.y + h), kColCardBorder, 8.0f, 0, 1.0f);
    dl->AddRectFilled(ImVec2(pos.x, pos.y + 14.0f), ImVec2(pos.x + 3.0f, pos.y + h - 14.0f), accent_col, 2.0f);

    ImFont* sf = g_font_small ? g_font_small : ImGui::GetFont();
    const float sf_sz = sf->FontSize;
    dl->AddText(sf, sf_sz, ImVec2(pos.x + 12.0f, pos.y + 9.0f), kColTextMuted, label);
    ImFont* bf = g_font_bold ? g_font_bold : ImGui::GetFont();
    const float bf_sz = bf->FontSize;
    dl->AddText(bf, bf_sz, ImVec2(pos.x + 12.0f, pos.y + 26.0f), kColTextPrimary, value);
    dl->AddText(sf, sf_sz, ImVec2(pos.x + 12.0f, pos.y + 50.0f), kColTextSecondary, sub);
}

void DrawPageTitle(const char* title, const char* desc, const char* pill = nullptr, bool pill_emerald = false) {
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    ImFont* bf = g_font_bold ? g_font_bold : ImGui::GetFont();
    dl->AddText(bf, bf->FontSize, p, kColTextPrimary, title);
    if (pill && pill[0]) {
        ImFont* sf = g_font_small ? g_font_small : ImGui::GetFont();
        const float sf_sz = sf->FontSize;
        const ImVec2 psz = sf->CalcTextSizeA(sf_sz, FLT_MAX, 0.0f, pill);
        const ImVec2 pmin(p.x + avail_w - psz.x - 16.0f, p.y + 2.0f);
        const ImVec2 pmax(p.x + avail_w, p.y + 24.0f);
        dl->AddRectFilled(pmin, pmax, pill_emerald ? IM_COL32(63, 169, 120, 42) : kColBrassSoft, 5.0f);
        dl->AddRect(pmin, pmax, pill_emerald ? IM_COL32(76, 195, 138, 135) : kColBrassSoftBdr, 5.0f, 0, 1.0f);
        dl->AddText(sf, sf_sz,
                    ImVec2(std::floor(pmin.x + 8.0f), std::floor(pmin.y + (22.0f - psz.y) * 0.5f)),
                    pill_emerald ? kColEmeraldText : kColBrassText, pill);
    }
    ImFont* sf = g_font_small ? g_font_small : ImGui::GetFont();
    dl->AddText(sf, sf->FontSize, ImVec2(p.x, p.y + 24.0f), kColTextMuted, desc);
    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + 46.0f));
    ImGui::Dummy(ImVec2(0.0f, 0.0f));
}

// ============================================================================
// Content Pages
// ============================================================================

void DrawCategoryPage(int tab_idx, config::FontCategory cat,
                      uint32_t& out_immediate, uint32_t& out_debounced) {
    static const char* kTitles[] = { "正文字体", "标题字体", "地图大字", "打字机字体" };
    static const char* kDescs[]  = {
        "控制事件正文、国策描述、科技、提示框、顶部栏数值与日期时间",
        "控制国家名标题、事件大标题、菜单主标题等大号文字",
        "控制 3D 地图上的国家名称与海洋名称（tahoma_60）",
        "控制等宽/档案/终端风格字体（原版与 TNO 尤为常见）",
    };

    config::CategoryStyle& style = config::Get().StyleFor(cat);
    const auto& families = fonts::GetFamilies();
    const uint32_t bit = 1u << static_cast<uint32_t>(cat);
    const bool just_switched = (g_prev_active_page != tab_idx);

    std::string cur_pill = "当前: " + style.family;
    DrawPageTitle(kTitles[tab_idx], kDescs[tab_idx], cur_pill.c_str());

    const float content_h = std::max(280.0f, ImGui::GetContentRegionAvail().y - 4.0f);
    const float total_w = ImGui::GetContentRegionAvail().x;
    const float gap = 14.0f;
    const float left_w = std::floor((total_w - gap) * 0.46f);
    const float right_w = total_w - gap - left_w;

    // Left column: Font Picker Card
    ImGui::BeginGroup();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImColor(kColCardBg).Value);
    ImGui::PushStyleColor(ImGuiCol_Border, ImColor(kColCardBorder).Value);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 12.0f));
    if (ImGui::BeginChild("##font_picker_card", ImVec2(left_w, content_h),
                          ImGuiChildFlags_Borders,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
        const std::string query = ToLowerUtf8(g_search_buf[tab_idx]);
        int match_count = 0;
        for (const auto& f : families) {
            if (query.empty() || ToLowerUtf8(f.search_label).find(query) != std::string::npos) {
                ++match_count;
            }
        }
        char badge_buf[48];
        std::snprintf(badge_buf, sizeof(badge_buf), "%d / %zu", match_count, families.size());
        DrawCardHeader("字体列表", badge_buf);

        // Search bar + clear button
        const float search_w = ImGui::GetContentRegionAvail().x;
        const bool has_query = (g_search_buf[tab_idx][0] != '\0');
        ImGui::SetNextItemWidth(has_query ? (search_w - 30.0f) : search_w);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(9.0f, 6.0f));
        ImGui::InputTextWithHint(("##search_" + std::to_string(tab_idx)).c_str(),
                                 "搜索中英文系统或自定义字体...",
                                 g_search_buf[tab_idx], sizeof(g_search_buf[tab_idx]));
        ImGui::PopStyleVar();
        if (has_query) {
            ImGui::SameLine(0.0f, 4.0f);
            if (ImGui::Button("×##clear_search", ImVec2(26.0f, 0.0f))) {
                g_search_buf[tab_idx][0] = '\0';
            }
        }

        ImGui::Dummy(ImVec2(0.0f, 2.0f));
        const float list_h = std::max(120.0f, ImGui::GetContentRegionAvail().y - 24.0f);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImColor(kColRecessedBg).Value);
        ImGui::PushStyleColor(ImGuiCol_Border, ImColor(kColRecessedBdr).Value);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 6.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f, 6.0f));
        if (ImGui::BeginChild(("##fontlist_" + std::to_string(tab_idx)).c_str(),
                              ImVec2(0.0f, list_h), ImGuiChildFlags_Borders)) {
            const std::string live_q = ToLowerUtf8(g_search_buf[tab_idx]);
            for (size_t i = 0; i < families.size(); ++i) {
                const auto& f = families[i];
                if (!live_q.empty() && ToLowerUtf8(f.search_label).find(live_q) == std::string::npos) {
                    continue;
                }
                const bool selected = (f.canonical_en == style.family);
                ImGui::PushID(static_cast<int>(i));
                const ImVec2 ipos = ImGui::GetCursorScreenPos();
                const float iw = ImGui::GetContentRegionAvail().x;
                const float ih = 26.0f;
                const bool clicked = ImGui::InvisibleButton("##fi", ImVec2(iw, ih));
                const bool hov = ImGui::IsItemHovered();
                ImGui::PopID();

                if (clicked && style.family != f.canonical_en) {
                    style.family = f.canonical_en;
                    out_immediate |= bit;
                }

                ImDrawList* dl = ImGui::GetWindowDrawList();
                if (selected) {
                    dl->AddRectFilled(ipos, ImVec2(ipos.x + iw, ipos.y + ih), kColBrassSoft, 5.0f);
                    dl->AddRectFilled(ImVec2(ipos.x, ipos.y + 4.0f),
                                      ImVec2(ipos.x + 3.0f, ipos.y + ih - 4.0f),
                                      kColBrassBright, 2.0f);
                } else if (hov) {
                    dl->AddRectFilled(ipos, ImVec2(ipos.x + iw, ipos.y + ih), kColHoverBg, 5.0f);
                }
                dl->AddText(ImVec2(ipos.x + 9.0f, std::floor(ipos.y + (ih - ImGui::GetTextLineHeight()) * 0.5f)),
                            selected ? kColBrassText : (hov ? kColTextPrimary : kColTextSecondary),
                            f.search_label.c_str());

                if (selected && (just_switched || ImGui::IsWindowAppearing())) {
                    ImGui::SetScrollHereY(0.5f);
                }
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(2);

        if (g_font_small) ImGui::PushFont(g_font_small);
        ImGui::TextColored(ImColor(kColTextMuted).Value,
                           "自定义字体目录: %zu 个文件", fonts::GetCustomFontFiles().size());
        if (g_font_small) ImGui::PopFont();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    ImGui::EndGroup();

    ImGui::SameLine(0.0f, gap);

    // Right column: Parameter Cards (scrollable for Map page extra options)
    ImGui::BeginGroup();
    if (ImGui::BeginChild("##right_params_scroll", ImVec2(right_w, content_h), ImGuiChildFlags_None)) {
        if (CardBegin("##style_card", "排版与样式", "实时生效")) {
            char buf[64];
            bool deact = false;

            std::snprintf(buf, sizeof(buf), "%d · %s", style.weight, WeightLabel(style.weight));
            int weight_step = style.weight;
            if (StyledSliderInt("weight", "字重 (Weight)", buf, &weight_step, 100, 900,
                                "笔画粗细。400=常规，500=中等(小字最耐看)，600~700=加粗。\n提醒：字重过高容易让 1.0x 小字糊成一团或变宽换行。",
                                &deact)) {
                int snapped = std::clamp(((weight_step + 50) / 100) * 100, 100, 900);
                if (snapped != style.weight) {
                    style.weight = snapped;
                    out_debounced |= bit;
                }
            }
            if (deact) out_immediate |= bit;

            std::snprintf(buf, sizeof(buf), "%.2fx", style.size_scale);
            if (StyledSliderFloat("scale", "字号倍率 (Size Scale)", buf, &style.size_scale, 0.50f, 2.00f,
                                  "相对原版的字号缩放倍率。正文/时间如果经常换行，请保持 0.92~1.00，不要拉大。",
                                  &deact)) {
                out_debounced |= bit;
            }
            if (deact) out_immediate |= bit;

            std::snprintf(buf, sizeof(buf), "%.2f px", style.outline);
            if (StyledSliderFloat("outline", "描边强度 (Outline)", buf, &style.outline, 0.00f, 3.00f,
                                  "文字外轮廓描边半径。暗底白字小正文建议 0.0~0.6（太粗容易发黑拥挤）；地图国名和浅色标题建议 1.0~1.8。",
                                  &deact)) {
                out_debounced |= bit;
            }
            if (deact) out_immediate |= bit;

            if (cat == config::FontCategory::Map) {
                std::snprintf(buf, sizeof(buf), "%.1f px", style.letter_spacing);
                if (StyledSliderFloat("ls_map", "字间距 (重进存档/疆界变化生效)", buf,
                                      &style.letter_spacing, -15.00f, 40.00f,
                                      "调整 3D 地图国名字之间的间隔（负值更紧凑，正值更舒展）。\n注意：地图国名网格是引擎预先烘焙的，拖动后会更新字距缓存，重进存档或领土变化重建国名时生效。",
                                      &deact)) {
                    out_debounced |= bit;
                }
                if (deact) out_immediate |= bit;
            } else {
                std::snprintf(buf, sizeof(buf), "%.1f px", style.letter_spacing);
                if (StyledSliderFloat("ls_ui", "字间距 (Letter Spacing)", buf,
                                      &style.letter_spacing, -3.00f, 6.00f,
                                      "调整 UI 字符之间的额外间隔（实时生效）。\n正文/日期如果挤或换行，可试 -1.0 px；标题想更大气可试 +0.5~+1.0 px。",
                                      &deact)) {
                    out_debounced |= bit;
                }
                if (deact) out_immediate |= bit;
            }

            std::snprintf(buf, sizeof(buf), "%+.2f px", style.y_offset);
            if (StyledSliderFloat("yoff", "垂直基线微调 (Y Offset)", buf, &style.y_offset, -5.00f, 5.00f,
                                  "上下微调文字基线位置。换了自定义字体觉得整体偏高或偏低时再调，平时保持 0。",
                                  &deact)) {
                out_debounced |= bit;
            }
            if (deact) out_immediate |= bit;
        }
        CardEnd();

        if (cat == config::FontCategory::Map) {
            ImGui::Dummy(ImVec2(0.0f, 10.0f));
            if (CardBegin("##map_extra_card", "地图渲染选项", "tahoma_60")) {
                auto& cfg = config::Get();
                static const char* kMapStyles[] = { "深色描亮边 (原版/KR)", "浅色描黑边 (TNO/深色图)" };
                static const char* kMapTips[] = {
                    "深炭色文字 + 柔和亮光晕。适合原版、KR 等明亮底图 Mod。",
                    "浅米白文字 + 清晰黑描边。适合 TNO 等暗色底图 Mod（实时生效）。",
                };
                if (g_font_small) ImGui::PushFont(g_font_small);
                ImGui::TextColored(ImColor(kColTextSecondary).Value, "地图字配色");
                if (g_font_small) ImGui::PopFont();
                if (SegmentedControl("map_style", &cfg.map_style, kMapStyles, 2, kMapTips)) {
                    out_immediate |= bit;
                }

                ImGui::Dummy(ImVec2(0.0f, 4.0f));
                char op_buf[32];
                bool deact = false;
                std::snprintf(op_buf, sizeof(op_buf), "%.0f%%", cfg.map_opacity * 100.0f);
                if (StyledSliderFloat("map_opacity", "地图字不透明度", op_buf, &cfg.map_opacity, 0.40f, 1.00f,
                                      "调整地图国名整体透明度（实时生效）。嫌国名太抢眼盖住地形/师图标时调低。",
                                      &deact)) {
                    out_debounced |= bit;
                }
                if (deact) out_immediate |= bit;

                ImGui::Dummy(ImVec2(0.0f, 4.0f));
                if (ToggleRow("map_aniso", "16x 各向异性 + Mipmap", "拉近如矢量、拉远不闪烁（实时）",
                              &cfg.map_mipmaps_aniso,
                              "开启后地图字拉近如矢量、拉远不闪烁，推荐常开（几乎零性能开销）。", true)) {
                    out_immediate |= font_engine::kDirtySampler;
                }
                if (ToggleRow("map_hires", "2x 高清光栅化", "保存后重进存档生效",
                              &cfg.map_hires,
                              "将 tahoma_60 按 2 倍分辨率光栅化到多页 4096x4096 贴图（最多 4 页按需扩展，不再缺字）。\n推荐常开；只有显存极度吃紧时才关闭。", false)) {
                    ShowToast("地图 2x 高清设置已更改，请保存配置并重进存档生效");
                }
            }
            CardEnd();
        }
    }
    ImGui::EndChild();
    ImGui::EndGroup();
}

void DrawRenderPage(uint32_t& out_immediate, uint32_t& out_debounced) {
    auto& cfg = config::Get();
    DrawPageTitle("画质与排版", "全局渲染管线、防糊策略、ClearType 与 UI 贴图锐化", "实时生效");

    // Card 1: Quick Presets
    if (CardBegin("##preset_card", "快捷预设", "一键切换风格")) {
        const float gap = 10.0f;
        const float card_w = (ImGui::GetContentRegionAvail().x - gap * 2.0f) / 3.0f;
        if (PresetCard("preset_kr", "原版 / KR", "雅黑正文 + 粗黑标题\n深色描亮边地图字",
                       kColBrass, card_w, "适合原版与 Kaiserreich：雅黑正文 + 粗黑标题 + 深色描亮边地图字。")) {
            config::ApplyPreset(config::FontPreset::VanillaKr);
            out_immediate |= font_engine::kDirtyAll;
            ShowToast("已应用 原版/KR 预设");
        }
        ImGui::SameLine(0.0f, gap);
        if (PresetCard("preset_tno", "TNO 终端", "终端风微描边正文\n浅色描黑边地图字",
                       IM_COL32(76, 195, 168, 255), card_w,
                       "适合 TNO 等暗色 UI/暗色地图 Mod：浅色描黑边地图字 + 终端风微描边正文。")) {
            config::ApplyPreset(config::FontPreset::TnoTerminal);
            out_immediate |= font_engine::kDirtyAll;
            ShowToast("已应用 TNO 预设（浅色地图字+终端描边）");
        }
        ImGui::SameLine(0.0f, gap);
        if (PresetCard("preset_serif", "经典宋体", "宋体标题 + 仿宋地图\n楷体打字机古典风格",
                       IM_COL32(198, 134, 108, 255), card_w,
                       "古典衬线风格：宋体标题 + 仿宋地图国名 + 楷体打字机。")) {
            config::ApplyPreset(config::FontPreset::ClassicSerif);
            out_immediate |= font_engine::kDirtyAll;
            ShowToast("已应用 经典宋体 预设");
        }
    }
    CardEnd();

    ImGui::Dummy(ImVec2(0.0f, 10.0f));

    // Card 2: Text Crispness & Layout
    if (CardBegin("##text_render_card", "字体清晰度与排版", "DirectWrite + DX11")) {
        static const char* kHidpiLabels[] = { "关闭 (1x原版)", "原生 1:1 物理像素 (推荐)", "2x 超采样柔和" };
        static const char* kHidpiTips[] = {
            "使用 1x 图集并交给游戏拉伸。仅用于对比效果或显存极度吃紧时。",
            "根治 HOI4 UI 缩放发糊：按屏幕真实物理像素（如 1.2x/1.3x）直接光栅化并逐字对齐物理像素网格，同时恢复 1:1 点采样与真 RGB ClearType。",
            "按 2x 灰度超采样 + 4-Tap RGSS 降采样渲染，笔画更圆润柔和（适合 OLED 或不喜欢 ClearType 的用户）。",
        };
        if (g_font_small) ImGui::PushFont(g_font_small);
        ImGui::TextColored(ImColor(kColTextSecondary).Value, "UI 缩放防糊模式");
        if (g_font_small) ImGui::PopFont();
        int prev_hidpi = cfg.ui_hidpi_mode;
        if (SegmentedControl("hidpi_mode", &cfg.ui_hidpi_mode, kHidpiLabels, 3, kHidpiTips)) {
            if (cfg.ui_hidpi_mode != prev_hidpi) {
                out_immediate |= (font_engine::kDirtyBody | font_engine::kDirtyHeading | font_engine::kDirtyTypewriter);
            }
        }

        static const char* kCtLabels[] = { "关闭 (灰度)", "RGB (IPS/VA推荐)", "BGR" };
        static const char* kCtTips[] = {
            "传统灰度抗锯齿。适合 OLED / 非标准子像素排列屏，或看到明显彩边时使用。",
            "DX11 双源混合真 RGB 次像素渲染，水平锐度提升 3 倍。适合常规 2K IPS/VA 显示器。",
            "BGR 子像素顺序。只有确认显示器是 BGR 面板、或 RGB 模式下红蓝彩边反向时才选择。",
        };
        if (g_font_small) ImGui::PushFont(g_font_small);
        ImGui::TextColored(ImColor(kColTextSecondary).Value, "次像素 ClearType");
        if (g_font_small) ImGui::PopFont();
        int prev_ct = cfg.cleartype_mode;
        if (SegmentedControl("ct_mode", &cfg.cleartype_mode, kCtLabels, 3, kCtTips)) {
            if (cfg.cleartype_mode != prev_ct) {
                const bool prev_on = (prev_ct != 0);
                const bool next_on = (cfg.cleartype_mode != 0);
                if (prev_on != next_on) {
                    out_immediate |= (font_engine::kDirtyBody | font_engine::kDirtyHeading | font_engine::kDirtyTypewriter);
                } else {
                    out_immediate |= font_engine::kDirtySampler;
                }
            }
        }

        constexpr uint32_t kAllCats = font_engine::kDirtyBody | font_engine::kDirtyHeading |
                                      font_engine::kDirtyMap | font_engine::kDirtyTypewriter;
        char gbuf[32];
        bool deact = false;
        std::snprintf(gbuf, sizeof(gbuf), "%.2f", cfg.gamma);
        if (StyledSliderFloat("gamma", "笔画锐度 (Gamma)", gbuf, &cfg.gamma, 0.50f, 1.30f,
                              "调整抗锯齿笔画的浓淡曲线。越小越粗越实（推荐 0.72~0.85），越大越细越淡。",
                              &deact)) {
            out_debounced |= kAllCats;
        }
        if (deact) out_immediate |= kAllCats;

        ImGui::Dummy(ImVec2(0.0f, 4.0f));
        const float col_gap = 24.0f;
        const float col_w = (ImGui::GetContentRegionAvail().x - col_gap) * 0.5f;

        ImGui::BeginChild("##toggles_l", ImVec2(col_w, 0.0f), ImGuiChildFlags_AutoResizeY,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        if (ToggleRow("pixel_snap", "像素级锐化对齐", "DirectWrite 网格 Hinting", &cfg.pixel_snap,
                      "启用 DirectWrite 网格对齐（Hinting），让 14~20px 小字横竖笔画更清晰锐利。\n2K 1.0x 推荐开启；觉得笔画太硬时可关闭。")) {
            out_immediate |= (font_engine::kDirtyBody | font_engine::kDirtyHeading | font_engine::kDirtyTypewriter);
        }
        if (ToggleRow("fit_adv", "防换行紧凑排版", "收紧字距贴合原版宽度", &cfg.fit_orig_advance,
                      "按原版字体的字符与空格宽度收紧现代矢量字字距（最多收紧2px），解决 1.0x 下正文/日期/数值容易换行的问题。\n建议常开。")) {
            out_immediate |= (font_engine::kDirtyBody | font_engine::kDirtyHeading | font_engine::kDirtyTypewriter);
        }
        if (ToggleRow("skip_icons", "跳过图标与隐藏字", "保护 KR/TNO 等 Mod 图标", &cfg.skip_icon_fonts,
                      "跳过 Mod 专用图标字体和隐藏占位字体（如 KR 的 kr_texture_font、箭头、时钟）。强烈建议常开，防止图标变乱码。")) {
            out_immediate |= font_engine::kDirtyGlobal;
        }
        ImGui::EndChild();

        ImGui::SameLine(0.0f, col_gap);

        ImGui::BeginChild("##toggles_r", ImVec2(col_w, 0.0f), ImGuiChildFlags_AutoResizeY,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        if (ToggleRow("ui_pt", "UI 点采样 + 整数对齐", "1:1 原生像素无半像素发虚", &cfg.ui_point_sample,
                      "仅在 1:1 原生分辨率（UI缩放=1.0x）时把文字对齐到整数像素并用点采样，消除半像素发虚。\n开 1.1x/1.2x 缩放时会自动回退线性过滤。")) {
            out_immediate |= font_engine::kDirtySampler;
        }
        if (ToggleRow("topbar_nw", "放宽顶部栏宽度", "单行数值防折行（推荐）", &cfg.topbar_no_wrap,
                      "放宽顶部资源/经验/日期等单行数值框的换行宽度限制（保持原左/中/右对齐，宁可轻微贴近边框也不折行）。\n建议常开，可实时开关对比效果。")) {
            out_immediate |= font_engine::kDirtySampler;
        }
        ImGui::EndChild();
    }
    CardEnd();

    ImGui::Dummy(ImVec2(0.0f, 10.0f));

    // Card 3: UI Sprite Upscaler
    if (CardBegin("##upscale_card", "UI 贴图锐化", "图标 / 肖像 / 国旗 / 边框")) {
        bool upscale_changed = false;
        upscale_changed |= ToggleRow("sprite_upscale", "启用 UI 贴图锐化",
                                     "Catmull-Rom Bicubic + AMD CAS（不碰地图与矢量字）",
                                     &cfg.ui_sprite_upscale,
                                     "使用 Bicubic 双三次重采样 + AMD CAS 对比度自适应锐化替代 HOI4 劣质缩放，让面板边框、国策/民族精神图标、将领肖像、国旗明显更清晰（通吃所有 Mod）。");

        ImGui::BeginDisabled(!cfg.ui_sprite_upscale);
        upscale_changed |= ToggleRow("sprite_bicubic", "双三次重采样 (Bicubic)",
                                     "消除国旗与按钮的锯齿和模糊",
                                     &cfg.ui_sprite_bicubic,
                                     "用 5-Tap Catmull-Rom 双三次重采样替代模糊双线性与锯齿点采样（同时消除国旗和按钮的锯齿）。建议开启。", false);

        char sbuf[32];
        std::snprintf(sbuf, sizeof(sbuf), "%.2f", cfg.ui_sprite_sharpness);
        upscale_changed |= StyledSliderFloat("sprite_sharp", "AMD CAS 锐化强度", sbuf,
                                             &cfg.ui_sprite_sharpness, 0.00f, 1.00f,
                                             "AMD CAS 对比度自适应锐化强度。推荐 0.45~0.65，越高越锐利，调过头可能略显生硬。",
                                             nullptr);
        ImGui::EndDisabled();

        if (upscale_changed) {
            ui_upscaler::OnConfigChanged();
        }
    }
    CardEnd();

    ImGui::Dummy(ImVec2(0.0f, 10.0f));

    // Card 4: Overlay Hotkey
    if (CardBegin("##hotkey_card", "面板快捷键", "切换显示 / 隐藏")) {
        static const int kHotkeys[] = { VK_F8, VK_F9, VK_F10, VK_F11, VK_INSERT, VK_HOME };
        static const char* kHotkeyNames[] = { "F8", "F9", "F10", "F11", "Insert", "Home" };
        int hk_idx = 1;
        for (int i = 0; i < 6; ++i) {
            if (cfg.overlay_hotkey == kHotkeys[i]) { hk_idx = i; break; }
        }
        if (SegmentedControl("hotkey_seg", &hk_idx, kHotkeyNames, 6, nullptr, 30.0f)) {
            cfg.overlay_hotkey = kHotkeys[hk_idx];
            ShowToast(std::string("面板热键已设为 ") + kHotkeyNames[hk_idx]);
        }
    }
    CardEnd();
}

void DrawDiagKV(const char* key, const char* val, ImU32 val_col = kColTextPrimary) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    if (g_font_small) ImGui::PushFont(g_font_small);
    ImGui::TextColored(ImColor(kColTextMuted).Value, "%s", key);
    if (g_font_small) ImGui::PopFont();
    ImGui::TableSetColumnIndex(1);
    if (g_font_small) ImGui::PushFont(g_font_small);
    ImGui::TextColored(ImColor(val_col).Value, "%s", val);
    if (g_font_small) ImGui::PopFont();
}

void DrawDiagnosticsPage() {
    const auto eng = font_engine::GetDiagnostics();
    const auto ups = ui_upscaler::GetDiagnostics();

    DrawPageTitle("诊断与状态", "实时渲染管线计数器、动态图集占用与 Hook 定位",
                  eng.hooks_active ? "引擎运行中" : "未激活");

    // Top 4 KPI StatCards
    const float gap = 10.0f;
    const float stat_w = (ImGui::GetContentRegionAvail().x - gap * 3.0f) / 4.0f;
    char vbuf[64];
    char sbuf[96];

    std::snprintf(vbuf, sizeof(vbuf), "%ux%u", g_width, g_height);
    std::snprintf(sbuf, sizeof(sbuf), "缩放 %.2fx (VP %dx%d)", eng.detected_ui_scale, eng.detected_vp_w, eng.detected_vp_h);
    StatCard("分辨率与缩放", vbuf, sbuf, kColBrass, stat_w);

    ImGui::SameLine(0.0f, gap);
    const char* mode_short = (eng.ui_render_mode == 1) ? "1:1 原生" : ((eng.ui_render_mode == 2) ? "2x RGSS" : "标准 1x");
    std::snprintf(sbuf, sizeof(sbuf), "对齐字形 %llu", static_cast<unsigned long long>(eng.ui_native_dpi_quads));
    StatCard("UI 渲染管线", mode_short, sbuf, eng.ui_render_mode == 1 ? kColEmeraldText : kColAmber, stat_w);

    ImGui::SameLine(0.0f, gap);
    std::snprintf(vbuf, sizeof(vbuf), "%zu", eng.fonts.size());
    std::snprintf(sbuf, sizeof(sbuf), "槽位 %u · 图标 %zu", eng.char_pool_allocated, eng.preserved_icon_glyphs);
    StatCard("已捕获字体", vbuf, sbuf, IM_COL32(108, 174, 240, 255), stat_w);

    ImGui::SameLine(0.0f, gap);
    std::snprintf(vbuf, sizeof(vbuf), "%llu", static_cast<unsigned long long>(eng.ui_topbar_relaxed_draws));
    std::snprintf(sbuf, sizeof(sbuf), "SetText %llu · 裁剪 %llu",
                  static_cast<unsigned long long>(eng.ui_topbar_relaxed_settexts),
                  static_cast<unsigned long long>(eng.ui_topbar_scissor_expands));
    StatCard("顶部栏防换行", vbuf, sbuf, kColEmeraldText, stat_w);

    ImGui::Dummy(ImVec2(0.0f, 10.0f));

    // Pipeline & Hooks Details Card
    if (CardBegin("##diag_pipe", "管线与 Hook 详情", eng.status_note.c_str())) {
        if (ImGui::BeginTable("##diag_kv", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("项目", ImGuiTableColumnFlags_WidthFixed, 175.0f);
            ImGui::TableSetupColumn("状态 / 数值", ImGuiTableColumnFlags_WidthStretch);

            char line[256];
            std::snprintf(line, sizeof(line), "FontVP %dx%d  |  RS视口 %dx%d  |  矩阵 %.2fx  |  生效倍率 %.2fx",
                          eng.detected_vp_w, eng.detected_vp_h, eng.rs_vp_w, eng.rs_vp_h,
                          eng.detected_mat_scale, eng.active_ui_scale);
            DrawDiagKV("视口与缩放", line);

            std::snprintf(line, sizeof(line), "%s  |  双源绘制 %llu  |  灰度回退 %llu",
                          eng.cleartype_shaders_ready ? "就绪" : "未就绪",
                          static_cast<unsigned long long>(eng.ui_cleartype_draws),
                          static_cast<unsigned long long>(eng.ui_cleartype_fallback_draws));
            DrawDiagKV("RGB ClearType", line, eng.cleartype_shaders_ready ? kColEmeraldText : kColAmber);

            std::snprintf(line, sizeof(line), "高清创建/复用 %llu  |  1:1 对齐贴回 %llu  |  vfunc09 调用 %llu",
                          static_cast<unsigned long long>(eng.ui_tooltip_rt_upscaled),
                          static_cast<unsigned long long>(eng.ui_tooltip_rt_blits),
                          static_cast<unsigned long long>(eng.ui_vfunc09_calls));
            DrawDiagKV("悬停提示 RT", line);

            std::snprintf(line, sizeof(line), "%s (lh %d -> %d)  |  16x 各向异性绑定 %llu",
                          eng.map_hires_active ? "已激活" : "未激活",
                          eng.map_orig_lh, eng.map_eff_lh,
                          static_cast<unsigned long long>(eng.map_aniso_binds));
            DrawDiagKV("地图 2x 高清", line, eng.map_hires_active ? kColEmeraldText : kColTextSecondary);

            std::snprintf(line, sizeof(line), "%s  |  已识别 %u (按钮:%u 遮罩:%u 国旗:%u)  |  绘制 %llu",
                          ups.shaders_ready ? "就绪" : "未就绪",
                          ups.classified_shaders, ups.classified_buttons, ups.classified_masked,
                          ups.classified_flags, static_cast<unsigned long long>(ups.upscaled_draws));
            DrawDiagKV("UI 贴图锐化", line, ups.shaders_ready ? kColEmeraldText : kColAmber);

            std::snprintf(line, sizeof(line), "GetChar=0x%llX  GetTex=0x%llX  Draw2D=0x%llX  TextSize=0x%llX",
                          static_cast<unsigned long long>(eng.get_char_rva),
                          static_cast<unsigned long long>(eng.get_tex_rva),
                          static_cast<unsigned long long>(eng.draw_2d_rva),
                          static_cast<unsigned long long>(eng.get_text_size_rva));
            DrawDiagKV("核心 Hooks", line, kColTextSecondary);

            std::snprintf(line, sizeof(line), "UpdateVB=0x%llX  CreateVB=0x%llX  CreateRT=0x%llX  TextSprite=0x%llX",
                          static_cast<unsigned long long>(eng.update_vb_dx11_rva),
                          static_cast<unsigned long long>(eng.create_vb_dx11_rva),
                          static_cast<unsigned long long>(eng.create_rt_dx11_rva),
                          static_cast<unsigned long long>(eng.text_sprite_render_rva));
            DrawDiagKV("高清 Hooks", line, kColTextSecondary);

            std::snprintf(line, sizeof(line), "TruncWrap=0x%llX  SetText=0x%llX  SetTex=0x%llX  GfxDraw=0x%llX",
                          static_cast<unsigned long long>(eng.truncate_wrap_rva),
                          static_cast<unsigned long long>(eng.instant_set_text_rva),
                          static_cast<unsigned long long>(eng.set_tex_dx11_rva),
                          static_cast<unsigned long long>(eng.gfx_draw_dx11_rva));
            DrawDiagKV("排版与 DX11", line, kColTextSecondary);

            ImGui::EndTable();
        }
    }
    CardEnd();

    ImGui::Dummy(ImVec2(0.0f, 10.0f));

    // Atlas Usage Card
    if (CardBegin("##diag_atlas", "动态图集状态")) {
        if (ImGui::BeginTable("##atlas_table", 5,
                              ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("分类", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("分辨率", ImGuiTableColumnFlags_WidthStretch, 1.2f);
            ImGui::TableSetupColumn("字形数", ImGuiTableColumnFlags_WidthStretch, 0.7f);
            ImGui::TableSetupColumn("高度占用", ImGuiTableColumnFlags_WidthStretch, 1.6f);
            ImGui::TableSetupColumn("GPU", ImGuiTableColumnFlags_WidthStretch, 0.8f);
            ImGui::TableHeadersRow();

            for (const auto& a : eng.atlases) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                if (a.page_num > 0) {
                    ImGui::Text("%s #%d", config::CategoryToSection(a.category), a.page_num + 1);
                } else {
                    ImGui::TextUnformatted(config::CategoryToSection(a.category));
                }
                ImGui::TableSetColumnIndex(1);
                if (a.stats.mipmapped) {
                    ImGui::Text("%dx%d Mip", a.stats.width, a.stats.height);
                } else {
                    ImGui::Text("%dx%d", a.stats.width, a.stats.height);
                }
                ImGui::TableSetColumnIndex(2);
                ImGui::Text("%zu", a.stats.glyph_count);
                ImGui::TableSetColumnIndex(3);
                const float ratio = a.stats.height > 0
                    ? std::clamp(static_cast<float>(a.stats.used_rows) / static_cast<float>(a.stats.height), 0.0f, 1.0f)
                    : 0.0f;
                char pct_buf[24];
                std::snprintf(pct_buf, sizeof(pct_buf), "%.1f%%", ratio * 100.0f);
                ImGui::PushStyleColor(ImGuiCol_PlotHistogram,
                                      ImColor(ratio > 0.85f ? kColAmber : kColBrass).Value);
                ImGui::PushStyleColor(ImGuiCol_FrameBg, ImColor(kColRecessedBg).Value);
                ImGui::ProgressBar(ratio, ImVec2(-1.0f, 15.0f), pct_buf);
                ImGui::PopStyleColor(2);

                ImGui::TableSetColumnIndex(4);
                if (a.stats.gpu_ready) {
                    ImGui::TextColored(ImColor(kColEmeraldText).Value, "已创建");
                } else {
                    ImGui::TextColored(ImColor(kColTextMuted).Value, "按需");
                }
            }
            ImGui::EndTable();
        }
    }
    CardEnd();

    ImGui::Dummy(ImVec2(0.0f, 10.0f));

    // Tracked Fonts Card
    char font_badge[32];
    std::snprintf(font_badge, sizeof(font_badge), "%zu 个", eng.fonts.size());
    if (CardBegin("##diag_fonts", "已捕获的 CBitmapFont", font_badge)) {
        if (ImGui::BeginChild("##fonts_diag_scroll", ImVec2(0.0f, 155.0f), ImGuiChildFlags_None)) {
            if (ImGui::BeginTable("##tracked_fonts_table", 5,
                                  ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable)) {
                ImGui::TableSetupColumn("字体名");
                ImGui::TableSetupColumn("分类", ImGuiTableColumnFlags_WidthFixed, 86.0f);
                ImGui::TableSetupColumn("LH / Base", ImGuiTableColumnFlags_WidthFixed, 82.0f);
                ImGui::TableSetupColumn("深色墨", ImGuiTableColumnFlags_WidthFixed, 56.0f);
                ImGui::TableSetupColumn("状态", ImGuiTableColumnFlags_WidthFixed, 56.0f);
                ImGui::TableHeadersRow();

                for (const auto& f : eng.fonts) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(f.name.empty() ? "<unnamed>" : f.name.c_str());
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextUnformatted(config::CategoryToSection(f.category));
                    ImGui::TableSetColumnIndex(2);
                    ImGui::Text("%d / %d", f.line_height, f.base);
                    ImGui::TableSetColumnIndex(3);
                    ImGui::TextUnformatted(f.dark_ink ? "是" : "否");
                    ImGui::TableSetColumnIndex(4);
                    if (f.active_vector) {
                        ImGui::TextColored(ImColor(kColEmeraldText).Value, "矢量");
                    } else {
                        ImGui::TextColored(ImColor(kColTextMuted).Value, "原版");
                    }
                }
                ImGui::EndTable();
            }
        }
        ImGui::EndChild();
    }
    CardEnd();

    ImGui::Dummy(ImVec2(0.0f, 10.0f));

    // RTTI Card
    if (CardBegin("##diag_rtti", "RTTI 虚表定位")) {
        if (ImGui::BeginTable("##rtti_table", 4,
                              ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable)) {
            ImGui::TableSetupColumn("RTTI 类名");
            ImGui::TableSetupColumn("状态", ImGuiTableColumnFlags_WidthFixed, 72.0f);
            ImGui::TableSetupColumn("VTable RVA", ImGuiTableColumnFlags_WidthFixed, 108.0f);
            ImGui::TableSetupColumn("槽位数", ImGuiTableColumnFlags_WidthFixed, 68.0f);
            ImGui::TableHeadersRow();

            std::lock_guard<std::mutex> lock(g_rtti_mutex);
            for (const auto& s : g_rtti_statuses) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(s.class_name.c_str());
                ImGui::TableSetColumnIndex(1);
                if (s.info.has_value()) {
                    ImGui::TextColored(ImColor(kColEmeraldText).Value, "已定位");
                } else {
                    ImGui::TextColored(ImColor(kColCoral).Value, "未找到");
                }
                ImGui::TableSetColumnIndex(2);
                if (s.info.has_value()) {
                    ImGui::Text("0x%llX", static_cast<unsigned long long>(s.info->vtable_rva));
                } else {
                    ImGui::TextUnformatted("-");
                }
                ImGui::TableSetColumnIndex(3);
                if (s.info.has_value()) {
                    ImGui::Text("%zu", s.info->slots.size());
                } else {
                    ImGui::TextUnformatted("-");
                }
            }
            ImGui::EndTable();
        }
    }
    CardEnd();

    const auto& custom = fonts::GetCustomFontFiles();
    if (!custom.empty()) {
        ImGui::Dummy(ImVec2(0.0f, 10.0f));
        if (CardBegin("##diag_custom", "已检测到的自定义字体文件")) {
            for (const auto& file : custom) {
                ImGui::BulletText("%s", file.c_str());
            }
        }
        CardEnd();
    }
}

// ============================================================================
// Main Frameless Shell Window
// ============================================================================

void DrawOverlayWindow() {
    bool open = g_visible.load();
    if (!open) return;

    const float screen_w = (g_width > 0) ? static_cast<float>(g_width) : 1280.0f;
    const float screen_h = (g_height > 0) ? static_cast<float>(g_height) : 720.0f;
    const float init_w = std::clamp(screen_w - 80.0f, 760.0f, 920.0f);
    const float init_h = std::clamp(screen_h - 80.0f, 520.0f, 650.0f);

    ImGui::SetNextWindowSize(ImVec2(init_w, init_h), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2((screen_w - init_w) * 0.5f, (screen_h - init_h) * 0.5f),
                            ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(760.0f, 520.0f), ImVec2(1400.0f, 1000.0f));

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImColor(kColWindowBg).Value);
    ImGui::PushStyleColor(ImGuiCol_Border, ImColor(kColCardBorder).Value);

    constexpr ImGuiWindowFlags kWinFlags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

    if (!ImGui::Begin("##hvf_main_window", &open, kWinFlags)) {
        ImGui::End();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(3);
        g_visible.store(open);
        return;
    }

    auto& cfg = config::Get();
    const auto eng = font_engine::GetDiagnostics();
    uint32_t immediate = 0;
    uint32_t debounced = 0;

    const ImVec2 win_pos = ImGui::GetWindowPos();
    const ImVec2 win_size = ImGui::GetWindowSize();
    ImDrawList* win_dl = ImGui::GetWindowDrawList();

    constexpr float kHeaderH = 54.0f;
    constexpr float kFooterH = 52.0f;
    constexpr float kSidebarW = 178.0f;
    const float body_h = std::max(100.0f, win_size.y - kHeaderH - kFooterH);

    // ------------------------------------------------------------------------
    // Header Bar (drawn directly on main window so dragging moves the window)
    // ------------------------------------------------------------------------
    win_dl->AddRectFilled(win_pos, ImVec2(win_pos.x + win_size.x, win_pos.y + kHeaderH),
                          kColHeaderBg, 10.0f, ImDrawFlags_RoundCornersTop);
    // Subtle 2px horizontal brass gradient accent line at very top
    const float mid_x = win_pos.x + win_size.x * 0.5f;
    win_dl->AddRectFilledMultiColor(
        win_pos, ImVec2(mid_x, win_pos.y + 2.5f),
        kColBrassDeep, kColBrassBright, kColBrassBright, kColBrassDeep);
    win_dl->AddRectFilledMultiColor(
        ImVec2(mid_x, win_pos.y), ImVec2(win_pos.x + win_size.x, win_pos.y + 2.5f),
        kColBrassBright, IM_COL32(140, 103, 40, 255), IM_COL32(140, 103, 40, 255), kColBrassBright);
    win_dl->AddLine(ImVec2(win_pos.x, win_pos.y + kHeaderH),
                    ImVec2(win_pos.x + win_size.x, win_pos.y + kHeaderH),
                    kColDivider, 1.0f);

    // Left emblem + title + version + scale badge
    const ImVec2 emb_min(win_pos.x + 16.0f, win_pos.y + 14.0f);
    const ImVec2 emb_max(emb_min.x + 28.0f, emb_min.y + 28.0f);
    win_dl->AddRectFilled(emb_min, emb_max, kColBrassSoft, 7.0f);
    win_dl->AddRect(emb_min, emb_max, kColBrassSoftBdr, 7.0f, 0, 1.0f);
    ImFont* bf = g_font_bold ? g_font_bold : ImGui::GetFont();
    const ImVec2 gsz = bf->CalcTextSizeA(bf->FontSize, FLT_MAX, 0.0f, "字");
    win_dl->AddText(bf, bf->FontSize,
                    ImVec2(std::floor(emb_min.x + (28.0f - gsz.x) * 0.5f),
                           std::floor(emb_min.y + (28.0f - gsz.y) * 0.5f - 1.0f)),
                    kColBrassBright, "字");

    const ImVec2 title_pos(emb_max.x + 10.0f, win_pos.y + 17.0f);
    win_dl->AddText(bf, bf->FontSize, title_pos, kColTextPrimary, "HOI4 矢量字体");
    const float title_end = title_pos.x + bf->CalcTextSizeA(bf->FontSize, FLT_MAX, 0.0f, "HOI4 矢量字体").x;

    ImFont* sf = g_font_small ? g_font_small : ImGui::GetFont();
    const char* ver_str = "v1.0.0";
    const ImVec2 vsz = sf->CalcTextSizeA(sf->FontSize, FLT_MAX, 0.0f, ver_str);
    const ImVec2 vp_min(title_end + 10.0f, win_pos.y + 19.0f);
    const ImVec2 vp_max(vp_min.x + vsz.x + 12.0f, vp_min.y + 18.0f);
    win_dl->AddRectFilled(vp_min, vp_max, kColBrassSoft, 4.0f);
    win_dl->AddRect(vp_min, vp_max, kColBrassSoftBdr, 4.0f, 0, 1.0f);
    win_dl->AddText(sf, sf->FontSize,
                    ImVec2(std::floor(vp_min.x + 6.0f), std::floor(vp_min.y + (18.0f - vsz.y) * 0.5f)),
                    kColBrassBright, ver_str);

    char res_badge[64];
    std::snprintf(res_badge, sizeof(res_badge), "%ux%u · %.2fx", g_width, g_height, eng.detected_ui_scale);
    win_dl->AddText(sf, sf->FontSize, ImVec2(vp_max.x + 12.0f, win_pos.y + 20.0f), kColTextMuted, res_badge);

    // Right controls: master switch + hotkey pill + close button
    const float close_sz = 28.0f;
    const float close_x = win_pos.x + win_size.x - close_sz - 14.0f;
    const float close_y = win_pos.y + (kHeaderH - close_sz) * 0.5f;
    ImGui::SetCursorScreenPos(ImVec2(close_x, close_y));
    const bool close_clicked = ImGui::InvisibleButton("##close_btn", ImVec2(close_sz, close_sz));
    const bool close_hov = ImGui::IsItemHovered();
    if (close_clicked) open = false;
    win_dl->AddRectFilled(ImVec2(close_x, close_y), ImVec2(close_x + close_sz, close_y + close_sz),
                          close_hov ? kColCoral : IM_COL32(255, 255, 255, 10), 7.0f);
    const float xpad = 9.0f;
    const ImU32 xcol = close_hov ? IM_COL32(255, 255, 255, 255) : kColTextSecondary;
    win_dl->AddLine(ImVec2(close_x + xpad, close_y + xpad),
                    ImVec2(close_x + close_sz - xpad, close_y + close_sz - xpad), xcol, 1.6f);
    win_dl->AddLine(ImVec2(close_x + close_sz - xpad, close_y + xpad),
                    ImVec2(close_x + xpad, close_y + close_sz - xpad), xcol, 1.6f);

    const std::string hk_name = config::VkCodeToName(cfg.overlay_hotkey);
    const ImVec2 hksz = sf->CalcTextSizeA(sf->FontSize, FLT_MAX, 0.0f, hk_name.c_str());
    const float hk_w = std::max(28.0f, hksz.x + 14.0f);
    const ImVec2 hk_min(close_x - hk_w - 10.0f, win_pos.y + 17.0f);
    const ImVec2 hk_max(hk_min.x + hk_w, hk_min.y + 20.0f);
    win_dl->AddRectFilled(hk_min, hk_max, kColRecessedBg, 4.0f);
    win_dl->AddRect(hk_min, hk_max, kColCardBorder, 4.0f, 0, 1.0f);
    win_dl->AddText(sf, sf->FontSize,
                    ImVec2(std::floor(hk_min.x + (hk_w - hksz.x) * 0.5f),
                           std::floor(hk_min.y + (20.0f - hksz.y) * 0.5f)),
                    kColTextMuted, hk_name.c_str());

    const float sw_x = hk_min.x - 38.0f - 14.0f;
    const float sw_y = win_pos.y + (kHeaderH - 20.0f) * 0.5f;
    ImGui::SetCursorScreenPos(ImVec2(sw_x, sw_y));
    if (ToggleSwitch("##master_enabled", &cfg.enabled, true)) {
        immediate |= font_engine::kDirtyGlobal;
    }
    HelpTooltip("总开关。关闭后立即恢复 HOI4 原版位图字体，方便对比效果或排查 Mod 兼容问题。");

    const char* master_lbl = cfg.enabled ? "矢量字体已启用" : "已切回原版";
    const ImVec2 msz = sf->CalcTextSizeA(sf->FontSize, FLT_MAX, 0.0f, master_lbl);
    win_dl->AddText(sf, sf->FontSize,
                    ImVec2(sw_x - msz.x - 8.0f, std::floor(win_pos.y + (kHeaderH - msz.y) * 0.5f)),
                    cfg.enabled ? kColEmeraldText : kColTextMuted, master_lbl);

    // ------------------------------------------------------------------------
    // Middle Split: Left Sidebar + Right Scrollable Content
    // ------------------------------------------------------------------------
    ImGui::SetCursorScreenPos(ImVec2(win_pos.x, win_pos.y + kHeaderH));

    // Sidebar
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImColor(kColSidebarBg).Value);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 14.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 4.0f));
    if (ImGui::BeginChild("##hvf_sidebar", ImVec2(kSidebarW, body_h),
                          ImGuiChildFlags_AlwaysUseWindowPadding,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
        if (g_font_small) ImGui::PushFont(g_font_small);
        ImGui::TextColored(ImColor(kColTextMuted).Value, "  字体分类");
        if (g_font_small) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0.0f, 2.0f));

        if (NavItem("nav_body", "正文", "Body", g_active_page == 0)) g_active_page = 0;
        if (NavItem("nav_head", "标题", "Heading", g_active_page == 1)) g_active_page = 1;
        if (NavItem("nav_map",  "地图大字", "Map", g_active_page == 2)) g_active_page = 2;
        if (NavItem("nav_mono", "打字机", "Mono", g_active_page == 3)) g_active_page = 3;

        ImGui::Dummy(ImVec2(0.0f, 10.0f));
        if (g_font_small) ImGui::PushFont(g_font_small);
        ImGui::TextColored(ImColor(kColTextMuted).Value, "  渲染与系统");
        if (g_font_small) ImGui::PopFont();
        ImGui::Dummy(ImVec2(0.0f, 2.0f));

        if (NavItem("nav_render", "画质与排版", "Render", g_active_page == 4)) g_active_page = 4;
        if (NavItem("nav_diag",   "诊断与状态", "Diag",   g_active_page == 5)) g_active_page = 5;

        // Bottom pinned font folder actions
        const float bottom_block_h = 74.0f;
        const float remain_y = ImGui::GetContentRegionAvail().y;
        if (remain_y > bottom_block_h) {
            ImGui::Dummy(ImVec2(0.0f, remain_y - bottom_block_h));
        }
        ImDrawList* sdl = ImGui::GetWindowDrawList();
        const ImVec2 sp = ImGui::GetCursorScreenPos();
        sdl->AddLine(sp, ImVec2(sp.x + ImGui::GetContentRegionAvail().x, sp.y), kColDivider, 1.0f);
        ImGui::Dummy(ImVec2(0.0f, 8.0f));

        ImGui::PushStyleColor(ImGuiCol_Button, ImColor(kColRecessedBg).Value);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImColor(kColHoverBg).Value);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);
        if (ImGui::Button("刷新字体", ImVec2(-1.0f, 28.0f))) {
            fonts::EnumerateFonts();
            fonts::ReloadCustomFonts();
            immediate |= font_engine::kDirtyAll;
            ShowToast("已刷新字体: " + std::to_string(fonts::GetFamilies().size()) +
                      " 家族 (" + std::to_string(fonts::GetCustomFontFiles().size()) + " 自定义)");
        }
        HelpTooltip("重新扫描系统字体和 fonts\\ 目录里的自定义 .ttf/.otf/.ttc 字体文件。");

        if (ImGui::Button("打开字体目录", ImVec2(-1.0f, 28.0f))) {
            ShellExecuteW(nullptr, L"open", paths::FontsDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        HelpTooltip("打开自定义字体文件夹。把更纱黑体、MiSans 等字体放进去后点“刷新字体”即可选用。");
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();

    // Right border line for sidebar
    win_dl->AddLine(ImVec2(win_pos.x + kSidebarW, win_pos.y + kHeaderH),
                    ImVec2(win_pos.x + kSidebarW, win_pos.y + kHeaderH + body_h),
                    kColDivider, 1.0f);

    // Content Area
    ImGui::SetCursorScreenPos(ImVec2(win_pos.x + kSidebarW + 1.0f, win_pos.y + kHeaderH));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 14.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f, 8.0f));
    const ImGuiWindowFlags content_flags = (g_active_page <= 3)
        ? (ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)
        : ImGuiWindowFlags_None;
    if (ImGui::BeginChild("##hvf_content", ImVec2(win_size.x - kSidebarW - 1.0f, body_h),
                          ImGuiChildFlags_AlwaysUseWindowPadding, content_flags)) {
        switch (g_active_page) {
            case 0: DrawCategoryPage(0, config::FontCategory::Body,       immediate, debounced); break;
            case 1: DrawCategoryPage(1, config::FontCategory::Heading,    immediate, debounced); break;
            case 2: DrawCategoryPage(2, config::FontCategory::Map,        immediate, debounced); break;
            case 3: DrawCategoryPage(3, config::FontCategory::Typewriter, immediate, debounced); break;
            case 4: DrawRenderPage(immediate, debounced); break;
            case 5: DrawDiagnosticsPage(); break;
            default: g_active_page = 0; break;
        }
        g_prev_active_page = g_active_page;
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);

    // ------------------------------------------------------------------------
    // Fixed Footer Bar
    // ------------------------------------------------------------------------
    const float fy = win_pos.y + win_size.y - kFooterH;
    win_dl->AddRectFilled(ImVec2(win_pos.x, fy), ImVec2(win_pos.x + win_size.x, win_pos.y + win_size.y),
                          kColFooterBg, 10.0f, ImDrawFlags_RoundCornersBottom);
    win_dl->AddLine(ImVec2(win_pos.x, fy), ImVec2(win_pos.x + win_size.x, fy), kColDivider, 1.0f);

    // Left toast or muted tip
    const double now = ImGui::GetTime();
    if (!g_status_toast.empty() && now < g_toast_expire_time) {
        const float remain = static_cast<float>(g_toast_expire_time - now);
        const float alpha = std::clamp(remain * 2.0f, 0.0f, 1.0f);
        const ImVec2 tsz = sf->CalcTextSizeA(sf->FontSize, FLT_MAX, 0.0f, g_status_toast.c_str());
        const ImVec2 tmin(win_pos.x + 16.0f, fy + 13.0f);
        const ImVec2 tmax(tmin.x + tsz.x + 28.0f, tmin.y + 26.0f);
        win_dl->AddRectFilled(tmin, tmax, IM_COL32(63, 169, 120, static_cast<int>(38.0f * alpha)), 6.0f);
        win_dl->AddRect(tmin, tmax, IM_COL32(76, 195, 138, static_cast<int>(120.0f * alpha)), 6.0f, 0, 1.0f);
        win_dl->AddCircleFilled(ImVec2(tmin.x + 11.0f, tmin.y + 13.0f), 3.5f,
                                IM_COL32(76, 195, 138, static_cast<int>(255.0f * alpha)), 12);
        win_dl->AddText(sf, sf->FontSize,
                        ImVec2(tmin.x + 20.0f, std::floor(tmin.y + (26.0f - tsz.y) * 0.5f)),
                        IM_COL32(215, 244, 229, static_cast<int>(255.0f * alpha)),
                        g_status_toast.c_str());
    } else {
        char hint_buf[96];
        std::snprintf(hint_buf, sizeof(hint_buf),
                      "悬停选项可查看说明 · 拖动顶部栏移动窗口 · 按 %s 隐藏",
                      hk_name.c_str());
        win_dl->AddText(sf, sf->FontSize, ImVec2(win_pos.x + 18.0f, fy + 19.0f), kColTextMuted, hint_buf);
    }

    // Right action buttons
    const float btn_h = 30.0f;
    const float by = fy + (kFooterH - btn_h) * 0.5f;
    const float save_w = 104.0f;
    const float reload_w = 88.0f;
    const float reset_w = 88.0f;
    const float save_x = win_pos.x + win_size.x - save_w - 16.0f;
    const float reload_x = save_x - reload_w - 8.0f;
    const float reset_x = reload_x - reset_w - 8.0f;

    ImGui::SetCursorScreenPos(ImVec2(reset_x, by));
    ImGui::PushStyleColor(ImGuiCol_Button, ImColor(kColRecessedBg).Value);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImColor(kColHoverBg).Value);
    ImGui::PushStyleColor(ImGuiCol_Text, ImColor(kColTextSecondary).Value);
    if (ImGui::Button("恢复默认", ImVec2(reset_w, btn_h))) {
        config::ResetToDefaults();
        ui_upscaler::OnConfigChanged();
        immediate |= font_engine::kDirtyAll;
        ShowToast("已恢复默认设置（点击保存生效）");
    }
    HelpTooltip("重置所有参数为插件推荐默认值（需再点保存才会写入文件）。");

    ImGui::SetCursorScreenPos(ImVec2(reload_x, by));
    if (ImGui::Button("重新加载", ImVec2(reload_w, btn_h))) {
        if (config::Load()) {
            ui_upscaler::OnConfigChanged();
            immediate |= font_engine::kDirtyAll;
            ShowToast("已重新加载并应用 config.ini");
        }
    }
    HelpTooltip("从硬盘重新读取 config.ini 并立即应用（手动编辑了配置文件后使用）。");
    ImGui::PopStyleColor(3);

    ImGui::SetCursorScreenPos(ImVec2(save_x, by));
    ImGui::PushStyleColor(ImGuiCol_Button, ImColor(kColBrass).Value);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImColor(kColBrassBright).Value);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImColor(kColBrassDeep).Value);
    ImGui::PushStyleColor(ImGuiCol_Border, ImColor(kColBrassBright).Value);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.07f, 0.08f, 0.10f, 1.0f));
    if (ImGui::Button("保存配置", ImVec2(save_w, btn_h))) {
        if (config::Save()) {
            ShowToast("已保存至 plugins\\hoi4_vector_font\\config.ini");
        } else {
            ShowToast("保存失败，请查看日志");
        }
    }
    HelpTooltip("将当前所有设置保存到 plugins\\hoi4_vector_font\\config.ini，下次启动自动加载。");
    ImGui::PopStyleColor(5);

    // Flush dirty flags (exact debounce semantics preserved)
    g_pending_dirty_mask |= debounced;
    if (immediate != 0) {
        const uint32_t mask = immediate | g_pending_dirty_mask;
        g_pending_dirty_mask = 0;
        g_last_slider_flush_time = now;
        font_engine::OnConfigChanged(mask);
    } else if (g_pending_dirty_mask != 0 &&
               (now - g_last_slider_flush_time >= 0.20 || !ImGui::IsAnyItemActive())) {
        const uint32_t mask = g_pending_dirty_mask;
        g_pending_dirty_mask = 0;
        g_last_slider_flush_time = now;
        font_engine::OnConfigChanged(mask);
    }

    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
    g_visible.store(open);
}

HRESULT STDMETHODCALLTYPE HookedPresent(IDXGISwapChain* swap_chain, UINT sync_interval, UINT flags) {
    if (!g_shutting_down.load()) {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_imgui_ready) {
            InitImGui(swap_chain);
        } else if (!g_rtv) {
            CreateRenderTarget(swap_chain);
        }

        if (g_imgui_ready) {
            font_engine::PollPendingRebuild();
        }

        if (g_imgui_ready && g_rtv && g_visible.load()) {
            try {
                ImGui_ImplDX11_NewFrame();
                ImGui_ImplWin32_NewFrame();
                ImGui::NewFrame();

                DrawOverlayWindow();

                ImGui::Render();
                g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
                ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            } catch (const std::exception& e) {
                log::Errorf("Overlay render exception: %s (hiding overlay)", e.what());
                g_visible.store(false);
            }
        } else if (g_pending_dirty_mask != 0) {
            const uint32_t mask = g_pending_dirty_mask;
            g_pending_dirty_mask = 0;
            font_engine::OnConfigChanged(mask);
        }
    }

    return g_orig_present(swap_chain, sync_interval, flags);
}

HRESULT STDMETHODCALLTYPE HookedResizeBuffers(
    IDXGISwapChain* swap_chain, UINT buffer_count, UINT width, UINT height,
    DXGI_FORMAT new_format, UINT swap_chain_flags) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        ReleaseRenderTarget();
    }

    HRESULT hr = g_orig_resize(swap_chain, buffer_count, width, height, new_format, swap_chain_flags);

    if (SUCCEEDED(hr) && !g_shutting_down.load()) {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_imgui_ready) {
            CreateRenderTarget(swap_chain);
        }
    }
    return hr;
}

bool AcquireSwapChainVTable(void** out_present, void** out_resize) {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HvfDummyDx11Window";
    RegisterClassExW(&wc);

    HWND dummy_hwnd = CreateWindowW(
        wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
        0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);
    if (!dummy_hwnd) {
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return false;
    }

    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 1;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = dummy_hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL feature_level = D3D_FEATURE_LEVEL_11_0;
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };

    IDXGISwapChain* sc = nullptr;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;

    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        levels, 2, D3D11_SDK_VERSION, &sd, &sc, &dev, &feature_level, &ctx);

    if (FAILED(hr)) {
        hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
            levels, 2, D3D11_SDK_VERSION, &sd, &sc, &dev, &feature_level, &ctx);
    }

    bool ok = false;
    if (SUCCEEDED(hr) && sc) {
        void** vtbl = *reinterpret_cast<void***>(sc);
        *out_present = vtbl[8];  // IDXGISwapChain::Present
        *out_resize  = vtbl[13]; // IDXGISwapChain::ResizeBuffers
        ok = true;
    } else {
        log::Errorf("Dummy D3D11CreateDeviceAndSwapChain failed: 0x%08lX", static_cast<unsigned long>(hr));
    }

    if (ctx) ctx->Release();
    if (dev) dev->Release();
    if (sc)  sc->Release();
    DestroyWindow(dummy_hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return ok;
}

} // namespace

void SetRttiStatuses(std::vector<RttiStatus> statuses) {
    std::lock_guard<std::mutex> lock(g_rtti_mutex);
    g_rtti_statuses = std::move(statuses);
}

ID3D11Device* GetDevice() {
    return g_device_atomic.load();
}

ID3D11DeviceContext* GetContext() {
    return g_context_atomic.load();
}

uint32_t GetWidth() {
    return g_width_atomic.load(std::memory_order_relaxed);
}

uint32_t GetHeight() {
    return g_height_atomic.load(std::memory_order_relaxed);
}

bool InstallHooks() {
    void* present_addr = nullptr;
    void* resize_addr = nullptr;
    if (!AcquireSwapChainVTable(&present_addr, &resize_addr)) {
        return false;
    }

    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
        log::Errorf("MH_Initialize failed: %d", static_cast<int>(st));
        return false;
    }

    g_present_target = present_addr;
    g_resize_target = resize_addr;

    st = MH_CreateHook(g_present_target, reinterpret_cast<void*>(&HookedPresent),
                       reinterpret_cast<void**>(&g_orig_present));
    if (st != MH_OK) {
        log::Errorf("MH_CreateHook(Present) failed: %d", static_cast<int>(st));
        return false;
    }

    st = MH_CreateHook(g_resize_target, reinterpret_cast<void*>(&HookedResizeBuffers),
                       reinterpret_cast<void**>(&g_orig_resize));
    if (st != MH_OK) {
        log::Errorf("MH_CreateHook(ResizeBuffers) failed: %d", static_cast<int>(st));
        return false;
    }

    st = MH_EnableHook(g_present_target);
    if (st != MH_OK) {
        log::Errorf("MH_EnableHook(Present) failed: %d", static_cast<int>(st));
        return false;
    }

    st = MH_EnableHook(g_resize_target);
    if (st != MH_OK) {
        log::Errorf("MH_EnableHook(ResizeBuffers) failed: %d", static_cast<int>(st));
        return false;
    }

    log::Infof("DX11 hooks installed (Present=0x%p, ResizeBuffers=0x%p)",
               g_present_target, g_resize_target);
    return true;
}

void Shutdown() {
    g_shutting_down.store(true);

    if (g_present_target) {
        MH_DisableHook(g_present_target);
        MH_RemoveHook(g_present_target);
        g_present_target = nullptr;
    }
    if (g_resize_target) {
        MH_DisableHook(g_resize_target);
        MH_RemoveHook(g_resize_target);
        g_resize_target = nullptr;
    }
    MH_Uninitialize();

    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_hwnd && g_orig_wndproc) {
        SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_orig_wndproc));
        g_orig_wndproc = nullptr;
    }
    if (g_imgui_ready) {
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        g_imgui_ready = false;
    }
    g_font_regular = nullptr;
    g_font_bold = nullptr;
    g_font_small = nullptr;
    ReleaseRenderTarget();
    g_device_atomic.store(nullptr);
    g_context_atomic.store(nullptr);
    if (g_context) {
        g_context->Release();
        g_context = nullptr;
    }
    if (g_device) {
        g_device->Release();
        g_device = nullptr;
    }
}

} // namespace hvf::overlay
