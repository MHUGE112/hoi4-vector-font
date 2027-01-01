#include "core/rtti_scanner.h"

#include <windows.h>

#include <cstring>
#include <string>

namespace hvf::rtti {

namespace {

struct SectionRange {
    const uint8_t* ptr = nullptr;
    uint32_t rva = 0;
    uint32_t size = 0;
};

struct ModuleSections {
    uintptr_t base = 0;
    SectionRange text;
    SectionRange rdata;
    SectionRange data;
};

bool GetModuleSections(HMODULE mod, ModuleSections& out) {
    if (!mod) return false;
    const auto* base = reinterpret_cast<const uint8_t*>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;

    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return false;
    }

    out.base = reinterpret_cast<uintptr_t>(base);
    const auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        char name[9] = {};
        std::memcpy(name, sec->Name, 8);
        SectionRange r{ base + sec->VirtualAddress, sec->VirtualAddress, sec->Misc.VirtualSize };
        if (std::strcmp(name, ".text") == 0) out.text = r;
        else if (std::strcmp(name, ".rdata") == 0) out.rdata = r;
        else if (std::strcmp(name, ".data") == 0) out.data = r;
    }
    return out.text.ptr != nullptr && out.rdata.ptr != nullptr;
}

const uint8_t* FindBytes(const uint8_t* hay, size_t hay_len, const uint8_t* needle, size_t needle_len) {
    if (!hay || !needle || needle_len == 0 || hay_len < needle_len) {
        return nullptr;
    }
    const uint8_t* end = hay + hay_len - needle_len;
    const uint8_t first = needle[0];
    for (const uint8_t* p = hay; p <= end; ++p) {
        if (*p == first && std::memcmp(p, needle, needle_len) == 0) {
            return p;
        }
    }
    return nullptr;
}

} // namespace

std::optional<VTableInfo> FindVTable(std::string_view decorated_name, uint32_t wanted_base_offset) {
    ModuleSections sec;
    if (!GetModuleSections(GetModuleHandleW(nullptr), sec)) {
        return std::nullopt;
    }

    const size_t name_len = decorated_name.size() + 1; // include null terminator
    std::string needle(decorated_name);
    needle.push_back('\0');

    const uint8_t* td_name_ptr = nullptr;
    uint32_t td_rva = 0;

    // MSVC places TypeDescriptor strings in .data (usually) or .rdata
    if (sec.data.ptr) {
        if (const uint8_t* hit = FindBytes(sec.data.ptr, sec.data.size,
                                           reinterpret_cast<const uint8_t*>(needle.data()), name_len)) {
            if (hit >= sec.data.ptr + 0x10) {
                td_name_ptr = hit;
                td_rva = static_cast<uint32_t>((hit - 0x10) - reinterpret_cast<const uint8_t*>(sec.base));
            }
        }
    }
    if (!td_name_ptr && sec.rdata.ptr) {
        if (const uint8_t* hit = FindBytes(sec.rdata.ptr, sec.rdata.size,
                                           reinterpret_cast<const uint8_t*>(needle.data()), name_len)) {
            if (hit >= sec.rdata.ptr + 0x10) {
                td_name_ptr = hit;
                td_rva = static_cast<uint32_t>((hit - 0x10) - reinterpret_cast<const uint8_t*>(sec.base));
            }
        }
    }
    if (!td_name_ptr) {
        return std::nullopt;
    }

    // Search .rdata for CompleteObjectLocator referencing td_rva at +0x0C
    const uint8_t* rdata_cur = sec.rdata.ptr;
    const uint8_t* rdata_end = sec.rdata.ptr + sec.rdata.size;
    while (rdata_cur < rdata_end) {
        const size_t rem = static_cast<size_t>(rdata_end - rdata_cur);
        const uint8_t* hit = FindBytes(rdata_cur, rem,
                                       reinterpret_cast<const uint8_t*>(&td_rva), sizeof(td_rva));
        if (!hit) break;
        rdata_cur = hit + 4;

        if (hit < sec.rdata.ptr + 0x0C) continue;
        const uint8_t* col_ptr = hit - 0x0C;
        if (col_ptr + 0x18 > rdata_end) continue;

        const uint32_t signature = *reinterpret_cast<const uint32_t*>(col_ptr + 0x00);
        const uint32_t obj_offset = *reinterpret_cast<const uint32_t*>(col_ptr + 0x04);
        const uint32_t self_rva = *reinterpret_cast<const uint32_t*>(col_ptr + 0x14);
        const uint32_t col_rva = static_cast<uint32_t>(col_ptr - reinterpret_cast<const uint8_t*>(sec.base));

        if (signature != 1 || self_rva != col_rva || obj_offset != wanted_base_offset) {
            continue;
        }

        const uintptr_t col_va = sec.base + col_rva;
        const uint8_t* vt_meta = FindBytes(sec.rdata.ptr, sec.rdata.size,
                                           reinterpret_cast<const uint8_t*>(&col_va), sizeof(col_va));
        if (!vt_meta || vt_meta + 16 > rdata_end) continue;

        VTableInfo info;
        info.module_base = sec.base;
        info.vtable_va = reinterpret_cast<uintptr_t>(vt_meta + 8);
        info.vtable_rva = static_cast<uint32_t>(info.vtable_va - sec.base);
        info.base_offset = obj_offset;

        const auto* slot_ptr = reinterpret_cast<const uintptr_t*>(vt_meta + 8);
        const uintptr_t text_lo = sec.base + sec.text.rva;
        const uintptr_t text_hi = text_lo + sec.text.size;
        for (int k = 0; k < 128; ++k) {
            if (reinterpret_cast<const uint8_t*>(slot_ptr + k + 1) > rdata_end) break;
            const uintptr_t fn_va = slot_ptr[k];
            if (fn_va >= text_lo && fn_va < text_hi) {
                info.slots.push_back(fn_va - sec.base);
            } else {
                break;
            }
        }
        return info;
    }

    return std::nullopt;
}

static bool ParsePattern(std::string_view pattern, std::vector<int>& bytes) {
    bytes.clear();
    bytes.reserve(pattern.size() / 2);
    size_t i = 0;
    while (i < pattern.size()) {
        while (i < pattern.size() && pattern[i] == ' ') ++i;
        if (i >= pattern.size()) break;
        if (pattern[i] == '?') {
            bytes.push_back(-1);
            ++i;
            if (i < pattern.size() && pattern[i] == '?') ++i;
            continue;
        }
        if (i + 1 >= pattern.size()) break;
        auto hex = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        int hi = hex(pattern[i]);
        int lo = hex(pattern[i + 1]);
        if (hi < 0 || lo < 0) return false;
        bytes.push_back((hi << 4) | lo);
        i += 2;
    }
    return !bytes.empty();
}

uintptr_t ScanPattern(std::string_view pattern, const wchar_t* module_name) {
    HMODULE mod = module_name ? GetModuleHandleW(module_name) : GetModuleHandleW(nullptr);
    ModuleSections sec;
    if (!GetModuleSections(mod, sec)) {
        return 0;
    }

    std::vector<int> bytes;
    if (!ParsePattern(pattern, bytes) || sec.text.size < bytes.size()) {
        return 0;
    }

    const size_t limit = sec.text.size - bytes.size();
    for (size_t off = 0; off <= limit; ++off) {
        bool match = true;
        for (size_t j = 0; j < bytes.size(); ++j) {
            if (bytes[j] != -1 && sec.text.ptr[off + j] != static_cast<uint8_t>(bytes[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return reinterpret_cast<uintptr_t>(sec.text.ptr + off);
        }
    }
    return 0;
}

uintptr_t ScanPatternUnique(std::string_view pattern, size_t* out_match_count,
                            const wchar_t* module_name) {
    if (out_match_count) *out_match_count = 0;
    HMODULE mod = module_name ? GetModuleHandleW(module_name) : GetModuleHandleW(nullptr);
    ModuleSections sec;
    if (!GetModuleSections(mod, sec)) {
        return 0;
    }

    std::vector<int> bytes;
    if (!ParsePattern(pattern, bytes) || sec.text.size < bytes.size()) {
        return 0;
    }

    uintptr_t first_hit = 0;
    size_t count = 0;
    const size_t limit = sec.text.size - bytes.size();
    for (size_t off = 0; off <= limit; ++off) {
        bool match = true;
        for (size_t j = 0; j < bytes.size(); ++j) {
            if (bytes[j] != -1 && sec.text.ptr[off + j] != static_cast<uint8_t>(bytes[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            if (count == 0) {
                first_hit = reinterpret_cast<uintptr_t>(sec.text.ptr + off);
            }
            ++count;
            if (count > 1) {
                break;
            }
        }
    }

    if (out_match_count) *out_match_count = count;
    return (count == 1) ? first_hit : 0;
}

} // namespace hvf::rtti
