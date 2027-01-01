#include "proxy/xinput_proxy.h"

#include <windows.h>

#include <cstdint>
#include <string>

namespace {

HMODULE g_real_xinput = nullptr;
INIT_ONCE g_init_once = INIT_ONCE_STATIC_INIT;

DWORD WINAPI FallbackReturnDisconnected(void*, void*, void*, void*) {
    return ERROR_DEVICE_NOT_CONNECTED;
}

DWORD WINAPI FallbackReturnZero(void*, void*, void*, void*) {
    return 0;
}

} // namespace

extern "C" {

void* g_orig_ord2 = nullptr;
void* g_orig_ord3 = nullptr;
void* g_orig_ord4 = nullptr;
void* g_orig_ord5 = nullptr;
void* g_orig_ord6 = nullptr;
void* g_orig_ord7 = nullptr;
void* g_orig_ord8 = nullptr;
void* g_orig_ord100 = nullptr;
void* g_orig_ord101 = nullptr;
void* g_orig_ord102 = nullptr;
void* g_orig_ord103 = nullptr;

// Helper invoked from ASM lazy-init path before jumping to g_orig_ordN.
void* HvfResolveXInputOrdinal(UINT ordinal) {
    hvf::proxy::EnsureRealXInputLoaded();
    switch (ordinal) {
        case 2:   return g_orig_ord2;
        case 3:   return g_orig_ord3;
        case 4:   return g_orig_ord4;
        case 5:   return g_orig_ord5;
        case 6:   return g_orig_ord6;
        case 7:   return g_orig_ord7;
        case 8:   return g_orig_ord8;
        case 100: return g_orig_ord100;
        case 101: return g_orig_ord101;
        case 102: return g_orig_ord102;
        case 103: return g_orig_ord103;
        default:  return reinterpret_cast<void*>(&FallbackReturnDisconnected);
    }
}

} // extern "C"

namespace hvf::proxy {

static BOOL CALLBACK InitRealXInputCallback(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t sys_dir[MAX_PATH] = {};
    UINT len = GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH - 20) {
        return TRUE;
    }

    std::wstring dll_path(sys_dir, len);
    if (!dll_path.empty() && dll_path.back() != L'\\') {
        dll_path.push_back(L'\\');
    }
    dll_path += L"xinput1_3.dll";

    g_real_xinput = LoadLibraryW(dll_path.c_str());

    auto resolve = [](UINT ord, void* fallback) -> void* {
        if (g_real_xinput) {
            if (FARPROC p = GetProcAddress(g_real_xinput, MAKEINTRESOURCEA(ord))) {
                return reinterpret_cast<void*>(p);
            }
        }
        return fallback;
    };

    void* fb_disc = reinterpret_cast<void*>(&FallbackReturnDisconnected);
    void* fb_zero = reinterpret_cast<void*>(&FallbackReturnZero);

    InterlockedExchangePointer(&g_orig_ord2,   resolve(2,   fb_disc));
    InterlockedExchangePointer(&g_orig_ord3,   resolve(3,   fb_disc));
    InterlockedExchangePointer(&g_orig_ord4,   resolve(4,   fb_disc));
    InterlockedExchangePointer(&g_orig_ord5,   resolve(5,   fb_zero));
    InterlockedExchangePointer(&g_orig_ord6,   resolve(6,   fb_disc));
    InterlockedExchangePointer(&g_orig_ord7,   resolve(7,   fb_disc));
    InterlockedExchangePointer(&g_orig_ord8,   resolve(8,   fb_disc));
    InterlockedExchangePointer(&g_orig_ord100, resolve(100, fb_disc));
    InterlockedExchangePointer(&g_orig_ord101, resolve(101, fb_disc));
    InterlockedExchangePointer(&g_orig_ord102, resolve(102, fb_disc));
    InterlockedExchangePointer(&g_orig_ord103, resolve(103, fb_disc));

    return TRUE;
}

bool EnsureRealXInputLoaded() {
    InitOnceExecuteOnce(&g_init_once, InitRealXInputCallback, nullptr, nullptr);
    return g_real_xinput != nullptr;
}

} // namespace hvf::proxy
