#include "vk/feature_off.h"

#include <algorithm>
#include <cctype>
#include <string>

namespace rvk::vk {
namespace {

std::string lower(std::string_view s) {
    std::string r(s);
    std::ranges::transform(r, r.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return r;
}

// ",name,name," in lower case, "" = not set
const std::string& list() {
    static const std::string l = [] {
        char v[1024]{};
        const DWORD n = GetEnvironmentVariableA("RVK_VK_OFF", v, sizeof v);
        if (n == 0 || n >= sizeof v) return std::string();
        std::string s = lower(v);
        std::erase(s, ' ');
        return "," + s + ",";
    }();
    return l;
}
bool listed(std::string_view lowerName) { return list().find("," + std::string(lowerName) + ",") != std::string::npos; }
bool off(std::string_view coreFeature) { return listed("all") || listed(lower(coreFeature)); }

}  // namespace

std::string_view featuresOff() {
    const std::string& l = list();
    return l.empty() ? std::string_view() : std::string_view(l).substr(1, l.size() - 2);
}

bool extensionOff(std::string_view name) {
    if (list().empty()) return false;
    for (const char* needed : {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME, VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
                               VK_EXT_DEBUG_UTILS_EXTENSION_NAME}) {
        if (name == needed) return false;
    }
    if (listed("all")) return true;
    const std::string full = lower(name);
    if (listed(full)) return true;
    const std::size_t vendor = full.find('_', 3);  // "vk_ext_" + short name
    return vendor != std::string::npos && listed(std::string_view(full).substr(vendor + 1));
}

void maskFeatures(VkPhysicalDeviceFeatures* core, VkPhysicalDeviceVulkan11Features* v11, VkPhysicalDeviceVulkan12Features* v12, VkPhysicalDeviceVulkan13Features* v13) {
    if (list().empty()) return;
#define RVK_MASK(s, f) \
    if ((s) != nullptr && off(#f)) (s)->f = VK_FALSE
    RVK_MASK(core, samplerAnisotropy);
    RVK_MASK(core, fillModeNonSolid);
    RVK_MASK(core, independentBlend);
    RVK_MASK(core, shaderClipDistance);
    RVK_MASK(core, depthClamp);
    RVK_MASK(core, depthBiasClamp);
    RVK_MASK(core, imageCubeArray);
    RVK_MASK(core, vertexPipelineStoresAndAtomics);
    RVK_MASK(core, multiDrawIndirect);
    RVK_MASK(core, drawIndirectFirstInstance);
    RVK_MASK(core, shaderStorageImageExtendedFormats);
    RVK_MASK(core, shaderInt16);
    RVK_MASK(core, robustBufferAccess);
    RVK_MASK(v11, shaderDrawParameters);
    RVK_MASK(v12, hostQueryReset);
    RVK_MASK(v12, shaderFloat16);
    RVK_MASK(v12, shaderInt8);
    RVK_MASK(v12, drawIndirectCount);
    RVK_MASK(v13, shaderIntegerDotProduct);
    RVK_MASK(v13, subgroupSizeControl);
    RVK_MASK(v13, computeFullSubgroups);
#undef RVK_MASK
}

}  // namespace rvk::vk
