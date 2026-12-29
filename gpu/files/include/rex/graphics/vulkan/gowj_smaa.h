// gowj - SMAA 1x on the game's picture, before it is scaled to the window (Vulkan).
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include <rex/ui/vulkan/device.h>

namespace rex::graphics::vulkan {

class VulkanCommandProcessor;

class GowjSmaa {
 public:
  static constexpr uint32_t kSlots = 3;  // frames in flight

  // Null if something cannot be created.
  static std::unique_ptr<GowjSmaa> Create(const ui::vulkan::VulkanDevice* device);
  ~GowjSmaa();
  GowjSmaa(const GowjSmaa&) = delete;
  GowjSmaa& operator=(const GowjSmaa&) = delete;

  // source is sampled in the read-only layout, target is a 10:10:10:2 storage image in the general layout.
  // False if nothing has been recorded.
  bool Draw(VulkanCommandProcessor& command_processor, uint32_t slot, VkImageView source, VkImageView target,
            uint32_t width, uint32_t height);

 private:
  struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
  };
  explicit GowjSmaa(const ui::vulkan::VulkanDevice* device) : device_(device) {}
  bool Initialize();
  bool Make(Image* image, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage);
  void Destroy(Image& image);

  const ui::vulkan::VulkanDevice* device_;
  VkSampler sampler_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout layout_ = VK_NULL_HANDLE;
  VkDescriptorPool pool_ = VK_NULL_HANDLE;
  std::array<std::array<VkDescriptorSet, 3>, kSlots> sets_ = {};
  std::array<VkPipeline, 3> pipelines_ = {};
  Image area_, search_, edges_, weights_;
  std::vector<Image> retired_;  // of another size; frames in flight may still use them
  VkBuffer upload_ = VK_NULL_HANDLE;
  VkDeviceMemory upload_memory_ = VK_NULL_HANDLE;
  bool uploaded_ = false, fresh_ = true;
  uint32_t width_ = 0, height_ = 0;
};

}  // namespace rex::graphics::vulkan
