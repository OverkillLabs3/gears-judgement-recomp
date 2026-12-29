// gowj - SMAA 1x for the Vulkan renderer. The passes are in gowj_smaa.comp; gowj_fsr.cpp has those of Direct3D 12.

#include <rex/graphics/vulkan/gowj_smaa.h>

#include <cstring>

#include <rex/graphics/vulkan/command_processor.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/util.h>

// Of the reference implementation; scripts/build-posix.sh copies them from third_party/smaa.
#include "smaa/AreaTex.h"
#include "smaa/SearchTex.h"

namespace rex::graphics::vulkan {
namespace {

#include "gowj_smaa_spirv.h"

namespace util = ui::vulkan::util;
constexpr VkImageUsageFlags kLookup = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
constexpr VkImageUsageFlags kPass = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;

}  // namespace

std::unique_ptr<GowjSmaa> GowjSmaa::Create(const ui::vulkan::VulkanDevice* device) {
  std::unique_ptr<GowjSmaa> smaa(new GowjSmaa(device));
  if (smaa->Initialize()) return smaa;
  REXGPU_ERROR("SMAA: something could not be created, there is no anti-aliasing");
  return nullptr;
}

bool GowjSmaa::Make(Image* image, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage) {
  VkImageCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  info.imageType = VK_IMAGE_TYPE_2D;
  info.format = format;
  info.extent = {width, height, 1};
  info.mipLevels = 1;
  info.arrayLayers = 1;
  info.samples = VK_SAMPLE_COUNT_1_BIT;
  info.tiling = VK_IMAGE_TILING_OPTIMAL;
  info.usage = usage;
  if (!util::CreateDedicatedAllocationImage(device_, info, util::MemoryPurpose::kDeviceLocal, image->image, image->memory)) return false;
  VkImageViewCreateInfo view = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  view.image = image->image;
  view.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view.format = format;
  view.subresourceRange = util::InitializeSubresourceRange();
  return device_->functions().vkCreateImageView(device_->device(), &view, nullptr, &image->view) == VK_SUCCESS;
}

void GowjSmaa::Destroy(Image& image) {
  const auto& dfn = device_->functions();
  util::DestroyAndNullHandle(dfn.vkDestroyImageView, device_->device(), image.view);
  util::DestroyAndNullHandle(dfn.vkDestroyImage, device_->device(), image.image);
  util::DestroyAndNullHandle(dfn.vkFreeMemory, device_->device(), image.memory);
}

bool GowjSmaa::Initialize() {
  const auto& dfn = device_->functions();
  const VkDevice device = device_->device();

  VkSamplerCreateInfo sampler = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sampler.magFilter = sampler.minFilter = VK_FILTER_LINEAR;
  sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  if (dfn.vkCreateSampler(device, &sampler, nullptr, &sampler_) != VK_SUCCESS) return false;

  std::array<VkDescriptorSetLayoutBinding, 4> bindings = {};
  for (uint32_t i = 0; i < 4; ++i) {
    bindings[i].binding = i;
    bindings[i].descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[i].descriptorCount = 1;
    bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }
  VkDescriptorSetLayoutCreateInfo set_layout = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  set_layout.bindingCount = uint32_t(bindings.size());
  set_layout.pBindings = bindings.data();
  if (dfn.vkCreateDescriptorSetLayout(device, &set_layout, nullptr, &set_layout_) != VK_SUCCESS) return false;

  const VkPushConstantRange constants = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 4 * sizeof(float)};
  VkPipelineLayoutCreateInfo layout = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  layout.setLayoutCount = 1;
  layout.pSetLayouts = &set_layout_;
  layout.pushConstantRangeCount = 1;
  layout.pPushConstantRanges = &constants;
  if (dfn.vkCreatePipelineLayout(device, &layout, nullptr, &layout_) != VK_SUCCESS) return false;
  pipelines_[0] = util::CreateComputePipeline(device_, layout_, gowj_smaa_0, sizeof(gowj_smaa_0));
  pipelines_[1] = util::CreateComputePipeline(device_, layout_, gowj_smaa_1, sizeof(gowj_smaa_1));
  pipelines_[2] = util::CreateComputePipeline(device_, layout_, gowj_smaa_2, sizeof(gowj_smaa_2));
  if (!pipelines_[0] || !pipelines_[1] || !pipelines_[2]) return false;

  const uint32_t set_count = kSlots * 3;
  const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, set_count * 3},
                                        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, set_count}};
  VkDescriptorPoolCreateInfo pool = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pool.maxSets = set_count;
  pool.poolSizeCount = 2;
  pool.pPoolSizes = sizes;
  if (dfn.vkCreateDescriptorPool(device, &pool, nullptr, &pool_) != VK_SUCCESS) return false;
  const VkDescriptorSetLayout three[] = {set_layout_, set_layout_, set_layout_};
  for (auto& sets : sets_) {
    VkDescriptorSetAllocateInfo allocate = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = pool_;
    allocate.descriptorSetCount = 3;
    allocate.pSetLayouts = three;
    if (dfn.vkAllocateDescriptorSets(device, &allocate, sets.data()) != VK_SUCCESS) return false;
  }

  if (!Make(&area_, AREATEX_WIDTH, AREATEX_HEIGHT, VK_FORMAT_R8G8_UNORM, kLookup) ||
      !Make(&search_, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, VK_FORMAT_R8_UNORM, kLookup) ||
      !util::CreateDedicatedAllocationBuffer(device_, AREATEX_SIZE + SEARCHTEX_SIZE, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                             util::MemoryPurpose::kUpload, upload_, upload_memory_)) {
    return false;
  }
  void* mapping = nullptr;
  if (dfn.vkMapMemory(device, upload_memory_, 0, VK_WHOLE_SIZE, 0, &mapping) != VK_SUCCESS) return false;
  std::memcpy(mapping, areaTexBytes, AREATEX_SIZE);
  std::memcpy(static_cast<uint8_t*>(mapping) + AREATEX_SIZE, searchTexBytes, SEARCHTEX_SIZE);
  VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
  range.memory = upload_memory_;
  range.size = VK_WHOLE_SIZE;
  dfn.vkFlushMappedMemoryRanges(device, 1, &range);
  dfn.vkUnmapMemory(device, upload_memory_);
  return true;
}

GowjSmaa::~GowjSmaa() {
  const auto& dfn = device_->functions();
  const VkDevice device = device_->device();
  for (Image* image : {&area_, &search_, &edges_, &weights_}) Destroy(*image);
  for (Image& image : retired_) Destroy(image);
  util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, upload_);
  util::DestroyAndNullHandle(dfn.vkFreeMemory, device, upload_memory_);
  for (VkPipeline& pipeline : pipelines_) util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, pipeline);
  util::DestroyAndNullHandle(dfn.vkDestroyDescriptorPool, device, pool_);
  util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device, layout_);
  util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device, set_layout_);
  util::DestroyAndNullHandle(dfn.vkDestroySampler, device, sampler_);
}

bool GowjSmaa::Draw(VulkanCommandProcessor& command_processor, uint32_t slot, VkImageView source, VkImageView target,
                    uint32_t width, uint32_t height) {
  if (width != width_ || height != height_) {
    if (edges_.image) retired_.push_back(edges_);
    if (weights_.image) retired_.push_back(weights_);
    edges_ = weights_ = {};
    width_ = height_ = 0;
    if (!Make(&edges_, width, height, VK_FORMAT_R8G8B8A8_UNORM, kPass) ||
        !Make(&weights_, width, height, VK_FORMAT_R8G8B8A8_UNORM, kPass)) {
      return false;
    }
    width_ = width;
    height_ = height;
    fresh_ = true;
  }

  DeferredCommandBuffer& commands = command_processor.deferred_command_buffer();
  const VkImageSubresourceRange range = util::InitializeSubresourceRange();
  constexpr VkPipelineStageFlags kCompute = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
  constexpr VkImageLayout kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  if (!uploaded_) {
    for (const Image* image : {&area_, &search_}) {
      command_processor.PushImageMemoryBarrier(image->image, range, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                               VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    }
    command_processor.SubmitBarriers(true);
    VkBufferImageCopy copy = {};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {AREATEX_WIDTH, AREATEX_HEIGHT, 1};
    commands.CmdVkCopyBufferToImage(upload_, area_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    copy.bufferOffset = AREATEX_SIZE;
    copy.imageExtent = {SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, 1};
    commands.CmdVkCopyBufferToImage(upload_, search_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    for (const Image* image : {&area_, &search_}) {
      command_processor.PushImageMemoryBarrier(image->image, range, VK_PIPELINE_STAGE_TRANSFER_BIT, kCompute, VK_ACCESS_TRANSFER_WRITE_BIT,
                                               VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kRead);
    }
    uploaded_ = true;
  }

  const VkImageView inputs[3][3] = {{source, source, source}, {edges_.view, area_.view, search_.view}, {source, weights_.view, source}};
  const VkImageView outputs[3] = {edges_.view, weights_.view, target};
  std::array<VkDescriptorImageInfo, 12> images = {};
  std::array<VkWriteDescriptorSet, 12> writes = {};
  for (uint32_t i = 0; i < 12; ++i) {
    const uint32_t pass = i / 4, binding = i % 4;
    images[i] = {binding < 3 ? sampler_ : VK_NULL_HANDLE, binding < 3 ? inputs[pass][binding] : outputs[pass],
                 binding < 3 ? kRead : VK_IMAGE_LAYOUT_GENERAL};
    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet = sets_[slot % kSlots][pass];
    writes[i].dstBinding = binding;
    writes[i].descriptorCount = 1;
    writes[i].descriptorType = binding < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[i].pImageInfo = &images[i];
  }
  device_->functions().vkUpdateDescriptorSets(device_->device(), uint32_t(writes.size()), writes.data(), 0, nullptr);

  // Both hold what an earlier frame left, which is of no use.
  for (const Image* image : {&edges_, &weights_}) {
    command_processor.PushImageMemoryBarrier(image->image, range, fresh_ ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : kCompute, kCompute,
                                             fresh_ ? 0 : VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                             VK_IMAGE_LAYOUT_GENERAL);
  }
  fresh_ = false;
  const float metrics[4] = {1.0f / float(width), 1.0f / float(height), float(width), float(height)};
  for (uint32_t pass = 0; pass < 3; ++pass) {
    if (pass) {
      command_processor.PushImageMemoryBarrier((pass == 1 ? edges_ : weights_).image, range, kCompute, kCompute, VK_ACCESS_SHADER_WRITE_BIT,
                                               VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL, kRead);
    }
    command_processor.SubmitBarriers(true);
    commands.CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &sets_[slot % kSlots][pass], 0, nullptr);
    commands.CmdVkPushConstants(layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(metrics), metrics);
    command_processor.BindExternalComputePipeline(pipelines_[pass]);
    commands.CmdVkDispatch((width + 7) / 8, (height + 7) / 8, 1);
  }
  return true;
}

}  // namespace rex::graphics::vulkan
