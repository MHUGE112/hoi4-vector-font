#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace hvf::rtti {

struct VTableInfo {
    uintptr_t module_base = 0;
    uintptr_t vtable_va = 0;
    uintptr_t vtable_rva = 0;
    uint32_t base_offset = 0;
    std::vector<uintptr_t> slots; // RVAs of valid .text vfuncs
};

// Finds the primary (or first matching) MSVC x64 RTTI vtable for a decorated class name
// such as ".?AVCBitmapFont@@". Returns std::nullopt if not found.
std::optional<VTableInfo> FindVTable(std::string_view decorated_name, uint32_t wanted_base_offset = 0);

// AOB byte-pattern scanner over a loaded module's .text section.
// Pattern format: "48 89 5C 24 ? 57 48 83 EC 20" ('?' or '??' as wildcard).
uintptr_t ScanPattern(std::string_view pattern, const wchar_t* module_name = nullptr);

// Scans the entire .text section and returns the match VA ONLY if exactly one match exists.
// Returns 0 if 0 or >1 matches are found (prevents hooking wrong functions after a game patch).
uintptr_t ScanPatternUnique(std::string_view pattern, size_t* out_match_count = nullptr,
                            const wchar_t* module_name = nullptr);

} // namespace hvf::rtti
