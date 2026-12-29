// gowj - the operating system calls the game glue needs.
//
// On Windows this is windows.h. Elsewhere it provides the few calls the shared sources use, by the same
// names, so those sources have no second version.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

#include <rex/ppc.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <csetjmp>

using DWORD = uint32_t;
using ULONGLONG = uint64_t;
union LARGE_INTEGER {
  int64_t QuadPart;
};
struct MEMORY_BASIC_INFORMATION {
  void* BaseAddress;
  size_t RegionSize;
  DWORD State, Protect;
};
constexpr DWORD MEM_COMMIT = 0x1000, MEM_FREE = 0x10000, INFINITE = 0xFFFFFFFF;
constexpr DWORD PAGE_NOACCESS = 1, PAGE_READONLY = 2, PAGE_READWRITE = 4, PAGE_EXECUTE_READ = 0x20,
                PAGE_EXECUTE_READWRITE = 0x40, PAGE_GUARD = 0x100;

// Bit 15 while the key is down, as reported through NoteKeyState.
int16_t GetAsyncKeyState(int virtual_key);
bool QueryPerformanceCounter(LARGE_INTEGER* value);
bool QueryPerformanceFrequency(LARGE_INTEGER* value);
ULONGLONG GetTickCount64();
DWORD GetCurrentThreadId();
void Sleep(DWORD ms);
// As on Windows: 0 when the variable is not set, else its length.
DWORD GetEnvironmentVariableA(const char* name, char* buffer, DWORD size);
size_t VirtualQuery(const void* address, MEMORY_BASIC_INFORMATION* info, size_t size);
int _putenv_s(const char* name, const char* value);

namespace rex::glue::detail {
// Set while the thread runs inside Guarded(); an access violation jumps there.
extern thread_local sigjmp_buf* t_guard;
void InstallGuardHandler();
}  // namespace rex::glue::detail
#endif

namespace rex::glue {

namespace detail {
// A call of its own: the compiler covers calls inside __try, not single memory accesses.
template <typename F>
[[clang::noinline]] void CallGuarded(F& f) {
  f();
}
}  // namespace detail

// Runs f and returns false if it touched memory that is not there. f must not own anything that needs a
// destructor.
template <typename F>
bool Guarded(F&& f) {
#ifdef _WIN32
  __try {
    detail::CallGuarded(f);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
#else
  detail::InstallGuardHandler();
  sigjmp_buf here;
  sigjmp_buf* const outer = detail::t_guard;
  if (sigsetjmp(here, 1)) {
    detail::t_guard = outer;
    return false;
  }
  detail::t_guard = &here;
  detail::CallGuarded(f);
  detail::t_guard = outer;
  return true;
#endif
}

// Makes the game's calls of a system import, such as "__imp__XamContentCreateEx", go to `replacement`.
// Returns the original, or null when it could not be hooked. `original` is set before the first call can
// arrive.
bool HookImport(const char* name, PPCFunc* replacement, PPCFunc** original);

// Folder for caches and learned settings: %LOCALAPPDATA%\GearsOfWarJudgmentPC, or
// $XDG_DATA_HOME/GearsOfWarJudgmentPC.
std::filesystem::path LocalDataDir();
void LowerThreadPriority();
// The input driver reports every key and mouse button here. Windows knows them by itself.
#ifdef _WIN32
inline void NoteKeyState(int, bool) {}
#else
void NoteKeyState(int virtual_key, bool down);
#endif
#ifndef _WIN32
// The primary screen in pixels. False while there is none yet.
bool DesktopMode(uint32_t* width, uint32_t* height, uint32_t* hz);
// Passes SMAA, FSR 1 and its sharpness on to the renderer when they change. Once a frame.
void SyncPictureSettings();
#endif
// The value of an environment variable that holds a path, or an empty path.
std::filesystem::path EnvironmentPath(const char* name);
// A message box on Windows; elsewhere the launcher shows what the game prints.
void ShowMessage(const std::wstring& text, bool warning);

}  // namespace rex::glue
