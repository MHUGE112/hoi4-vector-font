#pragma once

#include <filesystem>

namespace hvf::paths {

// Initializes paths relative to the directory containing xinput1_3.dll.
// Creates <game_dir>\plugins\hoi4_vector_font\ and <game_dir>\plugins\hoi4_vector_font\fonts\.
void Init();

const std::filesystem::path& GameDir();
const std::filesystem::path& PluginDir();
const std::filesystem::path& FontsDir();
const std::filesystem::path& ConfigPath();
const std::filesystem::path& LogPath();

} // namespace hvf::paths
