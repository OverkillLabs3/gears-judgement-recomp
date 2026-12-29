// gowj - see gowj_photo.h.

#include "gowj_photo.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <rex/cvar.h>

#include "gowj_overlay.h"

namespace rex::glue {
namespace {

using Microsoft::WRL::ComPtr;

// Light that was gathered over many frames needs a moment after each switch.
constexpr int kSettleOff = 40, kSettleOn = 90;
constexpr const char* kSwitch = "gowj_ray_tracing";

struct Picture {
  ComPtr<ID3D12Resource> buffer;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> done;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout = {};
  DXGI_FORMAT format = {};
};

std::atomic<bool> g_asked{false};
std::atomic<bool> g_writing{false};

std::unique_ptr<Picture> Take(IDXGISwapChain3* chain, ID3D12CommandQueue* queue) {
  auto p = std::make_unique<Picture>();
  ComPtr<ID3D12Resource> back;
  ComPtr<ID3D12Device> device;
  if (FAILED(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back))) || FAILED(back->GetDevice(IID_PPV_ARGS(&device)))) return nullptr;
  const D3D12_RESOURCE_DESC from = back->GetDesc();
  p->format = from.Format;
  D3D12_RESOURCE_DESC d = {};
  device->GetCopyableFootprints(&from, 0, 1, 0, &p->layout, nullptr, nullptr, &d.Width);
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  d.Height = d.DepthOrArraySize = d.MipLevels = 1;
  d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK};
  if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&p->buffer))) ||
      FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&p->allocator))) ||
      FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, p->allocator.Get(), nullptr, IID_PPV_ARGS(&p->list))) ||
      FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&p->done))))
    return nullptr;
  D3D12_RESOURCE_BARRIER b = {};
  b.Transition = {back.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE};
  p->list->ResourceBarrier(1, &b);
  D3D12_TEXTURE_COPY_LOCATION to = {p->buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}}, source = {back.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
  to.PlacedFootprint = p->layout;
  p->list->CopyTextureRegion(&to, 0, 0, 0, &source, nullptr);
  std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
  p->list->ResourceBarrier(1, &b);
  p->list->Close();
  ID3D12CommandList* lists[] = {p->list.Get()};
  queue->ExecuteCommandLists(1, lists);
  queue->Signal(p->done.Get(), 1);
  return p;
}

bool Write(Picture& p, const std::filesystem::path& path) {
  p.done->SetEventOnCompletion(1, nullptr);
  const uint32_t w = p.layout.Footprint.Width, h = p.layout.Footprint.Height;
  const uint8_t* pixels = nullptr;
  if (FAILED(p.buffer->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&pixels))))) return false;
  std::vector<uint8_t> bgr(size_t(w) * h * 3);
  uint8_t* out = bgr.data();
  for (uint32_t y = 0; y < h; ++y) {
    const auto* row = reinterpret_cast<const uint32_t*>(pixels + p.layout.Offset + size_t(y) * p.layout.Footprint.RowPitch);
    for (uint32_t x = 0; x < w; ++x, out += 3) {
      const uint32_t v = row[x];
      const bool ten = p.format == DXGI_FORMAT_R10G10B10A2_UNORM, red_first = ten || p.format == DXGI_FORMAT_R8G8B8A8_UNORM;
      const uint8_t c[3] = {uint8_t(ten ? v >> 2 : v), uint8_t(ten ? v >> 12 : v >> 8), uint8_t(ten ? v >> 22 : v >> 16)};
      out[0] = c[red_first ? 2 : 0];
      out[1] = c[1];
      out[2] = c[red_first ? 0 : 2];
    }
  }
  p.buffer->Unmap(0, nullptr);
  ComPtr<IWICImagingFactory> factory;
  ComPtr<IWICStream> stream;
  ComPtr<IWICBitmapEncoder> encoder;
  ComPtr<IWICBitmapFrameEncode> frame;
  WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
  return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->CreateStream(&stream)) &&
         SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) && SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
         SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) && SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
         SUCCEEDED(frame->SetSize(w, h)) && SUCCEEDED(frame->SetPixelFormat(&format)) && SUCCEEDED(frame->WritePixels(h, w * 3, UINT(bgr.size()), bgr.data())) &&
         SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}

void WriteBoth(std::unique_ptr<Picture> off, std::unique_ptr<Picture> on) {
  // GOWJ_HOME is the folder of the program the player starts; the game itself runs from where that unpacked it.
  wchar_t place[MAX_PATH] = {};
  const DWORD length = GetEnvironmentVariableW(L"GOWJ_HOME", place, MAX_PATH);
  const bool home = length > 0 && length < MAX_PATH;
  if (!home) GetModuleFileNameW(nullptr, place, MAX_PATH);
  const std::filesystem::path folder = (home ? std::filesystem::path(place) : std::filesystem::path(place).parent_path()) / "screenshots";
  std::error_code error;
  std::filesystem::create_directories(folder, error);
  SYSTEMTIME t;
  GetLocalTime(&t);
  wchar_t name[64];
  swprintf_s(name, L"%04d-%02d-%02d_%02d-%02d-%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
  const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  const std::wstring quality = [] {
    const std::string q = rex::cvar::GetFlagByName("gowj_ray_quality");
    return std::wstring(q.begin(), q.end());
  }();
  const bool good = off && on && Write(*off, folder / (std::wstring(name) + L"_off.png")) && Write(*on, folder / (std::wstring(name) + L"_" + quality + L".png"));
  if (SUCCEEDED(com)) CoUninitialize();
  OverlayNotice(good ? "Two pictures saved in the folder screenshots, next to the game" : "The pictures could not be saved");
  g_writing = false;
}

}  // namespace

void PhotoStart() {
  if (!g_writing) g_asked = true;
}

void PhotoPresent(IDXGISwapChain3* chain, ID3D12CommandQueue* queue) {
  enum class Stage { kIdle, kOff, kOn };
  static Stage stage = Stage::kIdle;
  static int frames = 0;
  static std::string before;
  static std::unique_ptr<Picture> off;
  if (stage == Stage::kIdle) {
    if (!g_asked.exchange(false)) return;
    g_writing = true;
    before = rex::cvar::GetFlagByName(kSwitch);
    rex::cvar::SetFlagByName(kSwitch, "false");
    stage = Stage::kOff;
    frames = 0;
  } else if (++frames >= (stage == Stage::kOff ? kSettleOff : kSettleOn)) {
    auto picture = Take(chain, queue);
    frames = 0;
    if (stage == Stage::kOff) {
      off = std::move(picture);
      rex::cvar::SetFlagByName(kSwitch, "true");
      stage = Stage::kOn;
    } else {
      rex::cvar::SetFlagByName(kSwitch, before);
      stage = Stage::kIdle;
      std::thread(WriteBoth, std::move(off), std::move(picture)).detach();
    }
  }
}

}  // namespace rex::glue
