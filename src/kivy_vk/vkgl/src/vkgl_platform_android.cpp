/*
 * vkgl_platform_android.cpp - Android (see vkgl_platform.h).
 *
 * Vulkan is the system's: libvulkan.so, its loader, which every Android this
 * is built for has. Nothing of it is linked; it is opened here, as a driver
 * is on the other platforms. A window's surface is made on its
 * ANativeWindow.
 */

#include "vkgl_platform.h"

#include <dlfcn.h>

namespace vkgl {
namespace platform {

PFN_vkGetInstanceProcAddr loadDriver(const std::string &driver, std::string &error) {
    /* By name, a library is looked for where the system's linker looks for
       the libraries of the app. */
    std::string path = driver;
    if (driver.empty()) path = "libvulkan.so";
    else if (driver == "swiftshader") path = "libvk_swiftshader.so";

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

const char *surfaceExtension() { return "VK_KHR_android_surface"; }

void layerSettings(std::vector<VkLayerSettingEXT> &) {}

VkResult createSurface(VkInstance instance, void *nativeHandle, VkSurfaceKHR *surface) {
    VkAndroidSurfaceCreateInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    info.window = (struct ANativeWindow *)nativeHandle;
    return vkCreateAndroidSurfaceKHR(instance, &info, nullptr, surface);
}

bool displayKeepsImages() { return false; }

void *scopeEnter() { return nullptr; }

void scopeLeave(void *) {}

} /* namespace platform */
} /* namespace vkgl */
