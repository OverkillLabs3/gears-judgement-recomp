// gowj - persistent D3D12 pipeline library.
//
// Hooks ID3D12Device::CreateGraphicsPipelineState on the shared device vtable and answers
// creates from a pipeline library stored in %LOCALAPPDATA%\GearsOfWarJudgmentPC\cache.
// GOWJ_PSOLIB=0 disables it. Anything unexpected (no library support, a stale file, a fault
// while loading) falls back to a normal create.

#include "gowj_pso_library.h"

#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <rex/logging.h>

namespace {

// ---- persistent pipeline library ----------------------------------------------------
// The driver recompiles large pipelines (several hundred milliseconds each) on every run,
// and the renderer sometimes creates them on its own thread. An ID3D12PipelineLibrary kept
// on disk turns every create after the first-ever one into a load of about a millisecond.
// The key is a hash of the whole description (shader bytes plus fixed-function state,
// field by field so padding cannot leak in); the library validates the match itself, so a
// collision only costs a normal create. The root signature belongs to the key: entries of an earlier version with
// another one answered to the same name, did not match, and could not be replaced, so nothing was ever loaded again.
struct Fnv {
  uint64_t a = 14695981039346656037ull, b = 0x9E3779B97F4A7C15ull;
  void Add(const void* p, size_t n) {
    const uint8_t* q = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) {
      a = (a ^ q[i]) * 1099511628211ull;
      b = (b + q[i] + 0x7F4A7C15ull) * 0xFF51AFD7ED558CCDull;
      b ^= b >> 29;
    }
  }
  void U32(uint32_t v) { Add(&v, 4); }
};

void HashBytecode(Fnv& h, const D3D12_SHADER_BYTECODE& bc) {
  h.U32(uint32_t(bc.BytecodeLength));
  if (bc.pShaderBytecode && bc.BytecodeLength) h.Add(bc.pShaderBytecode, bc.BytecodeLength);
}

std::mutex g_roots_mu;
std::unordered_map<const void*, uint64_t> g_roots;  // hash of the serialized form

bool HashDesc(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, wchar_t* name /*[40]*/) {
  if (d.StreamOutput.NumEntries || d.CachedPSO.CachedBlobSizeInBytes) return false;
  Fnv h;
  h.U32(0x504C4232);  // layout version salt
  if (d.pRootSignature) {
    std::lock_guard lock(g_roots_mu);
    const auto it = g_roots.find(d.pRootSignature);
    if (it == g_roots.end()) return false;
    h.Add(&it->second, sizeof(it->second));
  }
  HashBytecode(h, d.VS);
  HashBytecode(h, d.PS);
  HashBytecode(h, d.DS);
  HashBytecode(h, d.HS);
  HashBytecode(h, d.GS);
  h.U32(d.BlendState.AlphaToCoverageEnable);
  h.U32(d.BlendState.IndependentBlendEnable);
  for (const auto& r : d.BlendState.RenderTarget) {
    h.U32(r.BlendEnable); h.U32(r.LogicOpEnable);
    h.U32(r.SrcBlend); h.U32(r.DestBlend); h.U32(r.BlendOp);
    h.U32(r.SrcBlendAlpha); h.U32(r.DestBlendAlpha); h.U32(r.BlendOpAlpha);
    h.U32(r.LogicOp); h.U32(r.RenderTargetWriteMask);
  }
  h.U32(d.SampleMask);
  const auto& ra = d.RasterizerState;
  h.U32(ra.FillMode); h.U32(ra.CullMode); h.U32(ra.FrontCounterClockwise);
  h.U32(uint32_t(ra.DepthBias)); h.Add(&ra.DepthBiasClamp, 4); h.Add(&ra.SlopeScaledDepthBias, 4);
  h.U32(ra.DepthClipEnable); h.U32(ra.MultisampleEnable); h.U32(ra.AntialiasedLineEnable);
  h.U32(ra.ForcedSampleCount); h.U32(ra.ConservativeRaster);
  const auto& ds = d.DepthStencilState;
  h.U32(ds.DepthEnable); h.U32(ds.DepthWriteMask); h.U32(ds.DepthFunc);
  h.U32(ds.StencilEnable); h.U32(ds.StencilReadMask); h.U32(ds.StencilWriteMask);
  for (const auto* f : {&ds.FrontFace, &ds.BackFace}) {
    h.U32(f->StencilFailOp); h.U32(f->StencilDepthFailOp); h.U32(f->StencilPassOp);
    h.U32(f->StencilFunc);
  }
  h.U32(d.InputLayout.NumElements);
  for (UINT i = 0; i < d.InputLayout.NumElements && d.InputLayout.pInputElementDescs; ++i) {
    const auto& e = d.InputLayout.pInputElementDescs[i];
    if (e.SemanticName) h.Add(e.SemanticName, strlen(e.SemanticName) + 1);
    h.U32(e.SemanticIndex); h.U32(e.Format); h.U32(e.InputSlot);
    h.U32(e.AlignedByteOffset); h.U32(e.InputSlotClass); h.U32(e.InstanceDataStepRate);
  }
  h.U32(d.IBStripCutValue); h.U32(d.PrimitiveTopologyType); h.U32(d.NumRenderTargets);
  for (auto f : d.RTVFormats) h.U32(f);
  h.U32(d.DSVFormat); h.U32(d.SampleDesc.Count); h.U32(d.SampleDesc.Quality);
  h.U32(d.NodeMask); h.U32(d.Flags);
  swprintf(name, 40, L"%016llx%016llx", (unsigned long long)h.a, (unsigned long long)h.b);
  return true;
}

ID3D12PipelineLibrary* g_lib = nullptr;
// Entries of older versions are never asked for again, and the file only grows. Above this size the session starts a new
// library, fed from the old one, so it ends up holding what the game really uses. A full one is a few hundred MB.
constexpr LONGLONG kRenewAbove = 1500ll << 20;
ID3D12PipelineLibrary* g_old_lib = nullptr;
std::vector<char> g_lib_blob;  // must stay alive as long as g_lib (D3D12 requirement)
std::atomic<bool> g_lib_dirty{false};
std::atomic<uint64_t> g_lib_hits{0}, g_lib_misses{0}, g_lib_stored{0};
std::atomic<uint32_t> g_created{0};
using rex::glue::ProgressStep;
std::atomic<ProgressStep> g_step{ProgressStep::kNone};
std::atomic<uint32_t> g_step_done{0}, g_step_total{0};
std::wstring g_lib_path;
bool g_lib_existing = false;
bool g_lib_enabled = true;

std::wstring LibPath() {
  wchar_t base[MAX_PATH]{};
  if (!GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH)) return L"";
  CreateDirectoryW((std::wstring(base) + L"\\GearsOfWarJudgmentPC").c_str(), nullptr);
  const std::wstring dir = std::wstring(base) + L"\\GearsOfWarJudgmentPC\\cache";
  CreateDirectoryW(dir.c_str(), nullptr);
  DeleteFileW((dir + L"\\pso_library.bin").c_str());  // earlier versions, with keys that no longer match
  return dir + L"\\pso_library_2.bin";
}

// Two notes in the cache folder: the version of the shader list that was imported, and the one the library is complete for.
std::wstring StampPath(const wchar_t* name) { return g_lib_path.substr(0, g_lib_path.rfind(L'\\')) + name; }

// Pipelines of the runtime's store that have not been compiled or loaded yet.
int32_t PipelinesLeft() {
  const HMODULE m = GetModuleHandleA("rexgpu-xenos.dll");
  const auto f = reinterpret_cast<int32_t (*)()>(m ? GetProcAddress(m, "gowj_pipelines_left") : nullptr);
  return f ? f() : 0;
}

void LibWriter() {
  SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);  // processor and disk: the game comes first
  // The whole file is written each time, a few hundred MB: right after the wait at the first start, after that at most
  // once a minute, and every four minutes while more is being compiled. (Not during the wait: the driver locks it.)
  ULONGLONG saved = 0;
  bool noted = false;
  const auto note = [&] {  // all of the list is in the file
    noted = true;
    CopyFileW(StampPath(L"\\shaders\\preload.txt").c_str(), StampPath(L"\\pso_library_2.txt").c_str(), FALSE);
  };
  for (uint32_t before = 0;;) {
    Sleep(5000);
    const int32_t left = PipelinesLeft();
    if (left >= 1 << 29 || !g_lib) continue;  // before the first picture
    const uint32_t created = g_created.load();
    const bool quiet = created == before;
    before = created;
    if (!g_lib_dirty.load()) {
      if (left <= 0 && !noted) note();
      continue;
    }
    if (saved && GetTickCount64() - saved < (quiet ? 60000 : 240000)) continue;
    g_lib_dirty = false;
    saved = GetTickCount64();
    const SIZE_T n = g_lib->GetSerializedSize();
    std::vector<char> buf(n);
    if (!n || FAILED(g_lib->Serialize(buf.data(), n))) continue;
    const std::wstring tmp = g_lib_path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) continue;
    DWORD w = 0;
    const bool ok = WriteFile(f, buf.data(), DWORD(n), &w, nullptr) && w == n;
    CloseHandle(f);
    if (!ok || !MoveFileExW(tmp.c_str(), g_lib_path.c_str(), MOVEFILE_REPLACE_EXISTING)) g_lib_dirty = true;
    else if (left <= 0 && !noted) note();
    REXLOG_INFO("PSOLIB saved {} bytes ok={} hits={} misses={} stored={}", n, ok,
                g_lib_hits.load(), g_lib_misses.load(), g_lib_stored.load());
  }
}

// No C++ objects with destructors here: __try needs a plain frame.
HRESULT SafeLoad(ID3D12PipelineLibrary* lib, const wchar_t* name,
                 const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID r, void** out,
                 bool* faulted) {
  __try {
    return lib->LoadGraphicsPipeline(name, desc, r, out);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    *faulted = true;
    return E_FAIL;
  }
}

ID3D12PipelineLibrary* GetLib(ID3D12Device* dev) {
  static std::once_flag once;
  std::call_once(once, [&] {
    ID3D12Device1* d1 = nullptr;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&d1)))) {
      REXLOG_WARN("PSOLIB: device has no ID3D12Device1, library disabled");
      return;
    }
    D3D12_FEATURE_DATA_SHADER_CACHE sc{};
    if (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_CACHE, &sc, sizeof(sc))) ||
        !(sc.SupportFlags & D3D12_SHADER_CACHE_SUPPORT_LIBRARY)) {
      REXLOG_WARN("PSOLIB: driver reports no pipeline-library support, library disabled");
      d1->Release();
      return;
    }
    g_lib_path = LibPath();
    std::vector<char>& blob = g_lib_blob;  // CreatePipelineLibrary keeps pointing into it
    HANDLE f = CreateFileW(g_lib_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
      LARGE_INTEGER sz{};
      if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart < (1ll << 31)) {
        blob.resize(size_t(sz.QuadPart));
        DWORD r = 0;
        if (!ReadFile(f, blob.data(), DWORD(blob.size()), &r, nullptr) || r != blob.size()) {
          blob.clear();
        }
      }
      CloseHandle(f);
    }
    HRESULT hr = d1->CreatePipelineLibrary(blob.empty() ? nullptr : blob.data(), blob.size(),
                                           IID_PPV_ARGS(&g_lib));
    const bool loaded = SUCCEEDED(hr) && !blob.empty();
    if (FAILED(hr) && !blob.empty()) {  // stale blob (driver/adapter change): start empty
      REXLOG_WARN("PSOLIB: stored library rejected hr={:08x}, starting empty",
                  static_cast<uint32_t>(hr));
      hr = d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&g_lib));
    }
    if (loaded && blob.size() > size_t(kRenewAbove)) {
      ID3D12PipelineLibrary* fresh = nullptr;
      if (SUCCEEDED(d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&fresh)))) {
        g_old_lib = g_lib;
        g_lib = fresh;
        REXLOG_INFO("PSOLIB: renewing a library of {} bytes", blob.size());
      }
    }
    d1->Release();
#ifdef GOWJ_DEV_TOOLS
    if (std::getenv("GOWJ_NO_DRIVER_CACHE")) {  // a real first start; needs Windows' developer mode
      ID3D12Device9* d9 = nullptr;
      HRESULT off = dev->QueryInterface(IID_PPV_ARGS(&d9));
      if (d9) {
        off = d9->ShaderCacheControl(D3D12_SHADER_CACHE_KIND_FLAG_IMPLICIT_D3D_CACHE_FOR_DRIVER | D3D12_SHADER_CACHE_KIND_FLAG_IMPLICIT_DRIVER_MANAGED,
                                     D3D12_SHADER_CACHE_CONTROL_FLAG_DISABLE);
        d9->Release();
      }
      REXLOG_INFO("PSOLIB: driver cache off {:08x}", uint32_t(off));
    }
#endif
    REXLOG_INFO("PSOLIB ready hr={:08x} loaded_existing={} file_bytes={}",
                static_cast<uint32_t>(hr), loaded, blob.size());
    if (SUCCEEDED(hr)) {
      g_lib_existing = loaded && !g_old_lib;
      std::thread(LibWriter).detach();
    } else {
      g_lib = nullptr;
    }
  });
  return g_lib;
}


using PsoFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*,
                                          REFIID, void**);
PsoFn g_pso;

using RootFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
RootFn g_root;

HRESULT STDMETHODCALLTYPE HookRoot(ID3D12Device* d, UINT node, const void* blob, SIZE_T size, REFIID r, void** out) {
  const HRESULT hr = g_root(d, node, blob, size, r, out);
  if (SUCCEEDED(hr) && out && *out && r == __uuidof(ID3D12RootSignature)) {
    Fnv h;
    h.Add(blob, size);
    std::lock_guard lock(g_roots_mu);
    g_roots[*out] = h.a;
  }
  return hr;
}

// ---- the wait after an update --------------------------------------------------------
// With a new version, driver or card every known pipeline is compiled before the first picture, for up to a minute,
// while the game's own window neither draws nor answers. A small window of its own says so.

std::atomic<bool> g_play_now{false};  // the player does not want to wait: the rest is compiled during play

struct Progress {
  ProgressStep step = ProgressStep::kCompiling;
  uint32_t done = 0, total = 1;
  int minutes = -1;  // left, or -1
};

void PaintProgress(HDC to, const RECT& area, const Progress& p) {
  const int w = area.right, h = area.bottom;
  HDC dc = CreateCompatibleDC(to);
  HBITMAP bitmap = CreateCompatibleBitmap(to, w, h);
  HGDIOBJ old = SelectObject(dc, bitmap);
  const auto fill = [&](RECT r, COLORREF c) {
    HBRUSH b = CreateSolidBrush(c);
    FillRect(dc, &r, b);
    DeleteObject(b);
  };
  fill(area, RGB(17, 17, 20));
  fill({0, 0, h / 40, h}, RGB(237, 43, 56));
  SetBkMode(dc, TRANSPARENT);
  const int left = w / 14;
  const auto text = [&](const wchar_t* t, int top, int size, COLORREF c) {
    HFONT font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Bahnschrift");
    HGDIOBJ before = SelectObject(dc, font);
    SetTextColor(dc, c);
    RECT r{left, top, w - left, h};
    DrawTextW(dc, t, -1, &r, DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(dc, before);
    DeleteObject(font);
  };
  text(L"PREPARING THE GRAPHICS", h * 10 / 100, h * 14 / 100, RGB(242, 242, 245));
  text(p.step == ProgressStep::kReading ? L"Reading the shaders from your game files."
                                        : L"So that nothing has to be compiled while you play. Only at the first start, after an update or with a new driver or card.",
       h * 29 / 100, h * 8 / 100, RGB(140, 148, 160));
  const RECT bar{left, h * 58 / 100, w - left, h * 62 / 100};
  fill(bar, RGB(50, 50, 56));
  fill({bar.left, bar.top, bar.left + LONG(int64_t(bar.right - bar.left) * p.done / p.total), bar.bottom}, RGB(237, 43, 56));
  wchar_t count[64];
  if (p.minutes > 0) swprintf(count, 64, L"%u of %u, about %d min left", p.done, p.total, p.minutes);
  else swprintf(count, 64, L"%u of %u", p.done, p.total);
  text(count, h * 66 / 100, h * 8 / 100, RGB(242, 242, 245));
  if (p.step == ProgressStep::kCompiling) text(L"Esc or a click: play now. The rest is compiled while you play.", h * 81 / 100, h * 8 / 100, RGB(140, 148, 160));
#ifdef GOWJ_DEV_TOOLS
  if (const char* file = std::getenv("GOWJ_PROGRESS_BMP")) {  // tests run on a hidden desktop
    std::vector<uint32_t> px(size_t(w) * h);
    BITMAPINFO bi{{sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB}};
    GetDIBits(dc, bitmap, 0, h, px.data(), &bi, DIB_RGB_COLORS);
    if (std::FILE* f = std::fopen(file, "wb")) {
      BITMAPFILEHEADER fh{0x4D42, DWORD(54 + px.size() * 4), 0, 0, 54};
      std::fwrite(&fh, 14, 1, f);
      std::fwrite(&bi.bmiHeader, 40, 1, f);
      std::fwrite(px.data(), 4, px.size(), f);
      std::fclose(f);
    }
  }
#endif
  BitBlt(to, 0, 0, w, h, dc, 0, 0, SRCCOPY);
  SelectObject(dc, old);
  DeleteObject(bitmap);
  DeleteDC(dc);
}

LRESULT CALLBACK ProgressProc(HWND window, UINT message, WPARAM w, LPARAM l) {
  if (message == WM_LBUTTONDOWN) g_play_now = true;
  if (message == WM_PAINT) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(window, &ps);
    RECT area;
    GetClientRect(window, &area);
    PaintProgress(dc, area, *reinterpret_cast<const Progress*>(GetWindowLongPtrW(window, GWLP_USERDATA)));
    EndPaint(window, &ps);
    return 0;
  }
  return DefWindowProcW(window, message, w, l);
}

void WatchFirstStart() {
  const ULONGLONG begin = GetTickCount64();
  uint32_t (*total)() = nullptr;
  void (*skip)() = nullptr;
  const auto waiting = [&] {
    if (!total) {
      if (HMODULE m = GetModuleHandleA("rexgpu-xenos.dll")) {
        total = reinterpret_cast<uint32_t (*)()>(GetProcAddress(m, "gowj_pipelines_total"));
        skip = reinterpret_cast<void (*)()>(GetProcAddress(m, "gowj_pipelines_skip"));
      }
    }
    return g_step.load() != ProgressStep::kNone || (total && total());
  };
  while (!waiting()) {
    if (GetTickCount64() - begin > 60000) return;
    Sleep(50);
  }
  uint32_t from = g_created.load();
  if (g_step.load() == ProgressStep::kNone) Sleep(1200);  // a normal start is through by now
  if (!waiting()) return;
  SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  const HMONITOR monitor = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO info{sizeof(info)};
  GetMonitorInfoW(monitor, &info);
  const int high = info.rcMonitor.bottom - info.rcMonitor.top, h = high / 5, w = h * 3;
  WNDCLASSW c{};
  c.lpfnWndProc = ProgressProc;
  c.hInstance = GetModuleHandleW(nullptr);
  c.hCursor = LoadCursorW(nullptr, reinterpret_cast<const wchar_t*>(IDC_ARROW));
  c.lpszClassName = L"gowj_progress";
  RegisterClassW(&c);
  Progress p;
  HWND window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, c.lpszClassName, L"Preparing the graphics", WS_POPUP,
                                (info.rcMonitor.left + info.rcMonitor.right - w) / 2, (info.rcMonitor.top + info.rcMonitor.bottom - h) / 2, w, h,
                                nullptr, nullptr, c.hInstance, nullptr);
  if (!window) return;
  SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&p));
  REXLOG_INFO("PSOLIB: showing the progress");
  ULONGLONG compiling = 0, idle = 0;
  bool shown = false, skipped = false;
  while (!idle || GetTickCount64() - idle < 3000) {  // the reading is followed by the compiling after a moment
    const uint32_t all = total ? total() : 0;
    if (all && !compiling) {
      compiling = GetTickCount64();
      from = std::min(from, g_created.load());
    }
    if (!waiting()) {
      if (compiling) break;
      if (!idle) idle = GetTickCount64();
    } else {
      idle = 0;
    }
    p.step = all ? ProgressStep::kCompiling : ProgressStep::kReading;
    p.total = std::max(1u, all ? all : g_step_total.load());
    p.done = std::min(all ? g_created.load() - from : g_step_done.load(), p.total);
    p.minutes = -1;
    if (const ULONGLONG t = compiling ? GetTickCount64() - compiling : 0; t > 8000 && p.done > 50)
      p.minutes = int((double(t) * (p.total - p.done) / p.done + 30000) / 60000);
    InvalidateRect(window, nullptr, FALSE);
    if (!shown) ShowWindow(window, SW_SHOWNOACTIVATE);
    shown = true;
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
    if (all && !skipped) {
      DWORD front = 0;
      GetWindowThreadProcessId(GetForegroundWindow(), &front);
      if (front == GetCurrentProcessId() && (GetAsyncKeyState(VK_ESCAPE) & 0x8000)) g_play_now = true;
#ifdef GOWJ_DEV_TOOLS
      if (const char* after = std::getenv("GOWJ_PLAY_NOW"); after && p.done > uint32_t(std::atoi(after))) g_play_now = true;
#endif
      if (g_play_now && skip) {
        skipped = true;
        skip();
        REXLOG_INFO("PSOLIB: the player starts with {} of {} compiled", p.done, p.total);
      }
    }
    Sleep(100);
  }
  DestroyWindow(window);
  REXLOG_INFO("PSOLIB: ready after {} s", (GetTickCount64() - begin) / 1000);
}

HRESULT STDMETHODCALLTYPE HookPso(ID3D12Device* d, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
                                  REFIID r, void** out) {
  HRESULT hr = E_FAIL;
  bool from_lib = false;
  wchar_t name[40];
  ID3D12PipelineLibrary* lib =
      (g_lib_enabled && desc && out && r == __uuidof(ID3D12PipelineState)) ? GetLib(d) : nullptr;
  const bool keyed = lib && HashDesc(*desc, name);
  if (keyed) {
    bool faulted = false;
#ifdef GOWJ_DEV_TOOLS
    LARGE_INTEGER t0, t1, tf;
    QueryPerformanceCounter(&t0);
#endif
    hr = SafeLoad(lib, name, desc, r, out, &faulted);
#ifdef GOWJ_DEV_TOOLS
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&tf);
    if (SUCCEEDED(hr)) {  // how long one takes to fetch
      static std::mutex m;
      static std::vector<float> ms;
      std::lock_guard<std::mutex> l(m);
      ms.push_back(float(double(t1.QuadPart - t0.QuadPart) * 1000 / tf.QuadPart));
      if (ms.size() == 500) {
        std::sort(ms.begin(), ms.end());
        REXLOG_INFO("PSOLIB: fetching one takes {:.2f} ms, 90% under {:.2f}, 99% under {:.2f}, most {:.2f}", ms[250], ms[450], ms[495], ms[499]);
        ms.clear();
      }
    }
#endif
    if (faulted) {
      g_lib_enabled = false;  // never touch the library again this session
      REXLOG_WARN("PSOLIB: LoadGraphicsPipeline faulted, library disabled for this session");
    }
    if (FAILED(hr) && !faulted && g_old_lib) {
      hr = SafeLoad(g_old_lib, name, desc, r, out, &faulted);
      if (SUCCEEDED(hr) && SUCCEEDED(lib->StorePipeline(name, static_cast<ID3D12PipelineState*>(*out)))) {
        g_lib_stored.fetch_add(1, std::memory_order_relaxed);
        g_lib_dirty = true;
      }
      if (faulted) g_old_lib = nullptr;
    }
    from_lib = SUCCEEDED(hr);
    (from_lib ? g_lib_hits : g_lib_misses).fetch_add(1, std::memory_order_relaxed);
  }
  if (!from_lib) {
    hr = g_pso(d, desc, r, out);
    if (keyed && SUCCEEDED(hr) && *out &&
        SUCCEEDED(lib->StorePipeline(name, static_cast<ID3D12PipelineState*>(*out)))) {
      g_lib_stored.fetch_add(1, std::memory_order_relaxed);
      g_lib_dirty = true;
    }
  }
  g_created.fetch_add(1, std::memory_order_relaxed);
#ifdef GOWJ_DEV_TOOLS
  static const char* slow = std::getenv("GOWJ_PSO_SLOW");
  if (slow) Sleep(DWORD(std::atoi(slow)));
#endif
  return hr;
}

bool PatchSlot(void** vtable, size_t index, void* hook, void** orig) {
  DWORD old = 0;
  if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_READWRITE, &old)) return false;
  *orig = vtable[index];
  vtable[index] = hook;
  VirtualProtect(&vtable[index], sizeof(void*), old, &old);
  return true;
}

}  // namespace

namespace rex::glue {

void StartWithStoredPipelines() {
  if (!g_lib_existing) return;
  std::string note[2];
  for (int i = 0; i < 2; ++i) {
    if (std::FILE* f = _wfopen(StampPath(i ? L"\\pso_library_2.txt" : L"\\shaders\\preload.txt").c_str(), L"rb")) {
      char text[32]{};
      note[i].assign(text, std::fread(text, 1, sizeof text, f));
      std::fclose(f);
    }
  }
  if (note[0].empty() || note[0] != note[1]) return;
  const HMODULE m = GetModuleHandleA("rexgpu-xenos.dll");
  const auto on_disk = reinterpret_cast<void (*)()>(m ? GetProcAddress(m, "gowj_pipelines_on_disk") : nullptr);
  if (!on_disk) return;
  on_disk();
  REXLOG_INFO("PSOLIB: everything is stored, no need to wait");
}

void SetProgress(ProgressStep step, uint32_t done, uint32_t total) {
  g_step_done = done;
  g_step_total = total;
  g_step = step;
}

void InstallPsoLibrary() {
  static bool done = false;
  if (done) return;
  done = true;
  char buf[8]{};
  if (GetEnvironmentVariableA("GOWJ_PSOLIB", buf, sizeof(buf)) && buf[0] == '0') {
    g_lib_enabled = false;
    return;
  }
  HMODULE d3d12 = LoadLibraryA("d3d12.dll");
  auto create = d3d12 ? reinterpret_cast<HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID,
                                                          void**)>(
                            GetProcAddress(d3d12, "D3D12CreateDevice"))
                      : nullptr;
  ID3D12Device* device = nullptr;
  if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
    REXLOG_WARN("PSOLIB: throwaway device failed, library not installed");
    return;
  }
  // The device vtable is shared by every device of this implementation, so patching it through
  // a throwaway device also covers the one the runtime creates. Slot 10 is
  // CreateGraphicsPipelineState.
  void** vt = *reinterpret_cast<void***>(device);
  const bool ok = PatchSlot(vt, 10, reinterpret_cast<void*>(&HookPso),
                            reinterpret_cast<void**>(&g_pso));
  // Slot 16 is CreateRootSignature.
  const bool roots = PatchSlot(vt, 16, reinterpret_cast<void*>(&HookRoot), reinterpret_cast<void**>(&g_root));
  device->Release();
  REXLOG_INFO("PSOLIB hook installed={} {}", ok, roots);
  DisableProcessWindowsGhosting();  // the game's window does not answer during the wait; it must not turn white
  std::thread(WatchFirstStart).detach();
}

}  // namespace rex::glue
