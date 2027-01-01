#pragma once

#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11PixelShader;

namespace hvf::ui_upscaler {

struct UpscalerDiagnostics {
    bool hooks_active = false;
    bool shaders_ready = false;
    uintptr_t create_ps_rva = 0;
    uintptr_t draw_indexed_rva = 0;
    uint32_t classified_shaders = 0;
    uint32_t classified_buttons = 0;
    uint32_t classified_masked = 0;
    uint32_t classified_flags = 0;
    uint64_t upscaled_draws = 0;
};

class ScopedBind {
public:
    explicit ScopedBind(void* gfx_ctx);
    ~ScopedBind();
    ScopedBind(const ScopedBind&) = delete;
    ScopedBind& operator=(const ScopedBind&) = delete;
private:
    ID3D11DeviceContext* ctx_ = nullptr;
    ID3D11PixelShader* orig_ps_ = nullptr;
};

bool InstallHooks();
void OnDeviceReady(ID3D11Device* device);
void OnConfigChanged();
void Shutdown();
UpscalerDiagnostics GetDiagnostics();

} // namespace hvf::ui_upscaler
