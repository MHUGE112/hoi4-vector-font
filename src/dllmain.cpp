#include "core/config.h"
#include "core/log.h"
#include "core/paths.h"
#include "core/rtti_scanner.h"
#include "fonts/dwrite_enum.h"
#include "fonts/dwrite_rasterizer.h"
#include "fonts/font_engine.h"
#include "hooks/dx11_imgui.h"
#include "hooks/ui_upscaler.h"
#include "proxy/xinput_proxy.h"

#include <windows.h>

#include <cstring>
#include <string>
#include <vector>

namespace {

HANDLE g_init_thread = nullptr;

DWORD WINAPI InitThreadProc(LPVOID) {
    // 1. Pre-load real System32 xinput1_3.dll outside DllMain loader lock.
    hvf::proxy::EnsureRealXInputLoaded();

    // 2. Initialize plugin directories, logging, and config.
    hvf::paths::Init();
    hvf::log::Init();
    hvf::log::Info("InitThread started (xinput1_3 proxy active)");
    hvf::config::Load();

    // 3. Probe key HOI4 RTTI vtables.
    static const char* kClasses[] = {
        ".?AVCBitmapFont@@",
        ".?AVCGameBitmapFont@@",
        ".?AVCTextureHandler@@",
        ".?AVCInstantTextBox@@",
        ".?AVCTextBox@@",
    };

    std::vector<hvf::overlay::RttiStatus> statuses;
    statuses.reserve(sizeof(kClasses) / sizeof(kClasses[0]));
    std::optional<hvf::rtti::VTableInfo> cbmp_vt;
    for (const char* cls : kClasses) {
        auto vt = hvf::rtti::FindVTable(cls, 0);
        if (vt.has_value()) {
            hvf::log::Infof("RTTI %s -> VTable RVA=0x%llX (%zu slots)",
                            cls,
                            static_cast<unsigned long long>(vt->vtable_rva),
                            vt->slots.size());
            if (std::strcmp(cls, ".?AVCBitmapFont@@") == 0) {
                cbmp_vt = vt;
            }
        } else {
            hvf::log::Warnf("RTTI %s -> NOT FOUND", cls);
        }
        statuses.push_back({ cls, std::move(vt) });
    }
    hvf::overlay::SetRttiStatuses(std::move(statuses));

    // 4. Enumerate installed system fonts & initialize DirectWrite rasterizer.
    hvf::fonts::EnumerateFonts();
    hvf::fonts::InitializeRasterizer();

    // 5. Hook HOI4's native DX11 UI shader/draw wrappers early (before shader creation).
    hvf::ui_upscaler::InstallHooks();

    // 6. Hook DX11 SwapChain Present/ResizeBuffers for ImGui live font selector.
    // Give d3d11.dll/dxgi.dll a brief moment if not yet loaded at early attach.
    for (int attempt = 0; attempt < 10; ++attempt) {
        if (GetModuleHandleW(L"d3d11.dll") && GetModuleHandleW(L"dxgi.dll")) {
            break;
        }
        Sleep(100);
    }
    if (!hvf::overlay::InstallHooks()) {
        hvf::log::Error("Failed to install DX11 overlay hooks");
    }

    // 7. Install CBitmapFont / CTextureHandler vector font hooks.
    hvf::font_engine::InstallHooks(cbmp_vt.has_value() ? &(*cbmp_vt) : nullptr);

    return 0;
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hmodule, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hmodule);
        g_init_thread = CreateThread(nullptr, 0, InitThreadProc, nullptr, 0, nullptr);
    } else if (reason == DLL_PROCESS_DETACH) {
        if (reserved == nullptr) {
            hvf::font_engine::Shutdown();
            hvf::ui_upscaler::Shutdown();
            hvf::overlay::Shutdown();
            hvf::log::Shutdown();
        }
        if (g_init_thread) {
            CloseHandle(g_init_thread);
            g_init_thread = nullptr;
        }
    }
    return TRUE;
}
