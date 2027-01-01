#include "core/paths.h"

#include <windows.h>

namespace hvf::paths {

namespace {

std::filesystem::path g_game_dir;
std::filesystem::path g_plugin_dir;
std::filesystem::path g_fonts_dir;
std::filesystem::path g_config_path;
std::filesystem::path g_log_path;

} // namespace

void Init() {
    HMODULE self = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&Init),
        &self);

    wchar_t buf[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(self, buf, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        g_game_dir = std::filesystem::path(std::wstring(buf, len)).parent_path();
    } else {
        g_game_dir = std::filesystem::current_path();
    }

    g_plugin_dir  = g_game_dir / L"plugins" / L"hoi4_vector_font";
    g_fonts_dir   = g_plugin_dir / L"fonts";
    g_config_path = g_plugin_dir / L"config.ini";
    g_log_path    = g_plugin_dir / L"hoi4_vector_font.log";

    std::error_code ec;
    std::filesystem::create_directories(g_plugin_dir, ec);
    std::filesystem::create_directories(g_fonts_dir, ec);
}

const std::filesystem::path& GameDir()    { return g_game_dir; }
const std::filesystem::path& PluginDir()  { return g_plugin_dir; }
const std::filesystem::path& FontsDir()   { return g_fonts_dir; }
const std::filesystem::path& ConfigPath() { return g_config_path; }
const std::filesystem::path& LogPath()    { return g_log_path; }

} // namespace hvf::paths
