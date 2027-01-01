#include "core/config.h"
#include "core/log.h"
#include "core/paths.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace hvf::config {

namespace {

Config g_config = MakeDefaults();

std::string Trim(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
        sv.remove_suffix(1);
    }
    return std::string(sv);
}

std::string ToLower(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool ParseBool(std::string_view sv, bool fallback) {
    std::string l = ToLower(Trim(sv));
    if (l == "1" || l == "true" || l == "yes" || l == "on") return true;
    if (l == "0" || l == "false" || l == "no" || l == "off") return false;
    return fallback;
}

int ParseInt(std::string_view sv, int fallback, int min_v, int max_v) {
    try {
        int v = std::stoi(Trim(sv));
        return std::clamp(v, min_v, max_v);
    } catch (...) {
        return fallback;
    }
}

float ParseFloat(std::string_view sv, float fallback, float min_v, float max_v) {
    try {
        float v = std::stof(Trim(sv));
        return std::clamp(v, min_v, max_v);
    } catch (...) {
        return fallback;
    }
}

void ApplyStyleKey(CategoryStyle& s, const std::string& key, const std::string& val) {
    if (key == "family") {
        if (!val.empty()) s.family = val;
    } else if (key == "weight") {
        s.weight = ParseInt(val, s.weight, 100, 900);
    } else if (key == "size_scale") {
        s.size_scale = ParseFloat(val, s.size_scale, 0.50f, 2.00f);
    } else if (key == "outline") {
        s.outline = ParseFloat(val, s.outline, 0.0f, 3.0f);
    } else if (key == "y_offset") {
        s.y_offset = ParseFloat(val, s.y_offset, -5.0f, 5.0f);
    } else if (key == "letter_spacing") {
        s.letter_spacing = ParseFloat(val, s.letter_spacing, -20.0f, 80.0f);
    }
}

void WriteStyleSection(std::ostringstream& out, const char* name, const CategoryStyle& s) {
    out << "[" << name << "]\n";
    out << "family=" << s.family << "\n";
    out << "weight=" << s.weight << "\n";
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.2f", s.size_scale);
    out << "size_scale=" << buf << "\n";
    std::snprintf(buf, sizeof(buf), "%.2f", s.outline);
    out << "outline=" << buf << "\n";
    std::snprintf(buf, sizeof(buf), "%.2f", s.y_offset);
    out << "y_offset=" << buf << "\n";
    std::snprintf(buf, sizeof(buf), "%.2f", s.letter_spacing);
    out << "letter_spacing=" << buf << "\n\n";
}

} // namespace

CategoryStyle& Config::StyleFor(FontCategory cat) {
    switch (cat) {
        case FontCategory::Heading:    return heading;
        case FontCategory::Map:        return map;
        case FontCategory::Typewriter: return typewriter;
        case FontCategory::Body:
        default:                       return body;
    }
}

const CategoryStyle& Config::StyleFor(FontCategory cat) const {
    switch (cat) {
        case FontCategory::Heading:    return heading;
        case FontCategory::Map:        return map;
        case FontCategory::Typewriter: return typewriter;
        case FontCategory::Body:
        default:                       return body;
    }
}

Config MakeDefaults() {
    Config c;
    c.enabled = true;
    c.overlay_hotkey = VK_F9;
    c.pixel_snap = true;
    c.cleartype_mode = 1;
    c.ui_hidpi_mode = 1;
    c.ui_point_sample = true;
    c.ui_sprite_upscale = true;
    c.ui_sprite_sharpness = 0.55f;
    c.ui_sprite_bicubic = true;
    c.fit_orig_advance = true;
    c.topbar_no_wrap = true;
    c.skip_icon_fonts = true;
    c.gamma = 0.82f;
    c.map_style = 0;
    c.map_opacity = 0.82f;
    c.map_hires = true;
    c.map_mipmaps_aniso = true;

    c.body       = { "Microsoft YaHei UI", 400, 1.00f, 0.00f, 0.00f, 0.00f };
    c.heading    = { "Microsoft YaHei",    600, 1.00f, 1.00f, 0.00f, 0.00f };
    c.map        = { "SimHei",             700, 1.00f, 1.80f, 0.00f, 0.00f };
    c.typewriter = { "Microsoft YaHei UI", 400, 1.00f, 0.00f, 0.00f, 0.00f };
    return c;
}

Config& Get() {
    return g_config;
}

void ResetToDefaults() {
    g_config = MakeDefaults();
}

void ApplyPreset(FontPreset preset) {
    switch (preset) {
        case FontPreset::VanillaKr:
            g_config.pixel_snap = true;
            g_config.gamma = 0.82f;
            g_config.map_style = 0;
            g_config.map_opacity = 0.82f;
            g_config.body       = { "Microsoft YaHei UI", 400, 1.00f, 0.00f, 0.00f, 0.00f };
            g_config.heading    = { "Microsoft YaHei",    600, 1.00f, 1.00f, 0.00f, 0.00f };
            g_config.map        = { "SimHei",             700, 1.00f, 1.80f, 0.00f, 0.00f };
            g_config.typewriter = { "Microsoft YaHei UI", 400, 1.00f, 0.00f, 0.00f, 0.00f };
            break;
        case FontPreset::TnoTerminal:
            g_config.pixel_snap = true;
            g_config.gamma = 0.78f;
            g_config.map_style = 1;
            g_config.map_opacity = 0.88f;
            g_config.body       = { "Microsoft YaHei UI", 400, 1.00f, 0.60f, 0.00f, 0.00f };
            g_config.heading    = { "Microsoft YaHei",    700, 1.00f, 1.20f, 0.00f, 0.00f };
            g_config.map        = { "SimHei",             700, 1.00f, 1.80f, 0.00f, 0.00f };
            g_config.typewriter = { "SimHei",             400, 1.00f, 0.80f, 0.00f, 0.00f };
            break;
        case FontPreset::ClassicSerif:
            g_config.pixel_snap = true;
            g_config.gamma = 0.84f;
            g_config.map_style = 0;
            g_config.map_opacity = 0.84f;
            g_config.body       = { "Microsoft YaHei UI", 400, 1.00f, 0.00f, 0.00f, 0.00f };
            g_config.heading    = { "SimSun",             700, 1.00f, 1.00f, 0.00f, 0.00f };
            g_config.map        = { "FangSong",           700, 1.00f, 1.80f, 0.00f, 0.00f };
            g_config.typewriter = { "KaiTi",              400, 1.05f, 0.00f, 0.00f, 0.00f };
            break;
    }
}

bool Load() {
    std::ifstream in(paths::ConfigPath(), std::ios::binary);
    if (!in.is_open()) {
        g_config = MakeDefaults();
        log::Info("Config file not found; creating default config.ini");
        return Save();
    }

    Config loaded = MakeDefaults();
    std::string line;
    std::string section;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        // Strip UTF-8 BOM on first line if present
        if (line.size() >= 3 &&
            static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF) {
            line.erase(0, 3);
        }

        std::string trimmed = Trim(line);
        if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#') {
            continue;
        }
        if (trimmed.front() == '[' && trimmed.back() == ']') {
            section = ToLower(Trim(std::string_view(trimmed).substr(1, trimmed.size() - 2)));
            continue;
        }

        size_t eq = trimmed.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        std::string key = ToLower(Trim(std::string_view(trimmed).substr(0, eq)));
        std::string val = Trim(std::string_view(trimmed).substr(eq + 1));

        if (section == "general") {
            if (key == "enabled") loaded.enabled = ParseBool(val, loaded.enabled);
            else if (key == "overlay_hotkey") loaded.overlay_hotkey = NameToVkCode(val);
            else if (key == "pixel_snap") loaded.pixel_snap = ParseBool(val, loaded.pixel_snap);
            else if (key == "cleartype_mode") {
                std::string lv = ToLower(val);
                if (lv == "off" || lv == "0") loaded.cleartype_mode = 0;
                else if (lv == "rgb" || lv == "1") loaded.cleartype_mode = 1;
                else if (lv == "bgr" || lv == "2") loaded.cleartype_mode = 2;
            }
            else if (key == "ui_hidpi_mode") {
                std::string lv = ToLower(val);
                if (lv == "off" || lv == "0") loaded.ui_hidpi_mode = 0;
                else if (lv == "auto" || lv == "1") loaded.ui_hidpi_mode = 1;
                else if (lv == "on" || lv == "2") loaded.ui_hidpi_mode = 2;
            }
            else if (key == "ui_point_sample") loaded.ui_point_sample = ParseBool(val, loaded.ui_point_sample);
            else if (key == "ui_sprite_upscale") loaded.ui_sprite_upscale = ParseBool(val, loaded.ui_sprite_upscale);
            else if (key == "ui_sprite_sharpness") loaded.ui_sprite_sharpness = ParseFloat(val, loaded.ui_sprite_sharpness, 0.0f, 1.0f);
            else if (key == "ui_sprite_bicubic") loaded.ui_sprite_bicubic = ParseBool(val, loaded.ui_sprite_bicubic);
            else if (key == "fit_orig_advance") loaded.fit_orig_advance = ParseBool(val, loaded.fit_orig_advance);
            else if (key == "topbar_no_wrap") loaded.topbar_no_wrap = ParseBool(val, loaded.topbar_no_wrap);
            else if (key == "skip_icon_fonts") loaded.skip_icon_fonts = ParseBool(val, loaded.skip_icon_fonts);
            else if (key == "gamma") loaded.gamma = ParseFloat(val, loaded.gamma, 0.50f, 1.30f);
        } else if (section == "body") {
            ApplyStyleKey(loaded.body, key, val);
        } else if (section == "heading") {
            ApplyStyleKey(loaded.heading, key, val);
        } else if (section == "map") {
            if (key == "map_style") {
                std::string lv = ToLower(val);
                if (lv == "light" || lv == "1") loaded.map_style = 1;
                else if (lv == "dark" || lv == "0") loaded.map_style = 0;
            } else if (key == "map_opacity") {
                loaded.map_opacity = ParseFloat(val, loaded.map_opacity, 0.40f, 1.00f);
            } else if (key == "map_hires") {
                loaded.map_hires = ParseBool(val, loaded.map_hires);
            } else if (key == "map_mipmaps_aniso") {
                loaded.map_mipmaps_aniso = ParseBool(val, loaded.map_mipmaps_aniso);
            } else {
                ApplyStyleKey(loaded.map, key, val);
            }
        } else if (section == "typewriter") {
            ApplyStyleKey(loaded.typewriter, key, val);
        }
    }

    g_config = std::move(loaded);
    log::Infof("Loaded config.ini (enabled=%d, hotkey=%s, body='%s', heading='%s', map='%s', typewriter='%s')",
               g_config.enabled ? 1 : 0,
               VkCodeToName(g_config.overlay_hotkey).c_str(),
               g_config.body.family.c_str(),
               g_config.heading.family.c_str(),
               g_config.map.family.c_str(),
               g_config.typewriter.family.c_str());
    return true;
}

bool Save() {
    std::ostringstream out;
    out << "; HOI4 Vector Font Configuration (UTF-8)\n";
    out << "[general]\n";
    out << "enabled=" << (g_config.enabled ? "true" : "false") << "\n";
    out << "overlay_hotkey=" << VkCodeToName(g_config.overlay_hotkey) << "\n";
    out << "pixel_snap=" << (g_config.pixel_snap ? "true" : "false") << "\n";
    out << "cleartype_mode="
        << (g_config.cleartype_mode == 2 ? "bgr" : (g_config.cleartype_mode == 1 ? "rgb" : "off"))
        << "\n";
    out << "ui_hidpi_mode="
        << (g_config.ui_hidpi_mode == 2 ? "on" : (g_config.ui_hidpi_mode == 1 ? "auto" : "off"))
        << "\n";
    out << "ui_point_sample=" << (g_config.ui_point_sample ? "true" : "false") << "\n";
    out << "ui_sprite_upscale=" << (g_config.ui_sprite_upscale ? "true" : "false") << "\n";
    {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.2f", g_config.ui_sprite_sharpness);
        out << "ui_sprite_sharpness=" << buf << "\n";
    }
    out << "ui_sprite_bicubic=" << (g_config.ui_sprite_bicubic ? "true" : "false") << "\n";
    out << "fit_orig_advance=" << (g_config.fit_orig_advance ? "true" : "false") << "\n";
    out << "topbar_no_wrap=" << (g_config.topbar_no_wrap ? "true" : "false") << "\n";
    out << "skip_icon_fonts=" << (g_config.skip_icon_fonts ? "true" : "false") << "\n";
    {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.2f", g_config.gamma);
        out << "gamma=" << buf << "\n\n";
    }

    WriteStyleSection(out, "body", g_config.body);
    WriteStyleSection(out, "heading", g_config.heading);
    out << "[map]\n";
    out << "family=" << g_config.map.family << "\n";
    out << "weight=" << g_config.map.weight << "\n";
    {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.2f", g_config.map.size_scale);
        out << "size_scale=" << buf << "\n";
        std::snprintf(buf, sizeof(buf), "%.2f", g_config.map.outline);
        out << "outline=" << buf << "\n";
        std::snprintf(buf, sizeof(buf), "%.2f", g_config.map.y_offset);
        out << "y_offset=" << buf << "\n";
        std::snprintf(buf, sizeof(buf), "%.2f", g_config.map.letter_spacing);
        out << "letter_spacing=" << buf << "\n";
        out << "map_style=" << (g_config.map_style == 1 ? "light" : "dark") << "\n";
        std::snprintf(buf, sizeof(buf), "%.2f", g_config.map_opacity);
        out << "map_opacity=" << buf << "\n";
        out << "map_hires=" << (g_config.map_hires ? "true" : "false") << "\n";
        out << "map_mipmaps_aniso=" << (g_config.map_mipmaps_aniso ? "true" : "false") << "\n\n";
    }
    WriteStyleSection(out, "typewriter", g_config.typewriter);

    std::ofstream file(paths::ConfigPath(), std::ios::binary | std::ios::trunc);
    if (!file.is_open()) {
        log::Error("Failed to write config.ini");
        return false;
    }
    const std::string data = out.str();
    file.write(data.data(), static_cast<std::streamsize>(data.size()));
    if (!file.good()) {
        log::Error("Error flushing config.ini");
        return false;
    }
    log::Info("Saved config.ini");
    return true;
}

FontCategory ClassifyFontName(std::string_view name) {
    std::string l = ToLower(name);

    // Skip invisible / icon / arrow / clock fonts (vanilla + KR + TNO + TFR + CWIC)
    if (l == "blank" || l == "invisiblefont" || l == "invis" || l == "null_font" ||
        l == "kr_texture_font" || l == "clock" ||
        l.find("arrow_font") != std::string::npos ||
        l.find("icon") != std::string::npos) {
        return FontCategory::Skip;
    }

    // Map fonts (vanilla + TNO + CWIC; AnimatedMapText uses text.shader so it stays in Body)
    if (l.find("tahoma_60") != std::string::npos ||
        l.find("mapfont") != std::string::npos ||
        l.find("cw_3d_debug") != std::string::npos) {
        return FontCategory::Map;
    }

    // Large headings (checked BEFORE generic CRT/terminal keywords so vt323_72 / vcr01_36 / pipboy_32 land in Heading)
    if (l.find("header") != std::string::npos ||
        l.find("headline") != std::string::npos ||
        l.find("mainmenu_font") != std::string::npos ||
        l.find("vic_36") != std::string::npos ||
        l.find("hoi_30") != std::string::npos ||
        l.find("hoi_33") != std::string::npos ||
        l.find("hoi_36") != std::string::npos ||
        l.find("main_24") != std::string::npos ||
        l.find("aldrich_28") != std::string::npos ||
        l.find("aldrich_30") != std::string::npos ||
        l.find("aldrich_32") != std::string::npos ||
        l.find("aldrich_36") != std::string::npos ||
        l.find("aldrich_48") != std::string::npos ||
        l.find("bomb_28") != std::string::npos ||
        l.find("bomb_32") != std::string::npos ||
        l.find("bomb_36") != std::string::npos ||
        l.find("tnr_39") != std::string::npos ||
        l.find("tnr_53") != std::string::npos ||
        l.find("vt323_72") != std::string::npos ||
        l.find("vcr01_30") != std::string::npos ||
        l.find("vcr01_32") != std::string::npos ||
        l.find("vcr01_36") != std::string::npos ||
        l.find("vcr01_72") != std::string::npos ||
        l.find("vcr02_36") != std::string::npos ||
        l.find("pipboy_32") != std::string::npos ||
        l.find("pipboy_shadow_green_32") != std::string::npos ||
        l.find("fallout_decayed_28") != std::string::npos ||
        l.find("neon_world_28") != std::string::npos ||
        l.find("neon_world_30") != std::string::npos) {
        return FontCategory::Heading;
    }

    // Typewriter / monospace / terminal fonts (vanilla + TNO + TFR + OWB)
    if (l.find("typewriter") != std::string::npos ||
        l.find("vt323") != std::string::npos ||
        l.find("monofont") != std::string::npos ||
        l.find("vcr01") != std::string::npos ||
        l.find("vcr02") != std::string::npos ||
        l.find("pipboy") != std::string::npos) {
        return FontCategory::Typewriter;
    }

    // Default body fonts (vanilla + KR + TNO + TFR + OWB + CWIC)
    return FontCategory::Body;
}

const char* CategoryToSection(FontCategory cat) {
    switch (cat) {
        case FontCategory::Body:       return "body";
        case FontCategory::Heading:    return "heading";
        case FontCategory::Map:        return "map";
        case FontCategory::Typewriter: return "typewriter";
        case FontCategory::Skip:
        default:                       return "skip";
    }
}

std::string VkCodeToName(int vk) {
    if (vk >= VK_F1 && vk <= VK_F12) {
        return "F" + std::to_string(vk - VK_F1 + 1);
    }
    if (vk == VK_INSERT) return "Insert";
    if (vk == VK_HOME)   return "Home";
    if (vk == VK_END)    return "End";
    return "F9";
}

int NameToVkCode(std::string_view name) {
    std::string l = ToLower(Trim(name));
    if (l.size() >= 2 && l[0] == 'f') {
        try {
            int n = std::stoi(l.substr(1));
            if (n >= 1 && n <= 12) return VK_F1 + (n - 1);
        } catch (...) {}
    }
    if (l == "insert" || l == "ins") return VK_INSERT;
    if (l == "home") return VK_HOME;
    if (l == "end")  return VK_END;
    return VK_F9;
}

} // namespace hvf::config
