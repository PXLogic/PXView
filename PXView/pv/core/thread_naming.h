// Thread naming helper — P0 of the thread-model refactor.
//
// Names long-lived threads at the OS level so traces, TSan/ASan reports,
// debugger thread lists and crash dumps identify which executor a thread
// belongs to (pxv-capture, pxv-decode-0, pxv-io, ...).
//
// Header-only on purpose: several unit-test targets compile a subset of the
// data-layer .cpp files directly, so a separate thread_naming.cpp would have
// to be added to every one of those source lists. The inline function keeps
// those targets linkable without touching their lists.
//
// Measurement/observability only: no locking, no behaviour change.

#ifndef PXVIEW_CORE_THREAD_NAMING_H
#define PXVIEW_CORE_THREAD_NAMING_H

#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace pv {
namespace core {

/// Set the calling thread's OS-visible name.
/// Linux truncates to 15 bytes (pthread limit); Windows allows longer names.
/// Safe to call from any thread; no-op when the name is empty.
inline void set_current_thread_name(const std::string &name) {
  if (name.empty())
    return;

#if defined(_WIN32)
  // SetThreadDescription is Vista+ but only declared/linked unconditionally
  // from newer SDKs; resolve it dynamically so older toolchains still build
  // and simply skip naming on systems without it.
  using SetDescriptionFn = HRESULT(WINAPI *)(HANDLE, PCWSTR);
  static SetDescriptionFn fn = []() -> SetDescriptionFn {
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    if (!k32)
      return nullptr;
    return reinterpret_cast<SetDescriptionFn>(
        reinterpret_cast<void *>(GetProcAddress(k32, "SetThreadDescription")));
  }();
  if (fn) {
    const int wlen =
        MultiByteToWideChar(CP_UTF8, 0, name.c_str(), -1, nullptr, 0);
    if (wlen > 0) {
      std::wstring w(static_cast<size_t>(wlen), L'\0');
      MultiByteToWideChar(CP_UTF8, 0, name.c_str(), -1, w.data(), wlen);
      fn(GetCurrentThread(), w.c_str());
    }
  }
#elif defined(__APPLE__)
  // macOS: pthread_setname_np only accepts the current thread, max 63 bytes.
  pthread_setname_np(name.substr(0, 63).c_str());
#elif defined(__linux__)
  // Linux: max 16 bytes including NUL; silently truncate.
  pthread_setname_np(pthread_self(), name.substr(0, 15).c_str());
#else
  (void)name;
#endif
}

} // namespace core
} // namespace pv

#endif // PXVIEW_CORE_THREAD_NAMING_H
