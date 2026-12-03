// NVIDIA DLSS is not in this build (the TAA test copy has no NGX SDK): the upscaler's DLSS choice reports itself
// unavailable and FSR 4 is used. The full version is patches\fsr\files\runtime\rsx\vk\vk_dlss.cpp.
#include <vector>

#include "core/common.h"
#include "rsx/vk/vk_renderer.h"

namespace vkr {

void dlss_required_extensions(std::vector<const char*>*, std::vector<const char*>*) {}

bool dlss_init(VkInstance) {
    LOGW("upscaler: NVIDIA DLSS is not in this build");
    return false;
}

bool dlss_dispatch(VkCommandBuffer, Image*, Image*, Image*, Image*, float, float, bool, float, bool* failed) {
    if (failed) *failed = true;
    return false;
}

}  // namespace vkr
