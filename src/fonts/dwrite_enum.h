#pragma once

#include <string>
#include <vector>

namespace hvf::fonts {

struct FontFamilyEntry {
    std::string canonical_en;   // e.g. "Microsoft YaHei UI"
    std::string display_zh;     // e.g. "微软雅黑 UI" (falls back to canonical_en)
    std::string search_label;   // e.g. "微软雅黑 UI (Microsoft YaHei UI)"
    std::vector<int> weights;   // sorted unique DWRITE_FONT_WEIGHT values
    bool is_custom_file = false;
};

// Enumerates installed system font families via DirectWrite plus any custom
// .ttf/.otf/.ttc files dropped into <game_dir>\plugins\hoi4_vector_font\fonts\.
bool EnumerateFonts();

const std::vector<FontFamilyEntry>& GetFamilies();
const std::vector<std::string>& GetCustomFontFiles();

} // namespace hvf::fonts
