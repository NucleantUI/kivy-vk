/*
 * vkgl_platform_apple.cpp - macOS and iOS (see vkgl_platform.h).
 *
 * Vulkan is MoltenVK unless another driver is asked for; Apple's platforms
 * have no Vulkan loader, so the driver's library is opened here. A window's
 * surface is made on its CAMetalLayer.
 *
 * On iOS MoltenVK is no library beside the extension: an app there takes no
 * bare library, so it is a framework of the app, which the extension is
 * linked against (setup.py).
 *
 * Plain C++: the two things needed from Objective-C are runtime functions.
 */

#include "vkgl_platform.h"

#include <cstdlib>

#include <TargetConditionals.h>
#include <dlfcn.h>

extern "C" {
void *objc_autoreleasePoolPush(void);
void objc_autoreleasePoolPop(void *);
}

namespace vkgl {
namespace platform {

PFN_vkGetInstanceProcAddr loadDriver(const std::string &driver, std::string &error) {
    std::string path = driver;
#if TARGET_OS_IPHONE
    /* The framework this extension is linked against, so it is open
       already: asked for by the name it has, for its
       vkGetInstanceProcAddr. Not by that symbol itself: the pointer volk
       fills has the same name. */
    if (driver.empty()) path = "@rpath/MoltenVK.framework/MoltenVK";
#else
    /* By name, a driver is looked for where this extension's run paths
       say: beside the other libraries Kivy was built against. */
    if (driver.empty()) path = "@rpath/libMoltenVK.dylib";
    else if (driver == "swiftshader") path = "@rpath/libvk_swiftshader.dylib";
#endif

    void *library = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        const char *reason = dlerror();
        error = "the Vulkan driver could not be opened: " + std::string(reason ? reason : path.c_str());
        return nullptr;
    }
    void *entry = dlsym(library, "vkGetInstanceProcAddr");
    if (!entry) {
        error = "not a Vulkan driver (no vkGetInstanceProcAddr): " + path;
        dlclose(library);
        return nullptr;
    }
    return reinterpret_cast<PFN_vkGetInstanceProcAddr>(entry);
}

const char *surfaceExtension() { return "VK_EXT_metal_surface"; }

void layerSettings(std::vector<VkLayerSettingEXT> &settings) {
    /* Never bind descriptors through Metal argument buffers. On Apple
       silicon MoltenVK would, and an image imported from elsewhere is then
       not made resident for sampling; a handful of textures per set gains
       nothing from them. */
    static const int32_t never = 0; /* MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS_NEVER */
    VkLayerSettingEXT setting{};
    setting.pLayerName = "MoltenVK";
    setting.pSettingName = "MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS";
    setting.type = VK_LAYER_SETTING_TYPE_INT32_EXT;
    setting.valueCount = 1;
    setting.pValues = &never;
    settings.push_back(setting);

    /* MoltenVK logs every instance, device and pipeline at "info". Keep
       warnings and errors, unless the environment asks for something. */
    if (!std::getenv("MVK_CONFIG_LOG_LEVEL")) {
        static const int32_t warnings = 2; /* MVK_CONFIG_LOG_LEVEL_WARNING */
        VkLayerSettingEXT logLevel{};
        logLevel.pLayerName = "MoltenVK";
        logLevel.pSettingName = "MVK_CONFIG_LOG_LEVEL";
        logLevel.type = VK_LAYER_SETTING_TYPE_INT32_EXT;
        logLevel.valueCount = 1;
        logLevel.pValues = &warnings;
        settings.push_back(logLevel);
    }
}

VkResult createSurface(VkInstance instance, void *nativeHandle, VkSurfaceKHR *surface) {
    VkMetalSurfaceCreateInfoEXT info{};
    info.sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT;
    info.pLayer = (const CAMetalLayer *)nativeHandle;
    return vkCreateMetalSurfaceEXT(instance, &info, nullptr, surface);
}

bool displayKeepsImages() { return true; }

void *scopeEnter() { return objc_autoreleasePoolPush(); }

void scopeLeave(void *token) { objc_autoreleasePoolPop(token); }

} /* namespace platform */
} /* namespace vkgl */
