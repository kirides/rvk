#include "vk/context.h"

#include "vk/feature_off.h"
#include "vk/pipeline.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <vector>

#include <spdlog/spdlog.h>

#include "core/crash_dump.h"
#include "core/gpu_events.h"
#include "core/paths.h"
#include "core/profile.h"
#include "vk/debug_names.h"
#include "vk/isa_dump.h"
#include "vk/fg_trace.h"
#include "vk/probe.h"

namespace rvk::vk {
namespace {

bool hasExtension(const std::vector<VkExtensionProperties>& exts, const char* name) {
    if (extensionOff(name)) return false;  // (RVK_VK_OFF)
    return std::ranges::any_of(exts, [&](const VkExtensionProperties& e) { return std::strcmp(e.extensionName, name) == 0; });
}

// VK_EXT_device_address_binding_report: the loader hands the driver's bind / unbind events of GPU address ranges to this messenger
VKAPI_ATTR VkBool32 VKAPI_CALL addressBindingCallback(VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT type,
                                                      const VkDebugUtilsMessengerCallbackDataEXT* data, void* user) {
    if ((type & VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT) == 0 || data == nullptr) return VK_FALSE;
    auto* ctx = static_cast<Context*>(user);
    for (const VkBaseInStructure* p = static_cast<const VkBaseInStructure*>(data->pNext); p != nullptr; p = p->pNext) {
        if (p->sType != VK_STRUCTURE_TYPE_DEVICE_ADDRESS_BINDING_CALLBACK_DATA_EXT) continue;
        const auto* b = reinterpret_cast<const VkDeviceAddressBindingCallbackDataEXT*>(p);
        const VkDebugUtilsObjectNameInfoEXT* o = data->objectCount > 0 && data->pObjects != nullptr ? &data->pObjects[0] : nullptr;
        ctx->noteAddressBinding(b->bindingType == VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT, b->baseAddress, b->size, o != nullptr ? static_cast<std::uint32_t>(o->objectType) : 0,
                                o != nullptr ? o->objectHandle : 0, o != nullptr ? o->pObjectName : nullptr, (b->flags & VK_DEVICE_ADDRESS_BINDING_INTERNAL_OBJECT_BIT_EXT) != 0);
        break;
    }
    return VK_FALSE;
}

VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
                                             const VkDebugUtilsMessengerCallbackDataEXT* data, void* user) {
    auto* ctx = static_cast<Context*>(user);
    static std::atomic<int> logged{0};
    const bool error = (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0;
    if (error) {
        ctx->noteValidationError();
    } else if (data->pMessage != nullptr && std::strstr(data->pMessage, "and this write is unused") != nullptr) {
        // a pixel shader writing oC0 in a depth-only pass (D3D9 NULL colour target, shadow maps): defined, the write is dropped
        return VK_FALSE;
    }
    // throttle: a broken state can produce a message per draw
    if (logged.fetch_add(1) < 500) {
        if (error) {
            spdlog::error("vulkan: {}", data->pMessage);
        } else {
            spdlog::warn("vulkan: {}", data->pMessage);
        }
    }
    return VK_FALSE;
}

}  // namespace

const char* resultString(VkResult r) {
    switch (r) {
    case VK_SUCCESS: return "VK_SUCCESS";
    case VK_NOT_READY: return "VK_NOT_READY";
    case VK_TIMEOUT: return "VK_TIMEOUT";
    case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
    case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
    case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
    case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
    case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
    case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT: return "VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT";
    default: return "VK_ERROR_?";
    }
}

Context::~Context() { destroy(); }

bool Context::create(const ContextOptions& options) {
    wantPipelineStatistics_ = options.pipelineStatistics || isa::enabled();
    wantFrameGenQueues_ = options.frameGenQueues;
    fgQueues_.requested = options.frameGenQueues;
    if (volkInitialize() != VK_SUCCESS) {
        spdlog::error("vulkan: no Vulkan loader");
        return false;
    }
    if (volkGetInstanceVersion() < VK_API_VERSION_1_3) {
        spdlog::error("vulkan: loader version {} < 1.3", versionString(volkGetInstanceVersion()));
        return false;
    }
    robustAccess_ = options.robustAccess;
    if (!createInstance(options) || !pickPhysicalDevice(options)) {
        destroy();
        return false;
    }
    // the optional ray tracing tier (docs/research/raytracing.md 1): only when the device has it and rt.allow is on; a device
    // creation that fails with it is retried without (the floor path must not depend on an optional tier)
    RayTracingFeatures& rt = features_.rayTracing;
    bool withRt = false;
    if (!rt.available) {
        rt.reason = !report_.rt.extensionsMissing.empty()
                        ? "the GPU / driver has no " + report_.rt.extensionsMissing.front()
                        : !report_.rt.featuresMissing.empty() ? "the driver does not support " + report_.rt.featuresMissing.front()
                                                              : "not supported";
    } else if (!options.allowRayTracing) {
        rt.reason = "disabled by the setting rt.allow (takes effect after a restart)";
    } else {
        withRt = true;
    }
    bool deviceOk = createDevice(withRt);
    if (!deviceOk && withRt) {
        spdlog::warn("vulkan: device creation with the ray tracing extensions failed: retrying without them");
        rt.reason = "vkCreateDevice failed with the ray tracing extensions";
        withRt = false;
        deviceOk = createDevice(false);
    }
    rt.enabled = withRt && deviceOk;
    if (!rt.enabled) {
        rt.positionFetch = rt.opacityMicromap = rt.maintenance1 = false;
    }
    if (!deviceOk || !createAllocator()) {
        destroy();
        return false;
    }
    if (rt.enabled) {
        spdlog::info("vulkan: ray tracing enabled (acceleration structures + ray query; position fetch {}, opacity micromaps {}, "
                     "maintenance1 {}; scratch alignment {}, max primitives {}, max instances {}, max geometries {})",
                     rt.positionFetch, rt.opacityMicromap, rt.maintenance1, rt.minScratchOffsetAlignment, rt.maxPrimitiveCount,
                     rt.maxInstanceCount, rt.maxGeometryCount);
    } else {
        spdlog::info("vulkan: ray tracing off: {}", rt.reason);
    }
    spdlog::info("vulkan: device '{}' ready (api {}, eds3={}, vertexInputDynamic={}, gpl={}, anisotropy={}, shaderDrawParameters={}, "
                 "drawIndirectCount={}, multiDrawIndirect={})",
                 deviceName_, versionString(props_.apiVersion), features_.extendedDynamicState3, features_.vertexInputDynamicState,
                 features_.graphicsPipelineLibrary, features_.maxAnisotropy, features_.shaderDrawParameters,
                 features_.drawIndirectCount, features_.indirectDraws);
    spdlog::info("vulkan: driver id {} ({} {}), memoryPriority={}, pageableDeviceLocal={}", report_.driverId, report_.driverName,
                 report_.driverInfo, features_.memoryPriority, features_.pageableDeviceLocal);
    return true;
}

bool Context::createInstance(const ContextOptions& options) {
    std::uint32_t n = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> exts(n);
    vkEnumerateInstanceExtensionProperties(nullptr, &n, exts.data());

    std::vector<const char*> enabled = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    debugUtils_ = hasExtension(exts, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    if (debugUtils_) {
        enabled.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    }
    // exclusive fullscreen (VK_EXT_full_screen_exclusive needs it; docs/research/window-mode.md 8)
    surfaceCaps2_ = hasExtension(exts, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
    if (surfaceCaps2_) {
        enabled.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
    }
    std::vector<const char*> layers;
    {
        std::uint32_t ln = 0;
        vkEnumerateInstanceLayerProperties(&ln, nullptr);
        std::vector<VkLayerProperties> props(ln);
        vkEnumerateInstanceLayerProperties(&ln, props.data());
        std::string names;
        for (const auto& l : props) names += std::string(names.empty() ? "" : ", ") + l.layerName;
        spdlog::info("vulkan: available layers: {}", names.empty() ? "none" : names);
    }
    if (options.validation) {
        std::uint32_t ln = 0;
        vkEnumerateInstanceLayerProperties(&ln, nullptr);
        std::vector<VkLayerProperties> props(ln);
        vkEnumerateInstanceLayerProperties(&ln, props.data());
        const bool have = std::ranges::any_of(props, [](const VkLayerProperties& l) {
            return std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0;
        });
        if (have) {
            layers.push_back("VK_LAYER_KHRONOS_validation");
        } else {
            spdlog::warn("vulkan: validation requested but VK_LAYER_KHRONOS_validation is not installed");
        }
    }

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = options.appName;
    app.pEngineName = "risen-enhanced-graphics";
    app.engineVersion = VK_MAKE_VERSION(0, 1, 0);
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = static_cast<std::uint32_t>(enabled.size());
    ici.ppEnabledExtensionNames = enabled.data();
    ici.enabledLayerCount = static_cast<std::uint32_t>(layers.size());
    ici.ppEnabledLayerNames = layers.data();
    // [vulkan] sync_validation: hazards between commands (also those of injected passes, docs/research/injection.md)
    const VkValidationFeatureEnableEXT syncFeature = VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
    // the layer-settings way (VK_EXT_layer_settings, read by current layers) and the older validation-features struct
    const VkBool32 on = VK_TRUE;
    const VkLayerSettingEXT setting{"VK_LAYER_KHRONOS_validation", "validate_sync", VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &on};
    VkLayerSettingsCreateInfoEXT settings{VK_STRUCTURE_TYPE_LAYER_SETTINGS_CREATE_INFO_EXT};
    settings.settingCount = 1;
    settings.pSettings = &setting;
    VkValidationFeaturesEXT features{VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT, &settings};
    features.enabledValidationFeatureCount = 1;
    features.pEnabledValidationFeatures = &syncFeature;
    if (options.syncValidation && !layers.empty()) {
        ici.pNext = &features;
        spdlog::info("vulkan: synchronization validation requested");
    }
    if (const VkResult r = vkCreateInstance(&ici, nullptr, &instance_); r != VK_SUCCESS) {
        spdlog::error("vulkan: vkCreateInstance: {}", resultString(r));
        return false;
    }
    volkLoadInstanceOnly(instance_);

    if (debugUtils_ && !layers.empty()) {
        VkDebugUtilsMessengerCreateInfoEXT mci{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        mci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        mci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT |
                          VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT;
        mci.pfnUserCallback = debugCallback;
        mci.pUserData = this;
        vkCreateDebugUtilsMessengerEXT(instance_, &mci, nullptr, &messenger_);
        spdlog::info("vulkan: validation layer enabled");
    }
    static const bool addrReport = GetEnvironmentVariableA("RVK_ADDR_REPORT", nullptr, 0) != 0;
    if (debugUtils_ && addrReport) {
        VkDebugUtilsMessengerCreateInfoEXT mci{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        mci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        mci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT;
        mci.pfnUserCallback = addressBindingCallback;
        mci.pUserData = this;
        if (vkCreateDebugUtilsMessengerEXT(instance_, &mci, nullptr, &addrMessenger_) == VK_SUCCESS) spdlog::info("vulkan: device address binding reports requested (RVK_ADDR_REPORT)");
    }
    return true;
}

bool Context::pickPhysicalDevice(const ContextOptions& options) {
    std::uint32_t n = 0;
    vkEnumeratePhysicalDevices(instance_, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n);
    vkEnumeratePhysicalDevices(instance_, &n, pds.data());
    const ProbeResult probeResult = [&] {
        ProbeResult r;
        r.loaderFound = true;
        for (auto pd : pds) {
            r.devices.push_back(inspectDevice(pd));
        }
        return r;
    }();
    int pick = -1;
    if (options.adapter >= 0 && options.adapter < static_cast<int>(n)) {
        if (probeResult.devices[static_cast<std::size_t>(options.adapter)].usable()) {
            pick = options.adapter;
        } else {
            spdlog::warn("vulkan: configured adapter {} does not meet the floor", options.adapter);
        }
    }
    for (int i = 0; pick < 0 && i < static_cast<int>(n); ++i) {
        if (probeResult.devices[static_cast<std::size_t>(i)].usable() && probeResult.devices[static_cast<std::size_t>(i)].discrete) {
            pick = i;
        }
    }
    // then an integrated GPU, then anything else usable except a software rasterizer (DXVK's device filter skips those too;
    // a configured adapter index still takes one)
    for (int i = 0; pick < 0 && i < static_cast<int>(n); ++i) {
        if (probeResult.devices[static_cast<std::size_t>(i)].usable() && probeResult.devices[static_cast<std::size_t>(i)].integrated) {
            pick = i;
        }
    }
    for (int i = 0; pick < 0 && i < static_cast<int>(n); ++i) {
        if (probeResult.devices[static_cast<std::size_t>(i)].usable() && !probeResult.devices[static_cast<std::size_t>(i)].cpu) {
            pick = i;
        }
    }
    if (pick < 0) {
        spdlog::error("vulkan: no physical device meets the floor (Vulkan 1.3, dynamic rendering, push descriptors, ...)");
        return false;
    }
    physical_ = pds[static_cast<std::size_t>(pick)];
    const DeviceReport& rep = probeResult.devices[static_cast<std::size_t>(pick)];
    vkGetPhysicalDeviceProperties(physical_, &props_);
    deviceName_ = props_.deviceName;
    features_.extendedDynamicState3 = rep.extendedDynamicState3;
    features_.vertexInputDynamicState = rep.vertexInputDynamicState;
    features_.graphicsPipelineLibrary = rep.graphicsPipelineLibrary;
    features_.memoryBudget = rep.memoryBudget;
    features_.deviceFault = rep.deviceFault;
    report_ = rep;
    RayTracingFeatures& rt = features_.rayTracing;
    rt.available = rep.rt.tier();
    rt.positionFetch = rep.rt.positionFetch;      // reset in create() when the tier is not enabled
    rt.opacityMicromap = rep.rt.opacityMicromap;
    rt.maintenance1 = rep.rt.maintenance1;
    rt.minScratchOffsetAlignment = rep.rt.minScratchOffsetAlignment;
    rt.maxGeometryCount = rep.rt.maxGeometryCount;
    rt.maxInstanceCount = rep.rt.maxInstanceCount;
    rt.maxPrimitiveCount = rep.rt.maxPrimitiveCount;

    std::uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical_, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qf(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(physical_, &qn, qf.data());
    for (std::uint32_t i = 0; i < qn; ++i) {
        if ((qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0 && vkGetPhysicalDeviceWin32PresentationSupportKHR(physical_, i)) {
            queueFamily_ = i;
            queueFamilyCount_ = qf[i].queueCount;
            features_.timestampPeriod = qf[i].timestampValidBits != 0 ? props_.limits.timestampPeriod : 0.0f;
            planFrameGenQueues(qf);
            return true;
        }
    }
    spdlog::error("vulkan: no graphics queue family that can present");
    return false;
}

// The frame generation swapchain wants four distinct queues (game, present, image acquire, async compute): what this GPU can give.
// The game queue is queue 0 of the graphics family; present and acquire are queues 1 and 2 of it; the async compute queue is the
// first queue of a compute-only family, else queue 3 of the graphics family. Fewer than three graphics queues: no swapchain
// (the manual frame generation does not need any).
void Context::planFrameGenQueues(const std::vector<VkQueueFamilyProperties>& families) {
    computeFamily_ = ~0u;
    computeFamilyCount_ = 0;
    for (std::uint32_t i = 0; i < families.size(); ++i) {
        const VkQueueFlags f = families[i].queueFlags;
        if ((f & VK_QUEUE_COMPUTE_BIT) != 0 && (f & VK_QUEUE_GRAPHICS_BIT) == 0 && families[i].queueCount > 0) {
            computeFamily_ = i;
            computeFamilyCount_ = families[i].queueCount;
            break;
        }
    }
    if (queueFamilyCount_ < 3) {
        fgQueues_.reason = std::format("the graphics queue family offers {} queue(s), the frame generation swapchain needs 3", queueFamilyCount_);
    }
}

bool Context::createDevice(bool withRayTracing) {
    std::uint32_t n = 0;
    vkEnumerateDeviceExtensionProperties(physical_, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> exts(n);
    vkEnumerateDeviceExtensionProperties(physical_, nullptr, &n, exts.data());

    std::vector<const char*> enabled = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    if (props_.apiVersion < VK_API_VERSION_1_4 || hasExtension(exts, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)) {
        enabled.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    }
    // core since 1.1, enabled by name too: the FidelityFX DLL's backend calls vkGetBufferMemoryRequirements2KHR (fetched by
    // that name from vkGetDeviceProcAddr, null without the extensions) when the GPU lists dedicated allocation
    for (const char* name : {VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME, VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME}) {
        if (hasExtension(exts, name)) enabled.push_back(name);
    }
    // exclusive fullscreen (setting vulkan.fullscreen = exclusive): only changes swapchains created with its structures
    fullScreenExclusiveDevice_ = hasExtension(exts, VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME);
    features_.fullScreenExclusive = fullScreenExclusiveDevice_ && surfaceCaps2_;
    if (features_.fullScreenExclusive) {
        enabled.push_back(VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME);
    }

    // supported core features
    VkPhysicalDeviceVulkan12Features sup12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan11Features sup11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &sup12};
    VkPhysicalDeviceFeatures2 sup2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &sup11};
    vkGetPhysicalDeviceFeatures2(physical_, &sup2);
    maskFeatures(&sup2.features, &sup11, &sup12, nullptr);
    if (!featuresOff().empty()) spdlog::warn("vulkan: RVK_VK_OFF={}: these optional features are treated as missing", featuresOff());

    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.features.textureCompressionBC = VK_TRUE;
    f2.features.samplerAnisotropy = sup2.features.samplerAnisotropy;
    f2.features.fillModeNonSolid = sup2.features.fillModeNonSolid;
    f2.features.independentBlend = sup2.features.independentBlend;
    f2.features.shaderClipDistance = sup2.features.shaderClipDistance;
    f2.features.depthClamp = sup2.features.depthClamp;
    f2.features.depthBiasClamp = sup2.features.depthBiasClamp;
    f2.features.imageCubeArray = sup2.features.imageCubeArray;
    f2.features.vertexPipelineStoresAndAtomics = sup2.features.vertexPipelineStoresAndAtomics;
    features_.vertexStores = sup2.features.vertexPipelineStoresAndAtomics == VK_TRUE;
    f2.features.multiDrawIndirect = sup2.features.multiDrawIndirect;
    f2.features.drawIndirectFirstInstance = sup2.features.drawIndirectFirstInstance;
    features_.multiDrawIndirect = sup2.features.multiDrawIndirect == VK_TRUE;
    features_.drawIndirectFirstInstance = sup2.features.drawIndirectFirstInstance == VK_TRUE;
    features_.indirectDraws = sup2.features.multiDrawIndirect == VK_TRUE && sup2.features.drawIndirectFirstInstance == VK_TRUE;
    f2.features.shaderStorageImageExtendedFormats = sup2.features.shaderStorageImageExtendedFormats;
    features_.storageImageExtendedFormats = sup2.features.shaderStorageImageExtendedFormats == VK_TRUE;
    // 16-bit arithmetic: the FidelityFX DLL's shader variants (fp16 path) when the GPU has it (vk/fsr.h)
    f2.features.shaderInt16 = sup2.features.shaderInt16;
    // 64-bit integers: the HLSL shaders build pointers from the (low, high) addresses in the FrameBlock / records (rvk_abi.hlsli rvkPtr)
    f2.features.shaderInt64 = sup2.features.shaderInt64;
    // resource arrays indexed with a value that is not a constant: DXC declares these capabilities for the bindless heap and for arrays of storage images / buffers
    // even where the index is uniform. Core features nearly every GPU has: each one the device supports is enabled
    f2.features.shaderSampledImageArrayDynamicIndexing = sup2.features.shaderSampledImageArrayDynamicIndexing;
    f2.features.shaderStorageImageArrayDynamicIndexing = sup2.features.shaderStorageImageArrayDynamicIndexing;
    f2.features.shaderStorageBufferArrayDynamicIndexing = sup2.features.shaderStorageBufferArrayDynamicIndexing;
    f2.features.shaderUniformBufferArrayDynamicIndexing = sup2.features.shaderUniformBufferArrayDynamicIndexing;
    f2.features.robustBufferAccess = robustAccess_ && sup2.features.robustBufferAccess == VK_TRUE ? VK_TRUE : VK_FALSE;
    features_.shaderInt64 = sup2.features.shaderInt64 == VK_TRUE;
    features_.samplerAnisotropy = sup2.features.samplerAnisotropy == VK_TRUE;
    // RVK_PASS_STATS=1 (debug, off = nothing exists): per-pass pipeline statistics + precise occlusion queries (vk/gputimer.*, docs/research/full-solid-pass.md)
    {
        char e[4]{};
        if (GetEnvironmentVariableA("RVK_PASS_STATS", e, sizeof e) > 0 && (e[0] == '1' || e[0] == '2') && sup2.features.pipelineStatisticsQuery == VK_TRUE &&
            sup2.features.occlusionQueryPrecise == VK_TRUE) {
            f2.features.pipelineStatisticsQuery = VK_TRUE;
            f2.features.occlusionQueryPrecise = VK_TRUE;
            features_.passStats = true;
        }
    }
    features_.maxAnisotropy = features_.samplerAnisotropy ? props_.limits.maxSamplerAnisotropy : 1.0f;

    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.descriptorIndexing = VK_TRUE;
    f12.runtimeDescriptorArray = VK_TRUE;
    f12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
    f12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
    f12.descriptorBindingPartiallyBound = VK_TRUE;
    f12.descriptorBindingVariableDescriptorCount = VK_TRUE;
    f12.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
    f12.timelineSemaphore = VK_TRUE;
    f12.bufferDeviceAddress = VK_TRUE;
    f12.scalarBlockLayout = VK_TRUE;
    f12.hostQueryReset = sup12.hostQueryReset;
    f12.shaderFloat16 = sup12.shaderFloat16;
    // the FSR SDK 2.4 upscalers (FSR 3.1.6 and the FSR 4 ML upscaler) declare these in their SPIR-V; all optional: without them
    // the DLL's shaders fail validation / pipelines and the ML upscaler stays unusable (docs/research/upscaling.md 15)
    f12.shaderInt8 = sup12.shaderInt8;
    // merged indirect draws (vulkanize plan.md V4): a GPU-written draw count; optional, the per-draw loop is the fallback
    f12.drawIndirectCount = sup12.drawIndirectCount;
    features_.drawIndirectCount = sup12.drawIndirectCount == VK_TRUE;
    features_.shaderFloat16Int16 = sup12.shaderFloat16 == VK_TRUE && sup2.features.shaderInt16 == VK_TRUE;
    features_.hostQueryReset = sup12.hostQueryReset == VK_TRUE;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = VK_TRUE;
    f13.synchronization2 = VK_TRUE;
    f13.maintenance4 = VK_TRUE;
    // glslang emits GLSL `discard` as OpDemoteToHelperInvocation for SPIR-V 1.6 (D3D9 texkill keeps derivatives working too)
    f13.shaderDemoteToHelperInvocation = VK_TRUE;
    f13.shaderTerminateInvocation = VK_TRUE;
    VkPhysicalDeviceVulkan13Features sup13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    {
        VkPhysicalDeviceFeatures2 q13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &sup13};
        vkGetPhysicalDeviceFeatures2(physical_, &q13);
        maskFeatures(nullptr, nullptr, nullptr, &sup13);
    }
    f13.shaderIntegerDotProduct = sup13.shaderIntegerDotProduct;
    f13.subgroupSizeControl = sup13.subgroupSizeControl;
    f13.computeFullSubgroups = sup13.computeFullSubgroups;
    // gl_DrawID / gl_BaseInstance (shaderDrawParameters, optional in 1.3): the draw's record inside a merged indirect draw
    // whose instance-rate streams take firstInstance (vulkanize plan.md V4)
    VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    f11.shaderDrawParameters = sup11.shaderDrawParameters;
    features_.shaderDrawParameters = sup11.shaderDrawParameters == VK_TRUE;
    f2.pNext = &f11;
    f11.pNext = &f12;
    f12.pNext = &f13;
    f13.robustImageAccess = robustAccess_ ? sup13.robustImageAccess : VK_FALSE;
    void** tail = &f13.pNext;

    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    if (features_.extendedDynamicState3) {
        VkPhysicalDeviceExtendedDynamicState3FeaturesEXT q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 qf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &q};
        vkGetPhysicalDeviceFeatures2(physical_, &qf);
        // only the subset the D3D9 state model needs
        if (q.extendedDynamicState3ColorBlendEnable && q.extendedDynamicState3ColorBlendEquation &&
            q.extendedDynamicState3ColorWriteMask) {
            eds3.extendedDynamicState3ColorBlendEnable = VK_TRUE;
            eds3.extendedDynamicState3ColorBlendEquation = VK_TRUE;
            eds3.extendedDynamicState3ColorWriteMask = VK_TRUE;
            eds3.extendedDynamicState3PolygonMode = q.extendedDynamicState3PolygonMode;
            enabled.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
            *tail = &eds3;
            tail = &eds3.pNext;
        } else {
            features_.extendedDynamicState3 = false;
        }
    }
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT vids{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
    if (features_.vertexInputDynamicState) {
        vids.vertexInputDynamicState = VK_TRUE;
        enabled.push_back(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
        *tail = &vids;
        tail = &vids.pNext;
    }
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    if (features_.graphicsPipelineLibrary) {
        VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 qf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &q};
        vkGetPhysicalDeviceFeatures2(physical_, &qf);
        if (q.graphicsPipelineLibrary && hasExtension(exts, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME)) {
            gpl.graphicsPipelineLibrary = VK_TRUE;
            enabled.push_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
            enabled.push_back(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
            *tail = &gpl;
            tail = &gpl.pNext;
        } else {
            features_.graphicsPipelineLibrary = false;
        }
    }
    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR csd{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
    if (hasExtension(exts, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME)) {
        VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
        VkPhysicalDeviceFeatures2 qf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &q};
        vkGetPhysicalDeviceFeatures2(physical_, &qf);
        if (q.computeDerivativeGroupLinear || q.computeDerivativeGroupQuads) {
            csd.computeDerivativeGroupLinear = q.computeDerivativeGroupLinear;
            csd.computeDerivativeGroupQuads = q.computeDerivativeGroupQuads;
            enabled.push_back(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
            *tail = &csd;
            tail = &csd.pNext;
        }
    }
    VkPhysicalDeviceRobustness2FeaturesEXT rob2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    if (hasExtension(exts, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME)) {
        VkPhysicalDeviceRobustness2FeaturesEXT q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 qf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &q};
        vkGetPhysicalDeviceFeatures2(physical_, &qf);
        const bool robust2 = robustAccess_ && f2.features.robustBufferAccess == VK_TRUE && q.robustBufferAccess2 == VK_TRUE;
        if (q.nullDescriptor || robust2) {
            rob2.nullDescriptor = q.nullDescriptor;
            features_.robustness2NullDescriptor = q.nullDescriptor == VK_TRUE;
            rob2.robustBufferAccess2 = robust2 ? VK_TRUE : VK_FALSE;
            rob2.robustImageAccess2 = robust2 ? q.robustImageAccess2 : VK_FALSE;
            enabled.push_back(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
            *tail = &rob2;
            tail = &rob2.pNext;
        }
    }
    if (robustAccess_) {
        spdlog::info("vulkan: robust access: buffers {}, images {}", rob2.robustBufferAccess2 ? "on (robustness2)" : f2.features.robustBufferAccess ? "on" : "not supported",
                     rob2.robustImageAccess2 ? "on (robustness2)" : f13.robustImageAccess ? "on" : "not supported");
    }
    if (features_.memoryBudget) {
        enabled.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    }
    // residency priorities (DXVK dxvk_memory.cpp): render targets 1.0, the rest 0.5, so an oversubscribed VRAM evicts textures
    // before attachments; pageable device-local memory lets the driver move low-priority allocations out instead of failing
    VkPhysicalDeviceMemoryPriorityFeaturesEXT memPrio{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT};
    VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT pageable{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PAGEABLE_DEVICE_LOCAL_MEMORY_FEATURES_EXT};
    if (report_.memoryPriority) {
        memPrio.memoryPriority = VK_TRUE;
        enabled.push_back(VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME);
        features_.memoryPriority = true;
        *tail = &memPrio;
        tail = &memPrio.pNext;
        if (report_.pageableDeviceLocal) {
            pageable.pageableDeviceLocalMemory = VK_TRUE;
            enabled.push_back(VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME);
            features_.pageableDeviceLocal = true;
            *tail = &pageable;
            tail = &pageable.pNext;
        }
    }
    VkPhysicalDeviceFaultFeaturesEXT fault{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    if (features_.deviceFault) {
        fault.deviceFault = VK_TRUE;
        VkPhysicalDeviceFaultFeaturesEXT supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        query.pNext = &supported;
        vkGetPhysicalDeviceFeatures2(physical_, &query);
        fault.deviceFaultVendorBinary = supported.deviceFaultVendorBinary;  // the Radeon GPU Detective binary
        enabled.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        *tail = &fault;
        tail = &fault.pNext;
    }
    VkPhysicalDeviceAddressBindingReportFeaturesEXT abr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT};
    if (addrMessenger_ != VK_NULL_HANDLE && hasExtension(exts, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME)) {
        abr.reportAddressBinding = VK_TRUE;
        enabled.push_back(VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME);
        *tail = &abr;
        tail = &abr.pNext;
    }
    // AMD buffer markers (debug.crash_markers): GPU writes a value into host-visible memory when the command processor reaches
    // a command / when earlier work finished; read after a device loss to see how far the GPU got
    if (hasExtension(exts, VK_AMD_BUFFER_MARKER_EXTENSION_NAME)) {
        enabled.push_back(VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
        features_.bufferMarker = true;
    }
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR pexe{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR};
    if (wantPipelineStatistics_ && hasExtension(exts, VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME)) {
        pexe.pipelineExecutableInfo = VK_TRUE;
        enabled.push_back(VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);
        *tail = &pexe;
        tail = &pexe.pNext;
        features_.pipelineStatistics = true;
    }
    // ray tracing tier (bufferDeviceAddress is already on): acceleration structures + ray query, plus the optional extras
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayQueryFeaturesKHR rq{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    VkPhysicalDeviceRayTracingPositionFetchFeaturesKHR pf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_POSITION_FETCH_FEATURES_KHR};
    VkPhysicalDeviceOpacityMicromapFeaturesEXT omm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPACITY_MICROMAP_FEATURES_EXT};
    VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR m1{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR};
    if (withRayTracing) {
        const RayTracingFeatures& rt = features_.rayTracing;
        enabled.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
        enabled.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
        enabled.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);
        as.accelerationStructure = VK_TRUE;
        {  // the TLAS lives in the bindless set (abi.h kBindingTlas), re-pointed per frame
            VkPhysicalDeviceAccelerationStructureFeaturesKHR supAs{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
            VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &supAs};
            vkGetPhysicalDeviceFeatures2(physical_, &q);
            as.descriptorBindingAccelerationStructureUpdateAfterBind = supAs.descriptorBindingAccelerationStructureUpdateAfterBind;
            features_.rayTracing.tlasDescriptors = supAs.descriptorBindingAccelerationStructureUpdateAfterBind == VK_TRUE;
        }
        rq.rayQuery = VK_TRUE;
        *tail = &as;
        as.pNext = &rq;
        tail = &rq.pNext;
        if (rt.positionFetch) {
            enabled.push_back(VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME);
            pf.rayTracingPositionFetch = VK_TRUE;
            *tail = &pf;
            tail = &pf.pNext;
        }
        if (rt.opacityMicromap) {
            enabled.push_back(VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME);
            omm.micromap = VK_TRUE;
            *tail = &omm;
            tail = &omm.pNext;
        }
        if (rt.maintenance1) {
            enabled.push_back(VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME);
            m1.rayTracingMaintenance1 = VK_TRUE;
            *tail = &m1;
            tail = &m1.pNext;
        }
    }

    // the floor: one queue. With frame generation (framegen.mode != off at start): the swapchain's present + acquire queues in the
    // game queue's family and an async compute queue (compute-only family, else a fourth queue of the game family)
    const float priorities[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    std::vector<VkDeviceQueueCreateInfo> qcis(1, VkDeviceQueueCreateInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO});
    qcis[0].queueFamilyIndex = queueFamily_;
    qcis[0].queueCount = 1;
    qcis[0].pQueuePriorities = priorities;
    bool extraAsyncInGraphics = false, extraAsyncInCompute = false;
    if (wantFrameGenQueues_ && queueFamilyCount_ >= 3) {
        qcis[0].queueCount = 3;
        if (computeFamily_ != ~0u) {
            VkDeviceQueueCreateInfo c{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
            c.queueFamilyIndex = computeFamily_;
            c.queueCount = 1;
            c.pQueuePriorities = priorities;
            qcis.push_back(c);
            extraAsyncInCompute = true;
        } else if (queueFamilyCount_ >= 4) {
            qcis[0].queueCount = 4;
            extraAsyncInGraphics = true;
        }
    }
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2};
    dci.queueCreateInfoCount = static_cast<std::uint32_t>(qcis.size());
    dci.pQueueCreateInfos = qcis.data();
    dci.enabledExtensionCount = static_cast<std::uint32_t>(enabled.size());
    dci.ppEnabledExtensionNames = enabled.data();
    if (const VkResult r = vkCreateDevice(physical_, &dci, nullptr, &device_); r != VK_SUCCESS) {
        spdlog::error("vulkan: vkCreateDevice: {}", resultString(r));
        return false;
    }
    volkLoadDevice(device_);
    gpuevents::record(gpuevents::Kind::DeviceCreated, "vulkan");
    vkGetDeviceQueue(device_, queueFamily_, 0, &queue_);
    if (wantFrameGenQueues_ && queueFamilyCount_ >= 3) {
        fgQueues_.presentFamily = fgQueues_.acquireFamily = queueFamily_;
        vkGetDeviceQueue(device_, queueFamily_, 1, &fgQueues_.present);
        vkGetDeviceQueue(device_, queueFamily_, 2, &fgQueues_.acquire);
        if (extraAsyncInCompute) {
            fgQueues_.asyncFamily = computeFamily_;
            vkGetDeviceQueue(device_, computeFamily_, 0, &fgQueues_.async);
        } else if (extraAsyncInGraphics) {
            fgQueues_.asyncFamily = queueFamily_;
            vkGetDeviceQueue(device_, queueFamily_, 3, &fgQueues_.async);
        }
        fgQueues_.created = true;
        fgQueues_.reason.clear();
        fgtrace::setDevice(device_);
        fgtrace::nameQueue(queue_, "game");
        fgtrace::nameQueue(fgQueues_.present, "present");
        fgtrace::nameQueue(fgQueues_.acquire, "acquire");
        fgtrace::nameQueue(fgQueues_.async, "async");
        spdlog::info("vulkan: frame generation queues: game {}:0, present {}:1, acquire {}:2, async compute {}", queueFamily_, queueFamily_,
                     queueFamily_,
                     fgQueues_.async != VK_NULL_HANDLE ? std::format("{}:{}", fgQueues_.asyncFamily, extraAsyncInCompute ? 0 : 3)
                                                       : std::string("none"));
    } else if (wantFrameGenQueues_) {
        spdlog::info("vulkan: frame generation queues not created: {}", fgQueues_.reason);
    }
    return true;
}

bool Context::createAllocator() {
    VmaAllocatorCreateInfo aci{};
    aci.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
    if (features_.memoryBudget) {
        aci.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
    }
    if (features_.memoryPriority) {
        aci.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_PRIORITY_BIT;  // every allocation site sets VmaAllocationCreateInfo::priority
    }
    aci.physicalDevice = physical_;
    aci.device = device_;
    aci.instance = instance_;
    aci.vulkanApiVersion = VK_API_VERSION_1_3;
    VmaVulkanFunctions funcs{};
    if (vmaImportVulkanFunctionsFromVolk(&aci, &funcs) != VK_SUCCESS) {
        spdlog::error("vulkan: vmaImportVulkanFunctionsFromVolk failed");
        return false;
    }
    aci.pVulkanFunctions = &funcs;
    if (const VkResult r = vmaCreateAllocator(&aci, &allocator_); r != VK_SUCCESS) {
        spdlog::error("vulkan: vmaCreateAllocator: {}", resultString(r));
        return false;
    }
    return true;
}

VkResult Context::queueSubmit(const VkSubmitInfo2& submit, VkFence fence) {
    RVK_ZONE("vk::queueSubmit");
    if (lost()) return VK_ERROR_DEVICE_LOST;  // (after a loss: nothing reaches the driver, nothing is logged again)
    VkResult r;
    {
        const std::lock_guard lock(queueMutex_);
        r = vkQueueSubmit2(queue_, 1, &submit, fence);
        fgtrace::recordSubmit2("rvk", queue_, submit, fence, r);
    }
    if (r == VK_ERROR_DEVICE_LOST) reportDeviceLost("vkQueueSubmit2");
    return r;
}

VkResult Context::queueSubmit(std::uint32_t submitCount, const VkSubmitInfo* submits, VkFence fence) {
    if (lost()) return VK_ERROR_DEVICE_LOST;
    VkResult r;
    {
        const std::lock_guard lock(queueMutex_);
        r = vkQueueSubmit(queue_, submitCount, submits, fence);
        fgtrace::recordSubmit("amd-game", queue_, submitCount, submits, fence, r);
    }
    if (r == VK_ERROR_DEVICE_LOST) reportDeviceLost("vkQueueSubmit");
    return r;
}

VkResult Context::queuePresent(const VkPresentInfoKHR& present) {
    RVK_ZONE("vk::queuePresent");
    if (lost()) return VK_ERROR_DEVICE_LOST;
    VkResult r;
    {
        const std::lock_guard lock(queueMutex_);
        r = vkQueuePresentKHR(queue_, &present);
    }
    if (r == VK_ERROR_DEVICE_LOST) reportDeviceLost("vkQueuePresentKHR");
    return r;
}

// VK_EXT_device_fault: what the driver knows about the loss (AMD: the faulting page / address ranges of a GPU page fault, the
// vendor binary for Radeon GPU Detective). Logged once, at the first DEVICE_LOST any queue operation returns.
void Context::reportDeviceLost(const char* where) {
    lost_.store(true, std::memory_order_release);
    if (lostReported_.exchange(true)) return;
    // every line goes to rvk.log AND into the dump's text report (before, the report held only the first line: the fault data and the
    // unfinished crash-marker regions were logged after the dump was written)
    std::string report;
    auto line = [&report](const std::string& text) {
        spdlog::error("vulkan: {}", text);
        report += text + "\r\n";
    };
    line(std::format("DEVICE LOST at {} (validation errors so far: {})", where, validationErrors_.load()));
    if (lostReporter_) {
        const std::string text = lostReporter_();
        if (!text.empty()) line(text);
    }
    bool faultReported = false;
    std::vector<std::uint8_t> binary;
    if (!features_.deviceFault || vkGetDeviceFaultInfoEXT == nullptr) {
        line("device fault: the driver offers no VK_EXT_device_fault");
    } else {
        VkDeviceFaultCountsEXT counts{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
        VkResult r = vkGetDeviceFaultInfoEXT(device_, &counts, nullptr);
        if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
            line(std::format("device fault: vkGetDeviceFaultInfoEXT counts: {}", resultString(r)));
        } else {
            std::vector<VkDeviceFaultAddressInfoEXT> addrs(counts.addressInfoCount);
            std::vector<VkDeviceFaultVendorInfoEXT> vendors(counts.vendorInfoCount);
            binary.resize(static_cast<std::size_t>(counts.vendorBinarySize));
            VkDeviceFaultInfoEXT info{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
            info.pAddressInfos = addrs.empty() ? nullptr : addrs.data();
            info.pVendorInfos = vendors.empty() ? nullptr : vendors.data();
            info.pVendorBinaryData = binary.empty() ? nullptr : binary.data();
            r = vkGetDeviceFaultInfoEXT(device_, &counts, &info);
            faultReported = counts.addressInfoCount > 0 || counts.vendorInfoCount > 0;
            line(std::format("device fault: {} (result {}), {} address info(s), {} vendor info(s), vendor binary {} bytes{}", info.description,
                             resultString(r), counts.addressInfoCount, counts.vendorInfoCount, counts.vendorBinarySize,
                             faultReported ? "" : " (nothing of this device faulted: a hang, a TDR or another process's GPU reset)"));
            static constexpr const char* kAddrType[] = {"none", "read invalid", "write invalid", "execute invalid", "instruction pointer unknown",
                                                        "instruction pointer invalid", "instruction pointer (fault)"};
            for (std::uint32_t i = 0; i < counts.addressInfoCount && i < addrs.size(); ++i) {
                const auto t = static_cast<std::uint32_t>(addrs[i].addressType);
                line(std::format("device fault: address {} 0x{:x} (precision {} bytes): {}", i, static_cast<std::uint64_t>(addrs[i].reportedAddress),
                                 static_cast<std::uint64_t>(addrs[i].addressPrecision), t < std::size(kAddrType) ? kAddrType[t] : "?"));
                if (const std::string d = describeAddress(static_cast<std::uint64_t>(addrs[i].reportedAddress)); !d.empty()) line(std::format("device fault: address {}: {}", i, d));
            }
            for (std::uint32_t i = 0; i < counts.vendorInfoCount && i < vendors.size(); ++i) {
                line(std::format("device fault: vendor {}: {} (code 0x{:x}, data 0x{:x})", i, vendors[i].description,
                                 static_cast<std::uint64_t>(vendors[i].vendorFaultCode), static_cast<std::uint64_t>(vendors[i].vendorFaultData)));
            }
        }
    }
    // the other renderer processes on this GPU (core/gpu_events.h): a loss without a fault of its own shortly after another process's page fault
    // is that process's GPU reset (rt-shadows.md 11.2)
    gpuevents::record(faultReported ? gpuevents::Kind::LostWithFault : gpuevents::Kind::Lost, std::format("vulkan, at {}", where));
    const std::vector<std::string> others = gpuevents::reportOthers();
    for (const std::string& o : others) line(o);
    if (!faultReported && !others.empty()) {
        line("device lost without a fault of this device while other renderer processes share the GPU: check their logs first (a page fault or "
             "hang in one process resets the GPU for all of them)");
    }
    // a minidump of the process at the moment of the loss (threads, modules) + the report, next to rvk.log (core/crash_dump.h)
    if (const auto dump = crashdump::write("vulkan_device_lost", report); !dump.empty()) spdlog::error("vulkan: minidump written to {}", dump.string());
    if (!binary.empty()) {
        try {
            const auto file = paths::dataDir() / "devicefault.bin";
            if (std::FILE* f = _wfopen(file.c_str(), L"wb")) {
                std::fwrite(binary.data(), 1, binary.size(), f);
                std::fclose(f);
                spdlog::error("vulkan: device fault: vendor binary written to {}", file.string());
            }
        } catch (...) {
        }
    }
}

void Context::noteAddressBinding(bool bind, std::uint64_t base, std::uint64_t size, std::uint32_t objectType, std::uint64_t handle, const char* name, bool internalObject) {
    const std::lock_guard lock(addrMutex_);
    ++addrSeq_;
    if (bind) {
        AddrRange r;
        r.size = size;
        r.handle = handle;
        r.type = objectType;
        r.seq = addrSeq_;
        r.internal = internalObject;
        if (name != nullptr) r.name = name;
        addrLive_[base] = std::move(r);
        return;
    }
    AddrRange r;
    if (const auto it = addrLive_.find(base); it != addrLive_.end()) {
        r = std::move(it->second);
        addrLive_.erase(it);
    } else {
        r.size = size;
        r.handle = handle;
        r.type = objectType;
        r.internal = internalObject;
    }
    if (name != nullptr && *name != 0) r.name = name;  // (the debug name is known at the destroy, not at the bind)
    r.size = std::max(r.size, size);
    r.freedSeq = addrSeq_;
    addrFreed_.emplace_back(base, std::move(r));
    if (addrFreed_.size() > 16384) addrFreed_.pop_front();
}

// "" when RVK_ADDR_REPORT is off; else which bound range holds the address, or which freed range did (newest first) and how many binding events ago
std::string Context::describeAddress(std::uint64_t address) const {
    if (addrMessenger_ == VK_NULL_HANDLE) return {};
    const std::lock_guard lock(addrMutex_);
    const auto fmt = [&](std::uint64_t base, const AddrRange& r) {
        return std::format("range 0x{:x} + 0x{:x} of object type {} 0x{:x} '{}'{} (bound at event {}{})", base, r.size, r.type, r.handle, r.name, r.internal ? " [internal]" : "", r.seq,
                           r.freedSeq != 0 ? std::format(", freed at event {}", r.freedSeq) : std::string());
    };
    if (auto it = addrLive_.upper_bound(address); it != addrLive_.begin()) {
        --it;
        if (address < it->first + it->second.size) return "inside a LIVE " + fmt(it->first, it->second) + std::format(", event now {}", addrSeq_);
    }
    for (auto it = addrFreed_.rbegin(); it != addrFreed_.rend(); ++it) {
        if (address >= it->first && address < it->first + it->second.size) {
            return "inside a range that was UNBOUND (freed): " + fmt(it->first, it->second) + std::format(", event now {}", addrSeq_);
        }
    }
    std::string around;
    const auto above = addrLive_.upper_bound(address);
    if (above != addrLive_.begin()) around += "; the live range below it: " + fmt(std::prev(above)->first, std::prev(above)->second) + std::format(" (gap {} bytes)", address - (std::prev(above)->first + std::prev(above)->second.size));
    if (above != addrLive_.end()) around += "; the live range above it: " + fmt(above->first, above->second) + std::format(" (gap {} bytes)", above->first - address);
    if (!addrLive_.empty()) around += std::format("; live ranges span 0x{:x} .. 0x{:x}", addrLive_.begin()->first, std::prev(addrLive_.end())->first + std::prev(addrLive_.end())->second.size);
    return std::format("in no bound and no recently freed range (live ranges {}, freed kept {}, event now {}){}", addrLive_.size(), addrFreed_.size(), addrSeq_, around);
}

void Context::waitIdle() {
    if (device_ != VK_NULL_HANDLE) {
        const std::lock_guard lock(queueMutex_);
        vkDeviceWaitIdle(device_);
    }
}

void Context::destroy() {
    waitIdle();
    if (allocator_ != VK_NULL_HANDLE) {
        vmaDestroyAllocator(allocator_);
        allocator_ = VK_NULL_HANDLE;
    }
    if (device_ != VK_NULL_HANDLE) {
        vkDestroyDevice(device_, nullptr);
        device_ = VK_NULL_HANDLE;
        gpuevents::record(gpuevents::Kind::DeviceDestroyed, "vulkan");
    }
    if (messenger_ != VK_NULL_HANDLE) {
        vkDestroyDebugUtilsMessengerEXT(instance_, messenger_, nullptr);
        if (addrMessenger_ != VK_NULL_HANDLE) vkDestroyDebugUtilsMessengerEXT(instance_, addrMessenger_, nullptr);
        messenger_ = VK_NULL_HANDLE;
    }
    if (instance_ != VK_NULL_HANDLE) {
        vkDestroyInstance(instance_, nullptr);
        instance_ = VK_NULL_HANDLE;
    }
}

caps::Report Context::capabilities(bool pipelineLibrariesInUse) const {
    using caps::Cap;
    caps::Report r;
    r.known = device_ != VK_NULL_HANDLE;
    r.gpu = deviceName_;
    r.integratedGpu = report_.integrated;
    r.driver = report_.driverName.empty() ? std::format("version 0x{:x}", props_.driverVersion)
                                          : std::format("{} {}", report_.driverName, report_.driverInfo);
    r.api = versionString(props_.apiVersion);
    const auto set = [&](Cap c, bool available, bool enabled, std::string reason, std::string detail = {}) {
        caps::Entry& e = r[c];
        e.available = available;
        e.enabled = enabled;
        e.reason = enabled ? std::string() : (!reason.empty() ? std::move(reason) : available ? "not used" : "the GPU / driver has no support");
        e.detail = std::move(detail);
    };
    const RayTracingFeatures& rt = features_.rayTracing;
    const auto& prt = report_.rt;
    const std::string rtOff = rt.enabled ? std::string() : rt.reason;
    set(Cap::RayTracingHardware, rt.available, rt.available, rt.available ? std::string() : rt.reason,
        "VK_KHR_acceleration_structure + VK_KHR_ray_query + VK_KHR_deferred_host_operations");
    set(Cap::RayQuery, rt.available, rt.enabled, rtOff);
    const auto extra = [&](Cap c, bool hw, bool on, const char* ext) {
        set(c, hw, on, !hw ? std::format("the GPU / driver has no {}", ext) : !rt.enabled ? "ray tracing is off: " + rt.reason : "",
            ext);
    };
    extra(Cap::PositionFetch, prt.positionFetch, rt.enabled && rt.positionFetch, VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME);
    extra(Cap::OpacityMicromap, prt.opacityMicromap, rt.enabled && rt.opacityMicromap, VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME);
    set(Cap::RayTracingPipeline, prt.pipeline, false,
        prt.pipeline ? "information only: the renderer uses ray query" : "the GPU / driver has no VK_KHR_ray_tracing_pipeline",
        prt.pipeline ? std::format("max recursion {}, handle size {}", prt.maxRayRecursionDepth, prt.shaderGroupHandleSize) : "");
    set(Cap::ExtendedDynamicState3, report_.extendedDynamicState3, features_.extendedDynamicState3,
        report_.extendedDynamicState3 ? "the needed blend / write-mask subset is missing" : "");
    set(Cap::VertexInputDynamicState, report_.vertexInputDynamicState, features_.vertexInputDynamicState, "");
    {
        std::string why;
        const bool allowed = PipelineCache::librariesAllowed(*this, &why);
        set(Cap::GraphicsPipelineLibrary, report_.graphicsPipelineLibrary, features_.graphicsPipelineLibrary && pipelineLibrariesInUse && allowed,
            !features_.graphicsPipelineLibrary ? "" : !pipelineLibrariesInUse ? "off: config.toml [vulkan] pipeline_libraries = false" : !allowed ? why : "");
    }
    set(Cap::Robustness2, report_.robustness2, features_.robustness2NullDescriptor, report_.robustness2 ? "no nullDescriptor" : "");
    set(Cap::MemoryBudget, report_.memoryBudget, features_.memoryBudget, "");
    set(Cap::DeviceFault, report_.deviceFault, features_.deviceFault, "");
    set(Cap::FullScreenExclusive, fullScreenExclusiveDevice_ && surfaceCaps2_, features_.fullScreenExclusive,
        !fullScreenExclusiveDevice_ ? "the driver has no VK_EXT_full_screen_exclusive"
        : !surfaceCaps2_            ? "the Vulkan loader has no VK_KHR_get_surface_capabilities2"
                                    : "",
        "VK_EXT_full_screen_exclusive + VK_KHR_get_surface_capabilities2");
    set(Cap::ShaderDrawParameters, report_.shaderDrawParameters, features_.shaderDrawParameters, "", "gl_DrawID / gl_BaseInstance");
    set(Cap::DrawIndirectCount, report_.drawIndirectCount, features_.drawIndirectCount, "", "vkCmdDrawIndexedIndirectCount");
    // frame generation (vk/framegen.h): the manual model needs the effect DLL and a provider; the swapchain (stage F3) the queues
    const char* const kNoDll = "amd_fidelityfx_framegeneration_vk.dll is not installed (the separate frame generation download, folder rvk)";
    set(Cap::FrameGeneration, fgReport_.dllPresent, fgReport_.fsr3,
        !fgReport_.dllPresent ? kNoDll : !fgReport_.probed ? "not probed" : fgReport_.reason, fgReport_.versions);
    set(Cap::FrameGenerationMl, fgReport_.dllPresent, fgReport_.ml,
        !fgReport_.dllPresent ? kNoDll
        : fgReport_.probed    ? "the graphics driver offers no FSR 4 frame generation for this GPU (it needs a Radeon RX 9000 series)"
                              : "not probed",
        fgReport_.versions);
    set(Cap::FrameGenerationQueues, queueFamilyCount_ >= 3, fgQueues_.created,
        fgQueues_.requested ? fgQueues_.reason : "not requested: the extra queues are created when frame generation is on at startup",
        std::format("graphics queue family {} x{}, compute-only family {}", queueFamily_, queueFamilyCount_,
                    computeFamily_ != ~0u ? std::format("{} x{}", computeFamily_, computeFamilyCount_) : std::string("none")));
    // vendor RT extensions: information only (the renderer does not use them; docs/research/raytracing.md 9)
    set(Cap::ClusterAccelerationStructure, prt.clusterAccelerationStructure, false,
        prt.clusterAccelerationStructure ? "information only: nothing in the renderer builds cluster structures (static meshes are few, large BLASes)"
                                         : "the GPU / driver has no VK_NV_cluster_acceleration_structure (NVIDIA only)",
        prt.clusterAccelerationStructure ? "VK_NV_cluster_acceleration_structure" : "");
    set(Cap::RayTracingReorder, prt.invocationReorder, false,
        prt.invocationReorder ? "information only: ray query has no reorder hint (needs ray tracing pipelines)"
                              : "the GPU / driver has no VK_EXT / VK_NV_ray_tracing_invocation_reorder",
        prt.invocationReorder ? std::format("{}, hardware reordering hint: {}", prt.invocationReorderName, prt.invocationReorderReorders ? "reorders" : "none (no-op)")
                              : std::string());
    set(Cap::SamplerAnisotropy, features_.samplerAnisotropy, features_.samplerAnisotropy, "",
        features_.samplerAnisotropy ? std::format("max {:.0f}x", features_.maxAnisotropy) : "");
    if (prt.accelerationStructure) {
        r.properties.emplace_back("acceleration structures",
                                  std::format("max geometries {}, max instances {}, max primitives {}, scratch alignment {}, "
                                              "AS descriptors per stage {} / per set {}",
                                              prt.maxGeometryCount, prt.maxInstanceCount, prt.maxPrimitiveCount,
                                              prt.minScratchOffsetAlignment, prt.maxPerStageDescriptorAccelerationStructures,
                                              prt.maxDescriptorSetAccelerationStructures));
    }
    if (prt.maintenance1) r.properties.emplace_back("ray tracing maintenance1", rt.enabled && rt.maintenance1 ? "enabled" : "available");
    appendFeatureSurvey(r);
    return r;
}

void Context::appendFeatureSurvey(caps::Report& r) const {
    if (physical_ == VK_NULL_HANDLE) return;
    std::uint32_t n = 0;
    vkEnumerateDeviceExtensionProperties(physical_, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> exts(n);
    vkEnumerateDeviceExtensionProperties(physical_, nullptr, &n, exts.data());
    const auto has = [&](const char* name) { return hasExtension(exts, name); };
    const auto yn = [](bool b) { return b ? "supported" : "unsupported"; };

    VkPhysicalDeviceFragmentShadingRateFeaturesKHR vrs{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
    VkPhysicalDeviceMeshShaderFeaturesEXT mesh{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    VkPhysicalDeviceOpacityMicromapFeaturesEXT omm{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPACITY_MICROMAP_FEATURES_EXT};
    VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    const bool hasVrs = has(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
    const bool hasMesh = has(VK_EXT_MESH_SHADER_EXTENSION_NAME);
    const bool hasOmm = has(VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME);
    // only the structures of listed extensions are chained
    void** tail = &f2.pNext;
    const auto chain = [&](bool on, auto& s) {
        if (!on) return;
        *tail = &s;
        tail = &s.pNext;
    };
    chain(true, v13);
    chain(hasVrs, vrs);
    chain(hasMesh, mesh);
    chain(hasOmm, omm);
    vkGetPhysicalDeviceFeatures2(physical_, &f2);

    r.properties.emplace_back("vrs (VK_KHR_fragment_shading_rate)",
                              hasVrs ? std::format("{}: pipeline {}, primitive {}, attachment {}", "supported", yn(vrs.pipelineFragmentShadingRate == VK_TRUE),
                                                   yn(vrs.primitiveFragmentShadingRate == VK_TRUE), yn(vrs.attachmentFragmentShadingRate == VK_TRUE))
                                     : "unsupported");
    r.properties.emplace_back("mesh shaders (VK_EXT_mesh_shader)",
                              hasMesh ? std::format("supported: task {}, mesh {}", yn(mesh.taskShader == VK_TRUE), yn(mesh.meshShader == VK_TRUE)) : "unsupported");
    r.properties.emplace_back("opacity micromap (VK_EXT_opacity_micromap)", hasOmm ? std::format("extension listed, feature {}", yn(omm.micromap == VK_TRUE)) : "unsupported");
    const bool serNv = has("VK_NV_ray_tracing_invocation_reorder");
    const bool serExt = has("VK_EXT_ray_tracing_invocation_reorder");
    r.properties.emplace_back("shader execution reordering",
                              serNv || serExt ? std::format("{}{}{}", serNv ? "VK_NV_ray_tracing_invocation_reorder " : "", serExt ? "VK_EXT_ray_tracing_invocation_reorder " : "", "listed")
                                              : "unsupported (neither the NV nor the EXT extension)");
    r.properties.emplace_back("other", std::format("ray tracing position fetch {}, pipeline {}, maintenance1 {}, cooperative matrix {}, descriptor buffer {}, "
                                                   "host image copy {}, present wait {}, work-graph-like (VK_AMDX_shader_enqueue) {}, cluster acceleration structure {}",
                                                   yn(has(VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME)), yn(has(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME)),
                                                   yn(has(VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME)), yn(has(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)),
                                                   yn(has(VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME)), yn(has(VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME)),
                                                   yn(has(VK_KHR_PRESENT_WAIT_EXTENSION_NAME)), yn(has("VK_AMDX_shader_enqueue")),
                                                   yn(has("VK_NV_cluster_acceleration_structure"))));
    // subgroup sizes
    VkPhysicalDeviceVulkan13Properties p13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
    VkPhysicalDeviceVulkan11Properties p11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    p2.pNext = &p11;
    p11.pNext = &p13;
    vkGetPhysicalDeviceProperties2(physical_, &p2);
    r.properties.emplace_back("wave / subgroup size",
                              std::format("{} (min {}, max {}), size control {}", p11.subgroupSize, p13.minSubgroupSize, p13.maxSubgroupSize,
                                          yn(v13.subgroupSizeControl == VK_TRUE)));
    // resizable BAR: a device-local heap that is also host visible and bigger than the legacy 256 MiB window
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(physical_, &mp);
    VkDeviceSize bar = 0;
    for (std::uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
        if ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0 && (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0) {
            bar = std::max(bar, mp.memoryHeaps[mp.memoryTypes[i].heapIndex].size);
        }
    }
    r.properties.emplace_back("resizable BAR (device-local + host-visible heap)",
                              bar > (256ull << 20) ? std::format("supported ({} MiB)", bar >> 20) : bar != 0 ? std::format("window only ({} MiB)", bar >> 20) : "none");
}

bool Context::namesEnabled() const {
    return debugUtils_ && device_ != VK_NULL_HANDLE && vkSetDebugUtilsObjectNameEXT != nullptr && names::enabled();
}

void Context::setName(VkObjectType type, std::uint64_t handle, const char* name) const {
    if (!namesEnabled()) {
        return;
    }
    VkDebugUtilsObjectNameInfoEXT info{VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT};
    info.objectType = type;
    info.objectHandle = handle;
    info.pObjectName = name;
    vkSetDebugUtilsObjectNameEXT(device_, &info);
}

}  // namespace rvk::vk
