// gowj - ReXGlue Recompiled Project (see gowj_platform.h)

#include "gowj_platform.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>

#include <rex/logging.h>

#ifdef _WIN32

namespace {

// rexruntime.dll exports each import as a `jmp <body>` thunk of 16 bytes.
PPCFunc* ThunkBody(const uint8_t* thunk) {
  int32_t rel = 0;
  if (thunk[0] == 0xE9) {
    std::memcpy(&rel, thunk + 1, 4);
    return reinterpret_cast<PPCFunc*>(const_cast<uint8_t*>(thunk) + 5 + rel);
  }
  if (thunk[0] != 0xFF || thunk[1] != 0x25) return nullptr;
  std::memcpy(&rel, thunk + 2, 4);
  void* target = nullptr;
  if (!rex::glue::Guarded([&] { std::memcpy(&target, thunk + 6 + rel, 8); })) return nullptr;
  return reinterpret_cast<PPCFunc*>(target);
}

}  // namespace

namespace rex::glue {

bool HookImport(const char* name, PPCFunc* replacement, PPCFunc** original) {
  constexpr size_t kThunkSize = 16;
  const HMODULE runtime = GetModuleHandleA("rexruntime.dll");
  auto* thunk = runtime ? reinterpret_cast<uint8_t*>(GetProcAddress(runtime, name)) : nullptr;
  if (!thunk) {
    REXLOG_WARN("hook: {} is not exported by the runtime", name);
    return false;
  }
  PPCFunc* const body = ThunkBody(thunk);
  if (!body) {
    REXLOG_WARN("hook: {} is not a jmp thunk", name);
    return false;
  }
  if (original) *original = body;
  DWORD old = 0;
  if (!VirtualProtect(thunk, kThunkSize, PAGE_EXECUTE_READWRITE, &old)) {
    REXLOG_WARN("hook: {} unprotect failed ({})", name, GetLastError());
    return false;
  }
  // FF 25 00000000 imm64 -> jmp qword ptr [rip+0]; 14 bytes in a 16 byte slot.
  thunk[0] = 0xFF;
  thunk[1] = 0x25;
  std::memset(thunk + 2, 0, 4);
  std::memcpy(thunk + 6, &replacement, 8);
  VirtualProtect(thunk, kThunkSize, old, &old);
  FlushInstructionCache(GetCurrentProcess(), thunk, kThunkSize);
  return true;
}

std::filesystem::path LocalDataDir() {
  wchar_t base[MAX_PATH]{};
  if (!GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH)) return {};
  return std::filesystem::path(base) / L"GearsOfWarJudgmentPC";
}

void LowerThreadPriority() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST); }

std::filesystem::path EnvironmentPath(const char* name) {
  const std::wstring wide(name, name + std::strlen(name));
  wchar_t value[MAX_PATH * 2];
  const DWORD n = GetEnvironmentVariableW(wide.c_str(), value, MAX_PATH * 2);
  return n && n < MAX_PATH * 2 ? std::filesystem::path(value) : std::filesystem::path();
}

void ShowMessage(const std::wstring& text, bool warning) {
  MessageBoxW(nullptr, text.c_str(), L"Gears of War: Judgment", MB_OK | (warning ? MB_ICONWARNING : MB_ICONINFORMATION));
}

}  // namespace rex::glue

#else

#include <dlfcn.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#else
#include <sys/syscall.h>
#endif

// ---- imports -------------------------------------------------------------------------------------------
// The generated code calls an import by its symbol. A definition in the program comes before the one in the
// runtime library, so the calls land here, and the original is found behind it.

namespace {

struct Import {
  const char* name;
  std::atomic<PPCFunc*>* hook;
  PPCFunc* (*original)();
};
std::vector<Import>& Imports() {
  static std::vector<Import> list;
  return list;
}
PPCFunc* FindOriginal(const char* name) {
  void* f = dlsym(RTLD_NEXT, name);
  if (!f) {
    std::fprintf(stderr, "gowj: the runtime does not export %s\n", name);
    std::abort();
  }
  return reinterpret_cast<PPCFunc*>(f);
}

}  // namespace

#define GOWJ_IMPORT(Name)                                                                     \
  static std::atomic<PPCFunc*> g_hook_##Name{nullptr};                                        \
  static PPCFunc* Original_##Name() {                                                         \
    static PPCFunc* const f = FindOriginal(#Name);                                            \
    return f;                                                                                 \
  }                                                                                           \
  static const bool g_listed_##Name = [] {                                                    \
    Imports().push_back({#Name, &g_hook_##Name, &Original_##Name});                           \
    return true;                                                                              \
  }();                                                                                        \
  extern "C" void Name(PPCContext& ctx, uint8_t* base) {                                      \
    PPCFunc* const hook = g_hook_##Name.load(std::memory_order_acquire);                      \
    (hook ? hook : Original_##Name())(ctx, base);                                             \
  }

GOWJ_IMPORT(__imp__XamContentCreateEx)
GOWJ_IMPORT(__imp__XamContentDelete)
GOWJ_IMPORT(__imp__XamContentGetCreator)
GOWJ_IMPORT(__imp__XamContentGetDeviceData)
GOWJ_IMPORT(__imp__XamContentGetDeviceState)
GOWJ_IMPORT(__imp__XamContentCreateEnumerator)
GOWJ_IMPORT(__imp__XamContentGetLicenseMask)
GOWJ_IMPORT(__imp__XamContentClose)
GOWJ_IMPORT(__imp__XamShowDirtyDiscErrorUI)
GOWJ_IMPORT(__imp__XamInputGetState)
GOWJ_IMPORT(__imp__XamInputSetState)
GOWJ_IMPORT(__imp__XamInputGetCapabilities)
GOWJ_IMPORT(__imp__NtCreateFile)
GOWJ_IMPORT(__imp__NtOpenFile)
GOWJ_IMPORT(__imp__NtReadFile)
GOWJ_IMPORT(__imp__NtWriteFile)
GOWJ_IMPORT(__imp__NtSetInformationFile)
GOWJ_IMPORT(__imp__NtClose)
GOWJ_IMPORT(__imp__NtQueryInformationFile)
GOWJ_IMPORT(__imp__NtQueryFullAttributesFile)
GOWJ_IMPORT(__imp__NtQueryDirectoryFile)
GOWJ_IMPORT(__imp__NtWriteFileGather)
GOWJ_IMPORT(__imp__NtFlushBuffersFile)
GOWJ_IMPORT(__imp__XeKeysConsolePrivateKeySign)
GOWJ_IMPORT(__imp__XeKeysConsoleSignatureVerification)
GOWJ_IMPORT(__imp__XamGetOverlappedResult)
GOWJ_IMPORT(__imp__XamUserReadProfileSettings)
GOWJ_IMPORT(__imp__XamUserWriteProfileSettings)

// ---- system calls ----------------------------------------------------------------------------------------

static std::atomic<bool> g_keys_down[256];

int16_t GetAsyncKeyState(int virtual_key) {
  return virtual_key >= 0 && virtual_key < 256 && g_keys_down[virtual_key].load(std::memory_order_relaxed) ? int16_t(0x8000) : int16_t(0);
}

bool QueryPerformanceCounter(LARGE_INTEGER* value) {
  value->QuadPart = std::chrono::steady_clock::now().time_since_epoch() / std::chrono::nanoseconds(100);
  return true;
}
bool QueryPerformanceFrequency(LARGE_INTEGER* value) {
  value->QuadPart = 10000000;
  return true;
}
ULONGLONG GetTickCount64() {
  return ULONGLONG(std::chrono::steady_clock::now().time_since_epoch() / std::chrono::milliseconds(1));
}
DWORD GetCurrentThreadId() {
#ifdef __APPLE__
  uint64_t id = 0;
  pthread_threadid_np(nullptr, &id);
  return DWORD(id);
#else
  return DWORD(syscall(SYS_gettid));
#endif
}
void Sleep(DWORD ms) {
  if (ms == INFINITE) {
    for (;;) pause();
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}
DWORD GetEnvironmentVariableA(const char* name, char* buffer, DWORD size) {
  const char* value = std::getenv(name);
  if (!value) return 0;
  const size_t length = std::strlen(value);
  if (buffer && size > length) std::memcpy(buffer, value, length + 1);
  return DWORD(length);
}
int _putenv_s(const char* name, const char* value) { return *value ? setenv(name, value, 1) : unsetenv(name); }

#ifdef __APPLE__
size_t VirtualQuery(const void* address, MEMORY_BASIC_INFORMATION* info, size_t) {
  const auto wanted = reinterpret_cast<mach_vm_address_t>(address);
  mach_vm_address_t start = wanted;
  mach_vm_size_t size = 0;
  vm_region_basic_info_data_64_t region{};
  mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
  mach_port_t object = MACH_PORT_NULL;
  if (mach_vm_region(mach_task_self(), &start, &size, VM_REGION_BASIC_INFO_64,
                     reinterpret_cast<vm_region_info_t>(&region), &count, &object) != KERN_SUCCESS) {
    return 0;
  }
  if (start > wanted) {
    *info = {const_cast<void*>(address), size_t(start - wanted), MEM_FREE, PAGE_NOACCESS};
    return sizeof(*info);
  }
  const bool read = region.protection & VM_PROT_READ, write = region.protection & VM_PROT_WRITE;
  // Pages nobody has written are reported as free, as on Linux below: a search that reads them would create them.
  static const uintptr_t page = uintptr_t(getpagesize());
  static thread_local char present[16384];
  const uintptr_t from = uintptr_t(wanted) & ~(page - 1);
  const size_t pages = std::min<size_t>(sizeof(present), (start + size - from) / page);
  size_t run = pages;
  bool exists = true;
  if (read && mincore(reinterpret_cast<void*>(from), pages * page, present) == 0) {
    const auto written = [](char state) { return (state & (MINCORE_INCORE | MINCORE_PAGED_OUT)) != 0; };
    exists = written(present[0]);
    run = 1;
    while (run < pages && written(present[run]) == exists) ++run;
  }
  *info = {reinterpret_cast<void*>(from), run * page, exists ? MEM_COMMIT : MEM_FREE,
           write ? PAGE_READWRITE : read ? PAGE_READONLY : PAGE_NOACCESS};
  return sizeof(*info);
}
#else
namespace {
struct Region {
  uintptr_t begin, end;
  char read, write;
};
}  // namespace

size_t VirtualQuery(const void* address, MEMORY_BASIC_INFORMATION* info, size_t) {
  // Walking all of guest memory asks thousands of times, so the list is kept for a moment.
  static thread_local std::vector<Region> regions;
  static thread_local ULONGLONG read_at = 0;
  const ULONGLONG now = GetTickCount64();
  if (regions.empty() || now - read_at > 50) {
    regions.clear();
    read_at = now;
    std::FILE* maps = std::fopen("/proc/self/maps", "r");
    if (!maps) return 0;
    char line[512];
    while (std::fgets(line, sizeof(line), maps)) {
      unsigned long begin = 0, end = 0;
      char read = 0, write = 0;
      if (std::sscanf(line, "%lx-%lx %c%c", &begin, &end, &read, &write) == 4) regions.push_back({begin, end, read, write});
    }
    std::fclose(maps);
  }
  const auto wanted = reinterpret_cast<uintptr_t>(address);
  for (const Region& r : regions) {
    if (r.end <= wanted) continue;
    if (r.begin > wanted) {
      *info = {const_cast<void*>(address), r.begin - wanted, MEM_FREE, PAGE_NOACCESS};
      return sizeof(*info);
    }
    // The runtime maps all of guest memory at once. A page nobody has written does not exist yet, and reading it
    // would create it: a search through guest memory would fill the RAM. Such pages are reported as free.
    static const uintptr_t page = uintptr_t(sysconf(_SC_PAGESIZE));
    static thread_local unsigned char present[16384];
    const uintptr_t from = wanted & ~(page - 1);
    const size_t pages = std::min<size_t>(sizeof(present), (r.end - from) / page);
    size_t run = pages;
    bool exists = true;
    if (r.read == 'r' && mincore(reinterpret_cast<void*>(from), pages * page, present) == 0) {
      exists = present[0] & 1;
      run = 1;
      while (run < pages && bool(present[run] & 1) == exists) ++run;
    }
    *info = {reinterpret_cast<void*>(from), run * page, exists ? MEM_COMMIT : MEM_FREE,
             r.write == 'w' ? PAGE_READWRITE : r.read == 'r' ? PAGE_READONLY : PAGE_NOACCESS};
    return sizeof(*info);
  }
  return 0;
}
#endif

namespace rex::glue {

namespace detail {

thread_local sigjmp_buf* t_guard = nullptr;
static struct sigaction g_before_segv, g_before_bus;

static void OnFault(int signal, siginfo_t* info, void* context) {
  if (t_guard) siglongjmp(*t_guard, 1);
  const struct sigaction& before = signal == SIGBUS ? g_before_bus : g_before_segv;
  if (before.sa_flags & SA_SIGINFO) return before.sa_sigaction(signal, info, context);
  if (before.sa_handler != SIG_DFL && before.sa_handler != SIG_IGN) return before.sa_handler(signal);
  ::signal(signal, SIG_DFL);  // the fault repeats and ends the program with a core dump
}

// Installed on first use, which is after the runtime put its own handler in place.
void InstallGuardHandler() {
  static std::once_flag once;
  std::call_once(once, [] {
    struct sigaction action {};
    action.sa_sigaction = &OnFault;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigaction(SIGSEGV, &action, &g_before_segv);
    sigaction(SIGBUS, &action, &g_before_bus);
  });
}

}  // namespace detail

bool HookImport(const char* name, PPCFunc* replacement, PPCFunc** original) {
  for (const Import& i : Imports()) {
    if (std::strcmp(i.name, name) != 0) continue;
    if (original) *original = i.original();
    i.hook->store(replacement, std::memory_order_release);
    return true;
  }
  REXLOG_WARN("hook: {} is not in the list of gowj_platform.cpp", name);
  return false;
}

std::filesystem::path LocalDataDir() {
  if (const char* data = std::getenv("XDG_DATA_HOME"); data && *data) return std::filesystem::path(data) / "GearsOfWarJudgmentPC";
  const char* home = std::getenv("HOME");
  if (!home) return {};
#ifdef __APPLE__
  return std::filesystem::path(home) / "Library/Application Support/GearsOfWarJudgmentPC";
#else
  return std::filesystem::path(home) / ".local/share/GearsOfWarJudgmentPC";
#endif
}

std::filesystem::path EnvironmentPath(const char* name) {
  const char* value = std::getenv(name);
  return value ? std::filesystem::path(value) : std::filesystem::path();
}

void NoteKeyState(int virtual_key, bool down) {
  if (virtual_key >= 0 && virtual_key < 256) g_keys_down[virtual_key].store(down, std::memory_order_relaxed);
}

void ShowMessage(const std::wstring& text, bool) { std::fprintf(stderr, "%s\n", std::filesystem::path(text).string().c_str()); }

void LowerThreadPriority() {
#ifndef __APPLE__
  setpriority(PRIO_PROCESS, id_t(syscall(SYS_gettid)), 19);
#endif
}

}  // namespace rex::glue

#endif
