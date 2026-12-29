// gowj - pipelines ahead of time, for Vulkan.
//
// The program has a list of the shaders and render states that were met on a tour through both campaigns, made with the
// Direct3D 12 renderer. It reads the shaders from the player's own game files and leaves both in cache/shaders/prepare.bin.
// Here every pipeline of the list is translated to this renderer's description, created once and thrown away again: the
// driver keeps the machine code in its own cache on the disk, so that a pipeline costs about a millisecond when the game
// needs it. This runs beside the game, on threads that only get the time nobody else wants, in the order of the campaign.
// cache/shaders/prepared.txt says how far it got, for this list, graphics card, driver and resolution.

#include <rex/graphics/vulkan/pipeline_cache.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <unordered_map>

#include <fmt/format.h>
#include <pthread.h>
#include <sched.h>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/graphics/vulkan/command_processor.h>
#include <rex/logging.h>
#include <rex/string/buffer.h>
#include <rex/thread.h>

REXCVAR_DEFINE_BOOL(vulkan_prepare_pipelines, true, "GPU/Vulkan",
                    "Compile the pipelines of the whole game in the background, once for each graphics driver");
// For the program's overlay.
REXCVAR_DEFINE_INT32(vulkan_prepare_done, 0, "GPU/Vulkan", "Pipelines compiled ahead so far (status, not a setting)");
REXCVAR_DEFINE_INT32(vulkan_prepare_total, 0, "GPU/Vulkan",
                     "Pipelines to compile ahead, -1 when there is nothing left to do (status, not a setting)");
REXCVAR_DECLARE(bool, vulkan_dynamic_rendering);

namespace rex::graphics::vulkan {
namespace {

struct PreparedShader {
  xenos::ShaderType type;
  uint32_t offset, words;  // in the file, in 32-bit words
};

// A record of the Direct3D 12 pipeline store: hash, two shaders with modifications, depth bias, two words of state, four
// render targets.
struct GuestState {
  uint64_t vertex, vertex_modification, pixel, pixel_modification;
  uint32_t state_0, state_1, targets[4];
};

uint32_t Take(uint32_t& bits, uint32_t count) {
  const uint32_t value = bits & ((UINT32_C(1) << count) - 1);
  bits >>= count;
  return value;
}

void RunOnlyWhenIdle() {
#if REX_PLATFORM_LINUX
  sched_param parameters = {};
  pthread_setschedparam(pthread_self(), SCHED_IDLE, &parameters);
#elif REX_PLATFORM_MAC
  pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);
#endif
}

}  // namespace

// The fields are those of d3d12::PipelineCache::PipelineDescription and DxbcShaderTranslator::Modification.
bool VulkanPipelineCache::DescribePreparedPipeline(const uint32_t* record, PipelineDescription& out) const {
  GuestState guest;
  std::memcpy(&guest, record + 2, 32);
  std::memcpy(&guest.state_0, record + 12, 24);
  out.Reset();

  out.vertex_shader_hash = guest.vertex;
  {
    uint32_t low = uint32_t(guest.vertex_modification);
    SpirvShaderTranslator::Modification m;
    m.vertex.interpolator_mask = Take(low, 16);
    m.vertex.user_clip_plane_count = Take(low, 3);
    m.vertex.user_clip_plane_cull = Take(low, 1);
    m.vertex.vertex_kill_and = Take(low, 1);
    m.vertex.output_point_parameters = Take(low, 1);
    m.vertex.dynamic_addressable_register_count = Take(low, 8);
    m.vertex.point_ps_ucp_mode = Take(low, 2);
    m.vertex.host_vertex_shader_type = Shader::HostVertexShaderType(guest.vertex_modification >> 32);
    // Tessellation has host stages of its own here; what little there is compiles when it is needed.
    if (m.vertex.host_vertex_shader_type != Shader::HostVertexShaderType::kVertex) return false;
    out.vertex_shader_modification = m.value;
  }
  out.pixel_shader_hash = guest.pixel;
  if (guest.pixel) {
    uint32_t low = uint32_t(guest.pixel_modification), high = uint32_t(guest.pixel_modification >> 32);
    SpirvShaderTranslator::Modification m;
    m.pixel.interpolator_mask = Take(low, 16);
    m.pixel.interpolators_centroid = low & 0xFFFF;
    m.pixel.param_gen_enable = Take(high, 1);
    m.pixel.param_gen_interpolator = Take(high, 4);
    m.pixel.param_gen_point = Take(high, 1);
    m.pixel.dynamic_addressable_register_count = Take(high, 8);
    m.pixel.depth_stencil_mode = SpirvShaderTranslator::Modification::DepthStencilMode(Take(high, 2));
    out.pixel_shader_modification = m.value;
  }

  uint32_t a = guest.state_0, b = guest.state_1;
  const bool restart = Take(a, 2) != 0;
  const uint32_t topology = Take(a, 2), geometry_shader = Take(a, 2);
  out.geometry_shader = PipelineGeometryShader(geometry_shader);
  out.primitive_restart = restart;
  if (geometry_shader == uint32_t(PipelineGeometryShader::kQuadList)) {
    out.primitive_topology = PipelinePrimitiveTopology::kLineListWithAdjacency;
  } else if (topology == 0) {
    out.primitive_topology = PipelinePrimitiveTopology::kPointList;
  } else if (topology == 1) {
    out.primitive_topology = PipelinePrimitiveTopology::kLineList;
  } else {
    out.primitive_topology =
        restart ? PipelinePrimitiveTopology::kTriangleStrip : PipelinePrimitiveTopology::kTriangleList;
  }
  out.polygon_mode = Take(a, 1) ? PipelinePolygonMode::kLine : PipelinePolygonMode::kFill;
  const uint32_t cull = Take(a, 2);
  const bool counter_clockwise = Take(a, 1) != 0, clip = Take(a, 1) != 0;
  out.cull_front = cull == 1;
  out.cull_back = cull == 2;
  out.rasterizer_discard = cull == 3;
  if (cull != 3) {
    out.front_face_clockwise = !counter_clockwise;
    out.depth_clamp_enable = !clip;
  }
  VulkanRenderTargetCache::RenderPassKey key;
  key.msaa_samples = xenos::MsaaSamples(Take(a, 2));
  const uint32_t depth_format = Take(a, 1), depth_function = Take(a, 3), depth_write = Take(a, 1), stencil = Take(a, 1);
  if (depth_function != uint32_t(xenos::CompareFunction::kAlways) || depth_write || stencil) {
    key.depth_and_color_used = 1;
    key.depth_format = xenos::DepthRenderTargetFormat(depth_format);
    out.depth_write_enable = depth_write;
    out.depth_compare_op = xenos::CompareFunction(depth_function);
  }
  if (stencil) {
    b >>= 8;  // the masks are dynamic state here
    out.stencil_test_enable = 1;
    out.stencil_front_fail_op = xenos::StencilOp(Take(b, 3));
    out.stencil_front_depth_fail_op = xenos::StencilOp(Take(b, 3));
    out.stencil_front_pass_op = xenos::StencilOp(Take(b, 3));
    out.stencil_front_compare_op = xenos::CompareFunction(Take(b, 3));
    out.stencil_back_fail_op = xenos::StencilOp(Take(b, 3));
    out.stencil_back_depth_fail_op = xenos::StencilOp(Take(b, 3));
    out.stencil_back_pass_op = xenos::StencilOp(Take(b, 3));
    out.stencil_back_compare_op = xenos::CompareFunction(b);
  }
  static constexpr PipelineBlendFactor kFactors[16] = {
      PipelineBlendFactor::kZero,          PipelineBlendFactor::kOne,
      PipelineBlendFactor::kSrcColor,      PipelineBlendFactor::kOneMinusSrcColor,
      PipelineBlendFactor::kSrcAlpha,      PipelineBlendFactor::kOneMinusSrcAlpha,
      PipelineBlendFactor::kDstColor,      PipelineBlendFactor::kOneMinusDstColor,
      PipelineBlendFactor::kDstAlpha,      PipelineBlendFactor::kOneMinusDstAlpha,
      PipelineBlendFactor::kConstantColor, PipelineBlendFactor::kOneMinusConstantColor,
      PipelineBlendFactor::kSrcAlphaSaturate};
  xenos::ColorRenderTargetFormat formats[4] = {};
  for (uint32_t i = 0; i < 4; ++i) {
    uint32_t c = guest.targets[i];
    if (!Take(c, 1)) continue;
    key.depth_and_color_used |= UINT32_C(2) << i;
    formats[i] = xenos::ColorRenderTargetFormat(Take(c, 4));
    PipelineRenderTarget& target = out.render_targets[i];
    target.src_color_blend_factor = kFactors[Take(c, 4)];
    target.dst_color_blend_factor = kFactors[Take(c, 4)];
    target.color_blend_op = xenos::BlendOp(Take(c, 3));
    target.src_alpha_blend_factor = kFactors[Take(c, 4)];
    target.dst_alpha_blend_factor = kFactors[Take(c, 4)];
    target.alpha_blend_op = xenos::BlendOp(Take(c, 3));
    target.color_write_mask = Take(c, 4);
  }
  key.color_0_view_format = formats[0];
  key.color_1_view_format = formats[1];
  key.color_2_view_format = formats[2];
  key.color_3_view_format = formats[3];
  out.render_pass_key = key;
  return ArePipelineRequirementsMet(out);
}

void VulkanPipelineCache::StartPreparing(const std::filesystem::path& cache_root) {
  if (prepare_thread_.joinable()) return;
  const auto& properties = command_processor_.GetVulkanDevice()->properties();
  if (!REXCVAR_GET(vulkan_prepare_pipelines) || !REXCVAR_GET(vulkan_dynamic_rendering) || !properties.dynamicRendering ||
      render_target_cache_.GetPath() != RenderTargetCache::Path::kHostRenderTargets) {
    REXCVAR_SET(vulkan_prepare_total, -1);
    return;
  }
  prepare_stop_ = false;
  prepare_thread_ = std::thread([this, folder = cache_root / "shaders"] { Prepare(folder); });
}

void VulkanPipelineCache::StopPreparing() {
  prepare_stop_ = true;
  if (prepare_thread_.joinable()) prepare_thread_.join();
}

void VulkanPipelineCache::Prepare(const std::filesystem::path& folder) {
  using namespace std::chrono_literals;
  RunOnlyWhenIdle();
  // The program writes it on another thread at its first start.
  std::vector<uint32_t> file;
  uint32_t shader_count = 0, pipeline_count = 0;
  constexpr uint32_t kHeaderWords = 6, kRecordWords = 18;
  std::unordered_map<uint64_t, PreparedShader> shaders;
  size_t records = 0;
  for (int i = 0; i < 1200 && !prepare_stop_; ++i) {
    if (FILE* f = rex::filesystem::OpenFile(folder / "prepare.bin", "rb")) {
      rex::filesystem::Seek(f, 0, SEEK_END);
      const int64_t size = rex::filesystem::Tell(f);
      rex::filesystem::Seek(f, 0, SEEK_SET);
      file.resize(size > 0 ? size_t(size) / 4 : 0);
      if (file.empty() || fread(file.data(), 4, file.size(), f) != file.size()) file.clear();
      fclose(f);
      break;
    }
    std::this_thread::sleep_for(500ms);
  }
  // 'GWP1', the list's hash, shaders, pipelines, size of a pipeline's record; hash, type and words of a shader before it.
  if (file.size() > kHeaderWords && file[0] == 0x31505747 && file[5] == kRecordWords * 4) {
    shader_count = file[3];
    pipeline_count = file[4];
    size_t p = kHeaderWords;
    for (uint32_t i = 0; i < shader_count && p + 4 <= file.size(); ++i) {
      const uint64_t hash = file[p] | uint64_t(file[p + 1]) << 32;
      if (file[p + 3] > file.size() - p - 4) break;
      shaders.emplace(hash, PreparedShader{file[p + 2] ? xenos::ShaderType::kPixel : xenos::ShaderType::kVertex,
                                           uint32_t(p + 4), file[p + 3]});
      p += 4 + size_t(file[p + 3]);
    }
    records = p;
    if (file.size() - p != size_t(pipeline_count) * kRecordWords) pipeline_count = 0;
  }
  if (!pipeline_count) {
    if (!prepare_stop_) REXGPU_WARN("PREPARE: no list of pipelines");
    REXCVAR_SET(vulkan_prepare_total, -1);
    return;
  }

  const auto& properties = command_processor_.GetVulkanDevice()->properties();
  const std::string key =
      fmt::format("{:08x}{:08x} {:04x}:{:04x} {:08x} {}x{} {}", file[2], file[1], properties.vendorID, properties.deviceID,
                  properties.driverVersion, render_target_cache_.draw_resolution_scale_x(),
                  render_target_cache_.draw_resolution_scale_y(), SpirvShaderTranslator::Modification::kVersion);
  const std::filesystem::path stamp = folder / "prepared.txt";
  uint32_t first = 0;
  if (FILE* f = rex::filesystem::OpenFile(stamp, "rb")) {
    char line[256] = {};
    unsigned done = 0;
    if (fgets(line, sizeof(line), f) && fscanf(f, "%u", &done) == 1 && key + "\n" == line) first = done;
    fclose(f);
  }
  if (first >= pipeline_count) {
    REXCVAR_SET(vulkan_prepare_total, -1);
    return;
  }
  const auto save = [&](uint32_t done) {
    if (FILE* f = rex::filesystem::OpenFile(stamp, "wb")) {
      fprintf(f, "%s\n%u\n", key.c_str(), done);
      fclose(f);
    }
  };

  REXCVAR_SET(vulkan_prepare_done, int32_t(first));
  REXCVAR_SET(vulkan_prepare_total, int32_t(pipeline_count));
  const auto start = std::chrono::steady_clock::now();
  std::atomic<uint32_t> next{first}, done{first}, failed{0}, skipped{0};
  const auto work = [&] {
    RunOnlyWhenIdle();
    const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
    const auto& dfn = vulkan_device->functions();
    string::StringBuffer ucode_disassembly;
    SpirvShaderTranslator translator(
        SpirvShaderTranslator::Features(vulkan_device), render_target_cache_.msaa_2x_attachments_supported(),
        render_target_cache_.msaa_2x_no_attachments_supported(), false, render_target_cache_.draw_resolution_scale_x(),
        render_target_cache_.draw_resolution_scale_y());
    const auto translate = [&](uint64_t hash, uint64_t modification, std::unique_ptr<VulkanShader>& shader) {
      const auto it = shaders.find(hash);
      if (it == shaders.end()) return static_cast<VulkanShader::VulkanTranslation*>(nullptr);
      shader = std::make_unique<VulkanShader>(vulkan_device, it->second.type, hash, file.data() + it->second.offset,
                                              it->second.words);
      shader->AnalyzeUcode(ucode_disassembly);
      auto* translation = static_cast<VulkanShader::VulkanTranslation*>(shader->GetOrCreateTranslation(modification));
      if (!translator.TranslateAnalyzedShader(*translation) || translation->GetOrCreateShaderModule() == VK_NULL_HANDLE) {
        translation = nullptr;
      }
      return translation;
    };
    for (uint32_t i; !prepare_stop_ && (i = next.fetch_add(1)) < pipeline_count; done.fetch_add(1)) {
      PipelineDescription description;
      if (!DescribePreparedPipeline(file.data() + records + size_t(i) * kRecordWords, description)) {
        ++skipped;
        continue;
      }
      std::unique_ptr<VulkanShader> vertex_shader, pixel_shader;
      auto* vertex = translate(description.vertex_shader_hash, description.vertex_shader_modification, vertex_shader);
      auto* pixel = description.pixel_shader_hash
                        ? translate(description.pixel_shader_hash, description.pixel_shader_modification, pixel_shader)
                        : nullptr;
      if (!vertex || (description.pixel_shader_hash && !pixel)) {
        ++skipped;
        continue;
      }
      std::pair<const PipelineDescription, Pipeline> pipeline(description, Pipeline());
      PipelineCreationArguments arguments;
      if (TryGetPipelineCreationArgumentsForDescription(description, &pipeline, arguments, false, vertex, pixel) &&
          EnsurePipelineCreated(arguments)) {
        dfn.vkDestroyPipeline(vulkan_device->device(), pipeline.second.pipeline.load(), nullptr);
      } else {
        ++failed;
      }
    }
  };
  // Two are left for the game's own threads, though these only take what is left over anyway.
  const uint32_t threads = std::clamp(rex::thread::logical_processor_count(), UINT32_C(3), UINT32_C(18)) - 2;
  std::vector<std::thread> workers;
  for (uint32_t i = 0; i < threads; ++i) workers.emplace_back(work);
  // A few may be under way behind this number, so an interrupted run starts a little before it.
  for (uint32_t tick = 0; !prepare_stop_ && done < pipeline_count; ++tick) {
    std::this_thread::sleep_for(250ms);
    REXCVAR_SET(vulkan_prepare_done, int32_t(done.load()));
    if (tick % 20 == 19) save(std::max(first, done.load() - std::min(done.load(), threads)));
  }
  for (std::thread& worker : workers) worker.join();
  save(prepare_stop_ ? std::max(first, done.load() - std::min(done.load(), threads)) : pipeline_count);
  if (!prepare_stop_) REXCVAR_SET(vulkan_prepare_total, -1);
  REXGPU_WARN("PREPARE: {} of {} pipelines in {:.1f} s on {} threads, {} left out, {} failed{}", done.load() - first,
              pipeline_count, std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), threads,
              skipped.load(), failed.load(), prepare_stop_ ? ", to be continued" : "");
}

}  // namespace rex::graphics::vulkan
