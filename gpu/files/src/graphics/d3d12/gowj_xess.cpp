// Intel XeSS wrapper for the temporal pipeline. libxess.dll is loaded at run time from the game folder.
#include <rex/graphics/d3d12/gowj_xess.h>

#include <algorithm>
#include <string>

#include <rex/logging.h>

#ifdef GOWJ_HAS_XESS
#include <xess/xess_d3d12.h>
#endif

namespace rex::graphics::d3d12::gowj {

#ifdef GOWJ_HAS_XESS
namespace {
xess_context_handle_t g_context = nullptr;
bool g_tried = false, g_ok = false;
uint32_t g_w = 0, g_h = 0;
int g_quality = -1;
decltype(&xessD3D12CreateContext) g_create = nullptr;
decltype(&xessD3D12Init) g_init = nullptr;
decltype(&xessD3D12Execute) g_execute = nullptr;
decltype(&xessGetVersion) g_version = nullptr;
}  // namespace

bool XessInit(ID3D12Device* device) {
  if (g_tried) return g_ok;
  g_tried = true;
  HMODULE m = nullptr;
  wchar_t home[1024];
  const DWORD n = GetEnvironmentVariableW(L"GOWJ_HOME", home, 1024);
  if (n && n < 1024)
    m = LoadLibraryExW((std::wstring(home) + L"\\libxess.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (!m) m = LoadLibraryW(L"libxess.dll");
  if (!m) {
    REXGPU_WARN("XeSS: libxess.dll not found next to the game");
    return false;
  }
  g_create = reinterpret_cast<decltype(g_create)>(GetProcAddress(m, "xessD3D12CreateContext"));
  g_init = reinterpret_cast<decltype(g_init)>(GetProcAddress(m, "xessD3D12Init"));
  g_execute = reinterpret_cast<decltype(g_execute)>(GetProcAddress(m, "xessD3D12Execute"));
  g_version = reinterpret_cast<decltype(g_version)>(GetProcAddress(m, "xessGetVersion"));
  if (!g_create || !g_init || !g_execute || !g_version) return false;
  const xess_result_t r = g_create(device, &g_context);
  if (r < 0) {
    REXGPU_WARN("XeSS: not usable on this card ({})", int(r));
    return false;
  }
  xess_version_t v = {};
  g_version(&v);
  REXGPU_WARN("XeSS {}.{}.{} ready{}", v.major, v.minor, v.patch,
              r == XESS_RESULT_WARNING_OLD_DRIVER ? " (the graphics driver is old)" : "");
  g_ok = true;
  return true;
}

bool XessEvaluate(ID3D12GraphicsCommandList* list, const XessEval& e) {
  if (!g_ok) return false;
  if (g_w != e.out_w || g_h != e.out_h || g_quality != e.quality) {
    xess_d3d12_init_params_t p = {};
    p.outputResolution = {e.out_w, e.out_h};
    p.qualitySetting = e.quality == 5   ? XESS_QUALITY_SETTING_AA
                       : e.quality == 3 ? XESS_QUALITY_SETTING_ULTRA_PERFORMANCE
                       : e.quality == 0 ? XESS_QUALITY_SETTING_PERFORMANCE
                       : e.quality == 1 ? XESS_QUALITY_SETTING_BALANCED
                                        : XESS_QUALITY_SETTING_QUALITY;
    p.initFlags = XESS_INIT_FLAG_INVERTED_DEPTH | XESS_INIT_FLAG_LDR_INPUT_COLOR;
    const xess_result_t r = g_init(g_context, &p);
    if (r < 0) {
      REXGPU_WARN("XeSS: start failed ({})", int(r));
      return false;
    }
    g_w = e.out_w;
    g_h = e.out_h;
    g_quality = e.quality;
  }
  xess_d3d12_execute_params_t x = {};
  x.pColorTexture = e.color;
  x.pVelocityTexture = e.motion;
  x.pDepthTexture = e.depth;
  x.pOutputTexture = e.output;
  x.jitterOffsetX = std::clamp(e.jitter_x, -0.5f, 0.5f);
  x.jitterOffsetY = std::clamp(e.jitter_y, -0.5f, 0.5f);
  x.exposureScale = 1.0f;
  x.resetHistory = e.reset ? 1 : 0;
  x.inputWidth = e.render_w;
  x.inputHeight = e.render_h;
  const xess_result_t r = g_execute(g_context, list, &x);
  if (r < 0) {
    REXGPU_WARN("XeSS: a frame failed ({})", int(r));
    return false;
  }
  return true;
}

#else

bool XessInit(ID3D12Device*) { return false; }
bool XessEvaluate(ID3D12GraphicsCommandList*, const XessEval&) { return false; }

#endif

}  // namespace rex::graphics::d3d12::gowj
