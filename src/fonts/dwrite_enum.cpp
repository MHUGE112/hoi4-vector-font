#include "fonts/dwrite_enum.h"
#include "core/log.h"
#include "core/paths.h"

#include <windows.h>
#include <dwrite_3.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <set>

using Microsoft::WRL::ComPtr;

namespace hvf::fonts {

namespace {

std::vector<FontFamilyEntry> g_families;
std::vector<std::string> g_custom_files;

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                     nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring GetLocalizedString(IDWriteLocalizedStrings* strings, const wchar_t* preferred_locale) {
    if (!strings || strings->GetCount() == 0) return {};
    UINT32 index = 0;
    BOOL exists = FALSE;
    if (preferred_locale) {
        if (FAILED(strings->FindLocaleName(preferred_locale, &index, &exists)) || !exists) {
            index = 0;
            exists = FALSE;
        }
    }
    if (!exists && FAILED(strings->FindLocaleName(L"en-us", &index, &exists))) {
        index = 0;
    } else if (!exists) {
        index = 0;
    }

    UINT32 len = 0;
    if (FAILED(strings->GetStringLength(index, &len))) return {};
    std::wstring buf(len + 1, L'\0');
    if (FAILED(strings->GetString(index, buf.data(), len + 1))) return {};
    buf.resize(len);
    return buf;
}

void AppendCollectionFamilies(IDWriteFontCollection* collection, bool is_custom,
                              std::vector<FontFamilyEntry>& out) {
    if (!collection) return;
    const UINT32 count = collection->GetFontFamilyCount();
    for (UINT32 i = 0; i < count; ++i) {
        ComPtr<IDWriteFontFamily> family;
        if (FAILED(collection->GetFontFamily(i, &family)) || !family) continue;

        ComPtr<IDWriteLocalizedStrings> names;
        if (FAILED(family->GetFamilyNames(&names)) || !names) continue;

        std::wstring en = GetLocalizedString(names.Get(), L"en-us");
        std::wstring zh = GetLocalizedString(names.Get(), L"zh-cn");
        if (en.empty()) en = zh;
        if (en.empty()) continue;

        FontFamilyEntry entry;
        entry.canonical_en = WideToUtf8(en);
        entry.display_zh = zh.empty() ? entry.canonical_en : WideToUtf8(zh);
        entry.is_custom_file = is_custom;

        std::string base_label;
        if (entry.display_zh != entry.canonical_en) {
            base_label = entry.display_zh + " (" + entry.canonical_en + ")";
        } else {
            base_label = entry.canonical_en;
        }
        entry.search_label = is_custom ? ("[自定义] " + base_label) : base_label;

        std::set<int> weight_set;
        const UINT32 fcount = family->GetFontCount();
        for (UINT32 j = 0; j < fcount; ++j) {
            ComPtr<IDWriteFont> font;
            if (SUCCEEDED(family->GetFont(j, &font)) && font) {
                weight_set.insert(static_cast<int>(font->GetWeight()));
            }
        }
        entry.weights.assign(weight_set.begin(), weight_set.end());
        out.push_back(std::move(entry));
    }
}

} // namespace

bool EnumerateFonts() {
    std::vector<FontFamilyEntry> next_families;
    std::vector<std::string> next_custom_files;

    ComPtr<IDWriteFactory3> factory;
    HRESULT hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory3),
                                     reinterpret_cast<IUnknown**>(factory.GetAddressOf()));
    if (FAILED(hr) || !factory) {
        log::Errorf("DWriteCreateFactory(IDWriteFactory3) failed: 0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }

    // 1. Scan and enumerate custom font files from plugins/hoi4_vector_font/fonts/
    std::error_code ec;
    if (std::filesystem::exists(paths::FontsDir(), ec)) {
        ComPtr<IDWriteFontSetBuilder> builder;
        const bool can_build = SUCCEEDED(factory->CreateFontSetBuilder(&builder)) && builder;
        size_t added_faces = 0;

        for (const auto& entry : std::filesystem::directory_iterator(paths::FontsDir(), ec)) {
            if (!entry.is_regular_file()) continue;
            std::string ext = entry.path().extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            if (ext != ".ttf" && ext != ".otf" && ext != ".ttc") continue;

            next_custom_files.push_back(WideToUtf8(entry.path().filename().wstring()));

            if (!can_build) continue;
            ComPtr<IDWriteFontFile> file;
            if (FAILED(factory->CreateFontFileReference(entry.path().c_str(), nullptr, &file)) || !file) {
                continue;
            }
            BOOL is_supported = FALSE;
            DWRITE_FONT_FILE_TYPE file_type = DWRITE_FONT_FILE_TYPE_UNKNOWN;
            DWRITE_FONT_FACE_TYPE face_type = DWRITE_FONT_FACE_TYPE_UNKNOWN;
            UINT32 face_count = 0;
            if (FAILED(file->Analyze(&is_supported, &file_type, &face_type, &face_count)) || !is_supported) {
                continue;
            }
            for (UINT32 fi = 0; fi < face_count; ++fi) {
                ComPtr<IDWriteFontFaceReference> ref;
                if (SUCCEEDED(factory->CreateFontFaceReference(
                        entry.path().c_str(), nullptr, fi, DWRITE_FONT_SIMULATIONS_NONE, &ref)) && ref) {
                    if (SUCCEEDED(builder->AddFontFaceReference(ref.Get()))) {
                        ++added_faces;
                    }
                }
            }
        }
        std::sort(next_custom_files.begin(), next_custom_files.end());

        if (can_build && added_faces > 0) {
            ComPtr<IDWriteFontSet> font_set;
            ComPtr<IDWriteFontCollection1> custom_col;
            if (SUCCEEDED(builder->CreateFontSet(&font_set)) && font_set &&
                SUCCEEDED(factory->CreateFontCollectionFromFontSet(font_set.Get(), &custom_col)) && custom_col) {
                AppendCollectionFamilies(custom_col.Get(), true, next_families);
            }
        }
    }

    // 2. Enumerate installed system fonts
    ComPtr<IDWriteFontCollection> sys_collection;
    hr = factory->GetSystemFontCollection(&sys_collection, FALSE);
    if (FAILED(hr) || !sys_collection) {
        log::Errorf("GetSystemFontCollection failed: 0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }
    AppendCollectionFamilies(sys_collection.Get(), false, next_families);

    // Sort: custom fonts first, then Chinese-named system fonts, then alphabetical English.
    std::sort(next_families.begin(), next_families.end(), [](const FontFamilyEntry& a, const FontFamilyEntry& b) {
        if (a.is_custom_file != b.is_custom_file) return a.is_custom_file > b.is_custom_file;
        bool a_zh = (a.display_zh != a.canonical_en);
        bool b_zh = (b.display_zh != b.canonical_en);
        if (a_zh != b_zh) return a_zh > b_zh;
        return a.canonical_en < b.canonical_en;
    });

    g_families = std::move(next_families);
    g_custom_files = std::move(next_custom_files);

    log::Infof("DirectWrite enumerated %zu font families (%zu custom files)",
               g_families.size(), g_custom_files.size());
    return true;
}

const std::vector<FontFamilyEntry>& GetFamilies() {
    return g_families;
}

const std::vector<std::string>& GetCustomFontFiles() {
    return g_custom_files;
}

} // namespace hvf::fonts
