#pragma once
// RVK_VK_OFF=name[,name...] (environment, tests): optional Vulkan features are treated as missing, so that the fallbacks for GPUs without them run on any GPU. A name is
// - an extension without its VK_<vendor>_ prefix, or with it (memory_budget, VK_EXT_robustness2, ...; ray_query switches the ray tracing tier off),
// - a core feature by its Vulkan name (shaderFloat16, shaderInt16, drawIndirectCount, multiDrawIndirect, ...: the list in feature_off.cpp),
// - "all": every optional extension and core feature at once.
// Letter case does not matter. Required extensions (and the ones validation / the window need) can not be switched off. Not set = nothing is looked up twice.
#include <string_view>

#include "vk/vk.h"

namespace rvk::vk {

bool extensionOff(std::string_view name);
// clears the switched-off bits of what the driver reported (any pointer may be null)
void maskFeatures(VkPhysicalDeviceFeatures* core, VkPhysicalDeviceVulkan11Features* v11, VkPhysicalDeviceVulkan12Features* v12, VkPhysicalDeviceVulkan13Features* v13);
// the switch as given, for the log ("" = not set)
std::string_view featuresOff();

}  // namespace rvk::vk
