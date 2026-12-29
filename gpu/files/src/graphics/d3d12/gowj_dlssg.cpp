// DLSS frame generation. See gowj_dlssg.h.
#include <rex/graphics/d3d12/gowj_dlssg.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>

#include <rex/graphics/d3d12/gowj_dlss.h>
#include <rex/logging.h>

#ifdef GOWJ_HAS_DLSS
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssg.h>
#include <nvsdk_ngx_helpers.h>
#include <nvsdk_ngx_helpers_dlssg_d3d.h>
#include <nvsdk_ngx_params.h>
#endif

namespace rex::graphics::d3d12::gowj {

#ifdef GOWJ_HAS_DLSS
namespace {
NVSDK_NGX_Parameter* g_parameters = nullptr;
NVSDK_NGX_Handle* g_feature = nullptr;
uint32_t g_w = 0, g_h = 0, g_rw = 0, g_rh = 0;
uint64_t g_id = 0;
}  // namespace

int DlssgStart(ID3D12Device* device) {
  // Without the library the driver still calls the feature available, and then the first picture fails.
  wchar_t home[1024] = {};
  const DWORD length = GetEnvironmentVariableW(L"GOWJ_HOME", home, 1024);
  std::error_code ec;
  if (!std::filesystem::exists("nvngx_dlssg.dll", ec) &&
      !(length && length < 1024 && std::filesystem::exists(std::filesystem::path(home) / L"nvngx_dlssg.dll", ec))) {
    REXGPU_WARN("DLSS frame generation: nvngx_dlssg.dll is missing");
    return 0;
  }
  std::lock_guard ngx(NgxMutex());
  if (!DlssInit(device)) return 0;
  NVSDK_NGX_Parameter* caps = nullptr;
  if (NVSDK_NGX_FAILED(NVSDK_NGX_D3D12_GetCapabilityParameters(&caps))) return 0;
  int available = 0, driver = 0, why = 0;
  unsigned most = 0;
  NVSDK_NGX_Parameter_GetI(caps, NVSDK_NGX_Parameter_FrameGeneration_Available, &available);
  NVSDK_NGX_Parameter_GetI(caps, NVSDK_NGX_Parameter_FrameGeneration_NeedsUpdatedDriver, &driver);
  NVSDK_NGX_Parameter_GetI(caps, NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult, &why);
  NVSDK_NGX_Parameter_GetUI(caps, NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &most);
  NVSDK_NGX_D3D12_DestroyParameters(caps);
  REXGPU_WARN("DLSS frame generation: available {}, up to {} between two frames (needs a newer driver: {}, 0x{:08X})", available,
              most, driver, uint32_t(why));
  if (!available || NVSDK_NGX_FAILED(NVSDK_NGX_D3D12_AllocateParameters(&g_parameters))) return 0;
  return std::max(1, int(most));
}

bool DlssgMake(ID3D12GraphicsCommandList* list, const FrameGenFrame& frame, ID3D12Resource* picture, ID3D12Resource* hudless,
               ID3D12Resource* out, bool hdr, int index, int count) {
  const D3D12_RESOURCE_DESC d = picture->GetDesc();
  std::lock_guard ngx(NgxMutex());
  if (!g_feature || g_w != d.Width || g_h != d.Height || g_rw != frame.in.render_w || g_rh != frame.in.render_h) {
    if (g_feature) NVSDK_NGX_D3D12_ReleaseFeature(g_feature);
    g_feature = nullptr;
    NVSDK_NGX_DLSSG_Create_Params c = {};
    c.Width = uint32_t(d.Width);
    c.Height = d.Height;
    c.NativeBackbufferFormat = d.Format;
    c.RenderWidth = frame.in.render_w;
    c.RenderHeight = frame.in.render_h;
    const NVSDK_NGX_Result r = NGX_D3D12_CREATE_DLSSG(list, 1, 1, &g_feature, g_parameters, &c);
    if (NVSDK_NGX_FAILED(r)) {
      g_feature = nullptr;
      REXGPU_WARN("DLSS frame generation: creating it failed 0x{:08X}", uint32_t(r));
      return false;
    }
    g_w = c.Width;
    g_h = c.Height;
    g_rw = c.RenderWidth;
    g_rh = c.RenderHeight;
    REXGPU_WARN("DLSS frame generation: ready for {}x{}, depth and motion {}x{}", g_w, g_h, g_rw, g_rh);
  }
  NVSDK_NGX_D3D12_DLSSG_Eval_Params e = {};
  e.pBackbuffer = picture;
  e.pHudless = hudless;
  e.pDepth = frame.depth.Get();
  e.pMVecs = frame.motion.Get();
  e.pOutputInterpFrame = out;
  NVSDK_NGX_DLSSG_Opt_Eval_Params o = {};
  o.multiFrameCount = uint32_t(count);
  o.multiFrameIndex = uint32_t(index);
  std::memcpy(o.cameraViewToClip, frame.camera.view_to_clip, sizeof o.cameraViewToClip);
  std::memcpy(o.clipToCameraView, frame.camera.clip_to_view, sizeof o.clipToCameraView);
  std::memcpy(o.clipToPrevClip, frame.camera.clip_to_prev, sizeof o.clipToPrevClip);
  std::memcpy(o.prevClipToClip, frame.camera.prev_to_clip, sizeof o.prevClipToClip);
  for (int i = 0; i < 4; ++i) o.clipToLensClip[i][i] = 1.0f;
  o.jitterOffset[0] = 2.0f * frame.in.jitter_x / float(frame.in.render_w);
  o.jitterOffset[1] = -2.0f * frame.in.jitter_y / float(frame.in.render_h);
  o.mvecScale[0] = o.mvecScale[1] = 1.0f;  // pixels already
  std::memcpy(o.cameraPos, frame.in.position, sizeof o.cameraPos);
  std::memcpy(o.cameraUp, frame.in.up, sizeof o.cameraUp);
  std::memcpy(o.cameraRight, frame.in.right, sizeof o.cameraRight);
  std::memcpy(o.cameraFwd, frame.in.forward, sizeof o.cameraFwd);
  o.cameraNear = frame.in.near_plane;
  o.cameraFar = frame.in.far_plane;
  o.cameraFOV = frame.in.fov_y;
  o.cameraAspectRatio = float(frame.in.render_w) / float(frame.in.render_h);
  o.colorBuffersHDR = hdr;
  o.depthInverted = true;
  o.cameraMotionIncluded = true;
  o.reset = frame.reset;
  o.motionVectorsInvalidValue = std::numeric_limits<float>::max();  // every vector counts, 0 included
  if (index == 1) ++g_id;
  NVSDK_NGX_Parameter_SetULL(g_parameters, NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, g_id);
  const NVSDK_NGX_Result r = NGX_D3D12_EVALUATE_DLSSG(list, g_feature, g_parameters, &e, &o);
  if (NVSDK_NGX_FAILED(r)) {
    REXGPU_WARN("DLSS frame generation: a picture failed 0x{:08X}", uint32_t(r));
    return false;
  }
  return true;
}

#else

int DlssgStart(ID3D12Device*) { return 0; }
bool DlssgMake(ID3D12GraphicsCommandList*, const FrameGenFrame&, ID3D12Resource*, ID3D12Resource*, ID3D12Resource*, bool, int, int) { return false; }

#endif

}  // namespace rex::graphics::d3d12::gowj
