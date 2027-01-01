#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace hvf::fonts {

struct RasterizedGlyph {
    int32_t width = 0;      // 0 => whitespace / empty
    int32_t height = 0;     // 0 => whitespace / word-break in HOI4 LayoutTextCore
    int32_t xoffset = 0;
    int32_t yoffset = 0;
    int32_t xadvance = 0;
    std::vector<uint8_t> rgba; // straight non-premultiplied RGBA8 (width * height * 4)
};

enum class GlyphInkMode : uint8_t {
    NormalWhite = 0,       // White glyph + optional black outline (standard text.shader)
    DarkTextNoOutline = 1, // Pure white alpha mask, no outline (text.shader with black vColor)
    MapEmbossedDark = 2,   // Dark charcoal interior + soft light outer halo (mapname.shader, Vanilla/KR)
    MapEmbossedLight = 3,  // Light ivory interior + crisp dark outer halo (mapname.shader, TNO/dark maps)
};

// Initializes DirectWrite Factory3, system fallback, and custom font collection
// from <game_dir>/plugins/hoi4_vector_font/fonts/.
bool InitializeRasterizer();
void ShutdownRasterizer();
void ReloadCustomFonts();

// Rasterizes a single Unicode code point using DirectWrite ClearType 3x1 -> grayscale
// with gamma curve, optional pixel-grid snapping, and circular anti-aliased outline.
// When force_even_2x == true (non-map), renders at 2x grayscale with even-aligned texel padding
// and logical xoffset/yoffset/xadvance. When force_even_2x == false && render_scale > 1.02f (non-map),
// renders directly at exact physical scale (supporting RGB ClearType + GDI Natural hinting) with
// physical width/height and logical xoffset/yoffset/xadvance.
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
    bool subpixel_cleartype = false,
    float render_scale = 1.0f,
    bool force_even_2x = false);

} // namespace hvf::fonts
