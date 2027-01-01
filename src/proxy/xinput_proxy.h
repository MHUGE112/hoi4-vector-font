#pragma once

namespace hvf::proxy {

// Ensures System32\xinput1_3.dll is loaded and all ordinal target pointers
// are patched from their lazy-init thunks to the real exports.
// Safe to call from any thread outside DllMain (never call inside DllMain).
bool EnsureRealXInputLoaded();

} // namespace hvf::proxy
