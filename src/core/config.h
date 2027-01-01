#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace hvf::config {

enum class FontCategory {
    Body = 0,
    Heading = 1,
    Map = 2,
    Typewriter = 3,
    Skip = 4,
};

struct CategoryStyle {
    std::string family;     // UTF-8 canonical font family name (e.g. "Microsoft YaHei UI")
    int weight = 400;       // 100..900
    float size_scale = 1.0f;// 0.50..2.00
    float outline = 0.0f;   // 0.0..3.0
    float y_offset = 0.0f;  // -5.0..+5.0
    float letter_spacing = 0.0f; // UI: -3..+6 px, Map: -15..+40 px (scaled by hires_scale)
};

enum class FontPreset {
    VanillaKr = 0,
    TnoTerminal = 1,
    ClassicSerif = 2,
};

struct Config {
    bool enabled = true;
    int overlay_hotkey = 0x78; // VK_F9
    bool pixel_snap = true;
    int cleartype_mode = 1;        // Option 2: 0 = Off (grayscale), 1 = RGB (IPS/VA), 2 = BGR
    int ui_hidpi_mode = 1;         // Option 4: 0 = Off (1x), 1 = Auto (2x when gui_scale > 1.0x), 2 = Always 2x
    bool ui_point_sample = true;   // Option 3: 1:1 UI point sampling + integer pixel snap
    bool ui_sprite_upscale = true;       // Option A: Bicubic + AMD CAS sharpening for scaled 2D UI sprites
    float ui_sprite_sharpness = 0.55f;   // 0.00..1.00 AMD CAS sharpening strength
    bool ui_sprite_bicubic = true;       // Catmull-Rom bicubic resampling (fixes blurry bilinear & jagged point flags/buttons)
    bool fit_orig_advance = true;  // Tighten UI glyph/space advance toward vanilla .fnt to prevent wrapping
    bool topbar_no_wrap = true;    // Relax topbar single-line box wrap width while keeping alignment anchored
    bool skip_icon_fonts = true;
    float gamma = 0.82f;       // 0.50..1.30 stroke crispness curve
    int map_style = 0;         // 0 = dark ink + light halo (Vanilla/KR), 1 = light ink + dark halo (TNO/dark maps)
    float map_opacity = 0.82f; // 0.40..1.00
    bool map_hires = true;         // Option 1a: 2x Hi-Res Map rasterization (4096x4096, takes effect on map load)
    bool map_mipmaps_aniso = true; // Option 1b: DX11 Mipmap chain + 16x Anisotropic sampler (live)

    CategoryStyle body;
    CategoryStyle heading;
    CategoryStyle map;
    CategoryStyle typewriter;

    CategoryStyle& StyleFor(FontCategory cat);
    const CategoryStyle& StyleFor(FontCategory cat) const;
};

Config MakeDefaults();
Config& Get();

bool Load();
bool Save();
void ResetToDefaults();
void ApplyPreset(FontPreset preset);

// Classifies HOI4 vanilla (core_chinese.gfx), KR (core.gfx), and TNO (TNO_fonts.gfx) font names.
FontCategory ClassifyFontName(std::string_view name);
const char* CategoryToSection(FontCategory cat);

std::string VkCodeToName(int vk);
int NameToVkCode(std::string_view name);

} // namespace hvf::config
