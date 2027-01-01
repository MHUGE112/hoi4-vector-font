#pragma once

#include "core/rtti_scanner.h"

#include <optional>
#include <string>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceContext;

namespace hvf::overlay {

struct RttiStatus {
    std::string class_name;
    std::optional<rtti::VTableInfo> info;
};

void SetRttiStatuses(std::vector<RttiStatus> statuses);

ID3D11Device* GetDevice();
ID3D11DeviceContext* GetContext();
uint32_t GetWidth();
uint32_t GetHeight();

// Initializes MinHook and hooks IDXGISwapChain::Present & ResizeBuffers.
bool InstallHooks();

// Cleanly removes hooks, restores WndProc, and shuts down ImGui.
void Shutdown();

} // namespace hvf::overlay
