/*
 * vkgl_surface.cpp - framebuffer 0, and getting it on screen.
 *
 * With a window, framebuffer 0 is the window's own picture: the swapchain
 * image the frame is shown from. The first call of a frame that needs
 * framebuffer 0 acquires it, the frame draws into it, and present hands it
 * to the display. Nothing is copied, and nothing is read from it: its images
 * are for the display alone, unless the surface was made readable.
 *
 * A swapchain image's first row is the top of the picture, where GL has the
 * bottom: GL's draws are turned over for it, as they are for a target of the
 * direct part (RenderTarget::topDown).
 *
 * A frame, with a window:
 *
 *   acquire (signals the frame slot's acquire semaphore), at the first
 *     clear or draw into framebuffer 0
 *   the window's pass, into the image; the first submit that holds some of
 *     it waits on that semaphore
 *   present: the pass ends as the frame's last (depth and stencil are not
 *     stored), the image goes to PRESENT_SRC; the submit signals the
 *     image's render semaphore and, as every submit, does not wait for the
 *     GPU
 *   vkQueuePresentKHR, waiting on the render semaphore
 *   the frame is over: the next one takes the other slot (Frame::advance)
 *
 * Without an image to draw into (a surface made with no window, a window
 * with no area, one the system took away), framebuffer 0 is an image of the
 * surface's own, stored GL's way, and present only ends the frame.
 *
 * Without vsync, on a display that keeps its images
 * (platform::displayKeepsImages: a CAMetalLayer), framebuffer 0 is the
 * surface's own image with a window, too. Such a display shows one image and
 * has the others waiting; it gives none of them back before its next
 * refresh, and whoever then asks for one more waits for that refresh. A
 * frame drawn into the display's image is so waited for by the display,
 * vsync or not. Drawn into the surface's own image, it is waited for by
 * nothing: present hands the display a copy when the display has an image
 * to take it with (displayTakesFrame), and a frame that comes sooner than
 * that is drawn and not shown, which the display could not have done with
 * it either. The copy is where the rows are turned: the surface's image has
 * GL's first row first, the display's has the top one.
 *
 * Either way framebuffer 0 has a depth/stencil image. What that holds is
 * gone after present, as GL has it after a swap.
 *
 * The swapchain has the size the app gave the surface. It is made again when
 * that changes, when vsync or readable changes, and when acquire or present
 * say it is out of date.
 *
 * The window can go and another one come while the surface stays (Android
 * takes an app's window away whenever the app is not in front): see
 * setSurfaceWindow.
 */

#include "vkgl_internal.h"

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace vkgl {

/* MARK: - Framebuffer 0's images */

static void retireFramebuffer(Context &context, VkFramebuffer &framebuffer) {
    if (framebuffer == VK_NULL_HANDLE) return;
    const VkFramebuffer old = framebuffer;
    const VkDevice owner = context.device.device;
    context.frame.endPassOn(old);
    context.frame.retire([owner, old] { vkDestroyFramebuffer(owner, old, nullptr); });
    framebuffer = VK_NULL_HANDLE;
}

/* Every framebuffer made with the depth/stencil image. */
void Context::retireSurfaceFramebuffers(Surface &target) {
    retireFramebuffer(*this, target.vkFramebuffer);
    for (VkFramebuffer &framebuffer : target.swapchainFramebuffers) retireFramebuffer(*this, framebuffer);
}

/* The surface's own images; the swapchain's stay (destroySwapchain). */
void Context::retireSurfaceImages(Surface &target) {
    retireSurfaceFramebuffers(target);
    retireImage(target.color);
    retireImage(target.depthStencil);
    target.color = nullptr;
    target.depthStencil = nullptr;
}

bool Context::surfaceTarget(Surface &target, RenderTarget *out) {
    Image *color = nullptr;
    VkFramebuffer *framebuffer = nullptr;
    /* The display's image, unless the surface's frames are its own. A frame
       that has the display's image keeps it: `ownFrames` may have changed
       with the swapchain that image is of. */
    if ((target.acquired || !target.ownFrames) && acquireImage(target)) {
        color = target.swapchainImages[target.imageIndex];
        framebuffer = &target.swapchainFramebuffers[target.imageIndex];
    } else {
        if (target.color && (target.color->width != target.width || target.color->height != target.height)) {
            retireFramebuffer(*this, target.vkFramebuffer);
            retireImage(target.color);
            target.color = nullptr;
        }
        if (!target.color) {
            target.color = Image::create(
                device, target.width, target.height, kColorFormat, 1, kColorUsage, VK_IMAGE_ASPECT_COLOR_BIT);
        }
        color = target.color;
        framebuffer = &target.vkFramebuffer;
    }
    if (color && target.depthStencil &&
        (target.depthStencil->width != color->width || target.depthStencil->height != color->height)) {
        retireSurfaceFramebuffers(target);
        retireImage(target.depthStencil);
        target.depthStencil = nullptr;
    }
    if (color && !target.depthStencil) target.depthStencil = makeDepthStencilImage(color->width, color->height);
    if (!color || !target.depthStencil) {
        setLastError("could not allocate framebuffer 0");
        return false;
    }
    const VkRenderPass pass = frame.renderPass(color->format, target.depthStencil->format);
    if (pass == VK_NULL_HANDLE) return false;
    if (*framebuffer == VK_NULL_HANDLE) *framebuffer = makeVkFramebuffer(pass, *color, target.depthStencil);
    if (*framebuffer == VK_NULL_HANDLE) return false;
    out->color = color;
    out->depthStencil = target.depthStencil;
    out->framebuffer = *framebuffer;
    out->renderPass = pass;
    out->window = true;
    out->counts = &target.counts;
    out->topDown = color->swapchain;
    return true;
}

/* MARK: - Surfaces */

Surface *Context::createSurface(void *nativeHandle, int width, int height) {
    platform::Scope scope;
    std::unique_ptr<Surface> created(new Surface());
    created->width = std::max(1, std::min(width, kMaxTextureSize));
    created->height = std::max(1, std::min(height, kMaxTextureSize));
    created->viewport[2] = created->scissorBox[2] = created->width;
    created->viewport[3] = created->scissorBox[3] = created->height;

    if (nativeHandle && !attachWindow(*created, nativeHandle)) return nullptr;

    Surface *result = created.release();
    surfaces.push_back(result);
    if (!surface) makeCurrent(result);
    return result;
}

/* What showing framebuffer 0 in a window needs: the window's Vulkan surface,
   the semaphores of a present and a swapchain. false, with nothing of it
   left, when the device cannot show anything in this window. */
bool Context::attachWindow(Surface &target, void *nativeHandle) {
    if (!device.hasSwapchain) {
        setLastError("this Vulkan device cannot present to a window");
        return false;
    }
    target.nativeHandle = nativeHandle;
    VkBool32 supported = VK_FALSE;
    VkSemaphoreCreateInfo semaphoreInfo{};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    bool ok =
        platform::createSurface(device.instance, nativeHandle, &target.vkSurface) == VK_SUCCESS &&
        vkGetPhysicalDeviceSurfaceSupportKHR(
            device.physicalDevice, device.queueFamilyIndex, target.vkSurface, &supported) == VK_SUCCESS &&
        supported;
    for (VkSemaphore &semaphore : target.acquireSemaphores) {
        ok = ok && vkCreateSemaphore(device.device, &semaphoreInfo, nullptr, &semaphore) == VK_SUCCESS;
    }
    if (!ok) {
        setLastError("could not create a Vulkan surface for the window");
        detachWindow(target);
        return false;
    }
    /* May fail for now (a window with no area yet): each frame tries again. */
    target.swapchainStale = !makeSwapchain(target);
    return true;
}

/* The other way: the surface is left, shown nowhere. */
void Context::detachWindow(Surface &target) {
    /* A frame begun in an image of this window ends unshown, and what was
       recorded into the image is done with before the image goes. */
    if (target.acquired) frame.finish();
    for (VkSemaphore semaphore : target.acquireSemaphores) {
        frame.windowWaits.erase(
            std::remove(frame.windowWaits.begin(), frame.windowWaits.end(), semaphore), frame.windowWaits.end());
    }
    destroySwapchain(target);
    for (VkSemaphore &semaphore : target.acquireSemaphores) {
        if (semaphore != VK_NULL_HANDLE) vkDestroySemaphore(device.device, semaphore, nullptr);
        semaphore = VK_NULL_HANDLE;
    }
    if (target.vkSurface != VK_NULL_HANDLE) vkDestroySurfaceKHR(device.instance, target.vkSurface, nullptr);
    target.vkSurface = VK_NULL_HANDLE;
    target.nativeHandle = nullptr;
    target.swapchainStale = false;
    target.withoutImage = false;
}

/* Another window for the surface, or none (nullptr). Always from nothing,
   also for the handle it has: a window that went and came back can be at
   the address it was at. */
bool Context::setSurfaceWindow(Surface &target, void *nativeHandle) {
    platform::Scope scope;
    detachWindow(target);
    return !nativeHandle || attachWindow(target, nativeHandle);
}

bool Context::resizeSurface(Surface &target, int width, int height) {
    platform::Scope scope;
    /* The images follow when they are next drawn into (surfaceTarget), the
       swapchain when its next image is acquired. A frame that has its image
       already keeps it. */
    target.width = std::max(1, std::min(width, kMaxTextureSize));
    target.height = std::max(1, std::min(height, kMaxTextureSize));
    if (target.vkSurface != VK_NULL_HANDLE) target.swapchainStale = true;
    return true;
}

/* The swapchain's images as ones that can be copied from, or as the
   display's alone. What it was before. */
bool Context::setSurfaceReadable(Surface &target, bool readable) {
    const bool before = target.readable;
    if (before != readable) {
        target.readable = readable;
        if (target.vkSurface != VK_NULL_HANDLE) target.swapchainStale = true;
    }
    return before;
}

void Context::makeCurrent(Surface *target) {
    if (surface == target) return;
    /* A pass into the old framebuffer 0 must not go on into the new one. */
    frame.endPass(frame.window);
    if (surface) {
        std::memcpy(surface->viewport, viewport, sizeof(viewport));
        std::memcpy(surface->scissorBox, scissorBox, sizeof(scissorBox));
    }
    surface = target;
    if (surface) {
        std::memcpy(viewport, surface->viewport, sizeof(viewport));
        std::memcpy(scissorBox, surface->scissorBox, sizeof(scissorBox));
    }
}

void Context::destroySurface(Surface *target) {
    if (!target) return;
    platform::Scope scope;
    auto position = std::find(surfaces.begin(), surfaces.end(), target);
    if (position == surfaces.end()) return;
    surfaces.erase(position);
    if (surface == target) {
        frame.endPass(frame.window);
        surface = nullptr;
    }
    retireSurfaceImages(*target);
    /* Everything recorded is done with before the swapchain goes. */
    frame.finish();
    detachWindow(*target);
    delete target;
}

/* MARK: - Swapchain */

void Context::destroySwapchain(Surface &target) {
    if (target.swapchain == VK_NULL_HANDLE) return;
    for (VkFramebuffer framebuffer : target.swapchainFramebuffers) frame.endPassOn(framebuffer);
    vkDeviceWaitIdle(device.device);
    for (VkFramebuffer framebuffer : target.swapchainFramebuffers) {
        if (framebuffer != VK_NULL_HANDLE) vkDestroyFramebuffer(device.device, framebuffer, nullptr);
    }
    target.swapchainFramebuffers.clear();
    for (Image *image : target.swapchainImages) image->destroy(device);
    target.swapchainImages.clear();
    for (VkSemaphore semaphore : target.renderSemaphores) vkDestroySemaphore(device.device, semaphore, nullptr);
    target.renderSemaphores.clear();
    vkDestroySwapchainKHR(device.device, target.swapchain, nullptr);
    target.swapchain = VK_NULL_HANDLE;
    target.acquired = false;
}

/* A swapchain for the surface as it is now; the one before is replaced.
   false, with no swapchain left, when the window has no area or on error. */
bool Context::makeSwapchain(Surface &target) {
    VkSurfaceCapabilitiesKHR capabilities{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(device.physicalDevice, target.vkSurface, &capabilities) !=
        VK_SUCCESS) {
        destroySwapchain(target);
        return false;
    }
    /* The size the app gave the surface, which is the size it lays out and
       draws for: the images are framebuffer 0. Where the window is another
       size for now, the system fits them to it. (Not currentExtent: Android
       has it turned to the display's natural orientation while the display
       is turned, which is not what is drawn.) */
    const VkExtent2D area = capabilities.currentExtent;
    VkExtent2D extent{};
    extent.width = std::min(
        std::max((uint32_t)target.width, capabilities.minImageExtent.width), capabilities.maxImageExtent.width);
    extent.height = std::min(
        std::max((uint32_t)target.height, capabilities.minImageExtent.height), capabilities.maxImageExtent.height);
    if (area.width == 0 || area.height == 0 || extent.width == 0 || extent.height == 0) {
        destroySwapchain(target);
        return false;
    }

    /* What Kivy draws is already encoded for the display, so a plain UNORM
       format: nothing is to convert it again. */
    uint32_t count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(device.physicalDevice, target.vkSurface, &count, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(count);
    vkGetPhysicalDeviceSurfaceFormatsKHR(device.physicalDevice, target.vkSurface, &count, formats.data());
    formats.resize(count);
    if (formats.empty()) {
        destroySwapchain(target);
        return false;
    }
    VkSurfaceFormatKHR chosen = formats[0];
    for (const VkSurfaceFormatKHR &format : formats) {
        if ((format.format == VK_FORMAT_B8G8R8A8_UNORM || format.format == VK_FORMAT_R8G8B8A8_UNORM) &&
            format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            chosen = format;
            break;
        }
    }

    VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
    if (!target.vsync) {
        count = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(device.physicalDevice, target.vkSurface, &count, nullptr);
        std::vector<VkPresentModeKHR> modes(count);
        vkGetPhysicalDeviceSurfacePresentModesKHR(device.physicalDevice, target.vkSurface, &count, modes.data());
        modes.resize(count);
        if (std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_IMMEDIATE_KHR) != modes.end()) {
            presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        } else if (std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_MAILBOX_KHR) != modes.end()) {
            presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
        }
    }

    uint32_t imageCount = capabilities.minImageCount + 1;
    if (capabilities.maxImageCount > 0) imageCount = std::min(imageCount, capabilities.maxImageCount);

    /* Without vsync, and the display still keeps its images: the frames are
       drawn into the surface's own image, and copied into these. Not
       without knowing how long a refresh takes: that says when the display
       can take a frame. */
    const bool ownFrames =
        presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR && device.hasDisplayTiming && platform::displayKeepsImages() &&
        (capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0;

    /* Drawn into and shown, nothing else: images the display alone reads
       are the ones it can do the most with (a CAMetalLayer's framebufferOnly
       stays on). TRANSFER_SRC, where there is, only for a surface that is
       to be read back. */
    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    target.swapchainReadable =
        target.readable && (capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    if (target.swapchainReadable) usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    /* Also for the one frame that was drawn into the surface's own image
       before vsync was turned on (present). */
    const bool takesCopy =
        ownFrames ||
        (target.copiesOwn && (capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0);
    if (takesCopy) usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if ((capabilities.supportedCompositeAlpha & alpha) == 0) {
        for (uint32_t bit = 1; bit <= VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR; bit <<= 1) {
            if (capabilities.supportedCompositeAlpha & bit) {
                alpha = (VkCompositeAlphaFlagBitsKHR)bit;
                break;
            }
        }
    }

    /* The one before goes first, and is not handed over as oldSwapchain.
       MoltenVK (1.3.0, initCAMetalLayer) sets the layer's drawable size, then,
       when the old swapchain still has a frame the display has not taken,
       sets it to 1x1 to force that frame out, and leaves it there: every
       frame after is one pixel, stretched over the window. Destroyed first,
       the 1x1 comes before the size is set. Costs nothing elsewhere: no image
       of the old one was going to be reused. */
    destroySwapchain(target);
    VkSwapchainCreateInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    info.surface = target.vkSurface;
    info.minImageCount = imageCount;
    info.imageFormat = chosen.format;
    info.imageColorSpace = chosen.colorSpace;
    info.imageExtent = extent;
    info.imageArrayLayers = 1;
    info.imageUsage = usage;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    /* The picture is upright. Where the display is turned against the way
       it was built (Android: currentTransform says how), the system turns
       the image; handing it over turned already would be drawing it turned. */
    target.turnedBySystem = capabilities.currentTransform != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR &&
                            (capabilities.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) != 0;
    info.preTransform = target.turnedBySystem ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : capabilities.currentTransform;
    info.compositeAlpha = alpha;
    info.presentMode = presentMode;
    info.clipped = VK_TRUE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    const VkResult result = vkCreateSwapchainKHR(device.device, &info, nullptr, &swapchain);
    if (result != VK_SUCCESS) {
        setLastError("vkCreateSwapchainKHR failed (" + std::to_string((int)result) + ")");
        return false;
    }
    target.swapchain = swapchain;
    target.ownFrames = ownFrames;
    target.swapchainTakesCopy = takesCopy;
    /* Asked of the new one: the window can be on another display now. */
    target.refreshNanoseconds = 0;
    count = 0;
    vkGetSwapchainImagesKHR(device.device, swapchain, &count, nullptr);
    std::vector<VkImage> images(count);
    vkGetSwapchainImagesKHR(device.device, swapchain, &count, images.data());
    images.resize(count);
    VkSemaphoreCreateInfo semaphoreInfo{};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (uint32_t index = 0; index < count; index++) {
        Image *image = Image::wrap(device, images[index], (int)extent.width, (int)extent.height, chosen.format, usage);
        VkSemaphore semaphore = VK_NULL_HANDLE;
        if (!image || vkCreateSemaphore(device.device, &semaphoreInfo, nullptr, &semaphore) != VK_SUCCESS) {
            if (image) image->destroy(device);
            setLastError("could not create the views and semaphores of the swapchain");
            destroySwapchain(target);
            return false;
        }
        target.swapchainImages.push_back(image);
        target.renderSemaphores.push_back(semaphore);
    }
    target.swapchainFramebuffers.assign(count, VK_NULL_HANDLE);
    return true;
}

/* MARK: - A frame's image */

/* The swapchain image that is framebuffer 0 for this frame: acquired by the
   first call of the frame that asks, kept until present. false when there is
   none to draw into. */
bool Context::acquireImage(Surface &target) {
    if (target.acquired) return true;
    if (target.vkSurface == VK_NULL_HANDLE || target.withoutImage) return false;
    platform::Scope scope;

    /* The slot is the frame's own from here on: what the frame before last
       left on its acquire semaphore is over. */
    frame.slot();
    const VkSemaphore acquireSemaphore = target.acquireSemaphores[frame.current];
    uint32_t imageIndex = 0;
    bool acquired = false;
    for (int attempt = 0; attempt < 2 && !acquired; attempt++) {
        if (target.swapchain == VK_NULL_HANDLE || target.swapchainStale) {
            target.swapchainStale = false;
            if (!makeSwapchain(target)) break;
        }
        const VkResult result = vkAcquireNextImageKHR(
            device.device, target.swapchain, UINT64_MAX, acquireSemaphore, VK_NULL_HANDLE, &imageIndex);
        if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
            /* Suboptimal still shows; a new swapchain comes next frame. Not
               when it is the turning left to the system that is called so:
               every frame of every swapchain would be. */
            if (result == VK_SUBOPTIMAL_KHR && !target.turnedBySystem) target.swapchainStale = true;
            acquired = true;
        } else if (result == VK_ERROR_OUT_OF_DATE_KHR) {
            target.swapchainStale = true;
        } else {
            std::fprintf(stderr, "kivy_vkgl: vkAcquireNextImageKHR failed (%d)\n", (int)result);
            break;
        }
    }
    if (!acquired) {
        /* Not asked again by every draw of the frame. */
        target.withoutImage = true;
        return false;
    }
    target.acquired = true;
    target.imageIndex = imageIndex;
    /* What the image held is not wanted: it holds nothing. */
    target.swapchainImages[imageIndex]->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    frame.windowWaits.push_back(acquireSemaphore);
    return true;
}

/* MARK: - Present */

static uint64_t nanoseconds() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/* A display that keeps its images takes the waiting ones back at its next
   refresh: it can be handed as many frames a refresh as it has images
   waiting, and is waited for with one more. Which of its images are back
   cannot be asked, so the frames it is handed are kept that part of a
   refresh apart. */
bool Context::displayTakesFrame(Surface &target) {
    const uint64_t now = nanoseconds();
    /* A window can move to another display: asked again every second. */
    if (target.swapchain != VK_NULL_HANDLE &&
        (target.refreshNanoseconds == 0 || now - target.refreshAsked >= 1000000000ull)) {
        VkRefreshCycleDurationGOOGLE refresh{};
        if (vkGetRefreshCycleDurationGOOGLE(device.device, target.swapchain, &refresh) == VK_SUCCESS) {
            target.refreshNanoseconds = refresh.refreshDuration;
        }
        target.refreshAsked = now;
    }
    const uint64_t waiting = target.swapchainImages.size() > 1 ? target.swapchainImages.size() - 1 : 1;
    /* Not known yet how long a refresh takes: handed over, and waited for
       if it comes to that. And always when a test asked for what is shown. */
    if (!target.captureNext && target.handedOver != 0 && target.refreshNanoseconds != 0 &&
        now - target.handedOver < target.refreshNanoseconds / waiting) {
        return false;
    }
    target.handedOver = now;
    return true;
}

/* A frame that was drawn and not shown is the last one until another is
   drawn: the screen still gets it, once the display can take it. Asked by
   the window at every refresh. */
bool Context::showUnshown(Surface &target) {
    if (!target.unshown) return false;
    Image *own = target.color;
    if (target.acquired || target.vkSurface == VK_NULL_HANDLE || !own ||
        own->layout == VK_IMAGE_LAYOUT_UNDEFINED || own->width != target.width || own->height != target.height) {
        /* Nothing of it is left to show: the surface has another size, or
           no window. */
        target.unshown = false;
        return false;
    }
    /* The next frame is being drawn into it: that one's present shows it. */
    if (target.vkFramebuffer != VK_NULL_HANDLE && frame.window.passFramebuffer == target.vkFramebuffer) return false;
    if (!displayTakesFrame(target)) return false;
    return present(target, true);
}

bool Context::present(Surface &target, bool again) {
    platform::Scope scope;
    /* The frame is in the surface's own image, and is shown as a copy of
       it, if the display can take one now. */
    const bool ownFrame = (target.ownFrames || again) && !target.acquired && target.vkSurface != VK_NULL_HANDLE;
    const bool shown = !ownFrame || again || displayTakesFrame(target);
    target.unshown = ownFrame && !shown;
    /* A window, and nothing in this frame asked for framebuffer 0: there is
       still a picture to hand over. */
    target.copiesOwn = ownFrame;
    if (shown && !target.acquired && !target.withoutImage) acquireImage(target);
    target.copiesOwn = false;
    target.withoutImage = false;
    if (!target.acquired) {
        /* No image for the frame that was left unshown: it stays so. */
        if (again) return false;
        const bool own =
            target.vkFramebuffer != VK_NULL_HANDLE && frame.window.passFramebuffer == target.vkFramebuffer;
        frame.endPass(frame.window, own);
        if (!shown) {
            /* Drawn, and not shown: the GPU is not waited for either, the
               next frame takes the other slot. */
            frame.submit();
            frame.advance();
            return true;
        }
        /* Nothing to show it on: the frame is just finished. */
        frame.finish();
        return target.vkSurface == VK_NULL_HANDLE;
    }

    const uint32_t imageIndex = target.imageIndex;
    Image &image = *target.swapchainImages[imageIndex];
    /* A pass of another surface's is not this frame's to end as its last. */
    const VkFramebuffer framebuffer = ownFrame ? target.vkFramebuffer : target.swapchainFramebuffers[imageIndex];
    if (framebuffer == VK_NULL_HANDLE || frame.window.passFramebuffer != framebuffer) frame.endPass(frame.window);
    if (ownFrame) {
        /* The frame's last pass, and its picture into the display's image,
           every pixel of it. Bottom up: GL's first row is the display's
           last. */
        frame.endPass(frame.window, true);
        Image *own = target.color;
        if (own && own->layout != VK_IMAGE_LAYOUT_UNDEFINED && target.swapchainTakesCopy) {
            frame.transition(*own, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, frame.window);
            frame.transition(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, frame.window);
            const VkCommandBuffer cmd = frame.record(frame.window);
            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.srcOffsets[1] = {own->width, own->height, 1};
            blit.dstOffsets[0] = {0, image.height, 0};
            blit.dstOffsets[1] = {image.width, 0, 1};
            const bool sameSize = own->width == image.width && own->height == image.height;
            vkCmdBlitImage(
                cmd, own->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image.image,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, sameSize ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        }
    }
    if (image.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        /* Nothing was drawn: black, not what the image happens to hold. */
        RenderTarget empty;
        if (surfaceTarget(target, &empty)) {
            PassClear black;
            black.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
            black.color.float32[3] = 1.0f;
            frame.beginPass(empty, &black);
        }
    }
    /* The frame's last pass: depth and stencil are not stored. */
    frame.endPass(frame.window, true);

    /* A test asked for what is shown: copy the image out before it goes. A
       swapchain that cannot be read yet is one after the next acquire. */
    const uint32_t shownWidth = (uint32_t)image.width, shownHeight = (uint32_t)image.height;
    const bool swapsRedBlue = image.format == VK_FORMAT_B8G8R8A8_UNORM || image.format == VK_FORMAT_B8G8R8A8_SRGB;
    const bool fourBytes =
        swapsRedBlue || image.format == VK_FORMAT_R8G8B8A8_UNORM || image.format == VK_FORMAT_R8G8B8A8_SRGB;
    ArenaSlot capture;
    bool capturing = false;
    if (target.captureNext && target.swapchainReadable) {
        target.captureNext = false;
        capturing = fourBytes && frame.arena().allocate((VkDeviceSize)shownWidth * shownHeight * 4, 4, &capture);
    }
    if (capturing) {
        frame.transition(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, frame.window);
        const VkCommandBuffer cmd = frame.record(frame.window);
        VkBufferImageCopy region{};
        region.bufferOffset = capture.offset;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {shownWidth, shownHeight, 1};
        vkCmdCopyImageToBuffer(cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, capture.buffer, 1, &region);
        VkBufferMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer = capture.buffer;
        barrier.offset = capture.offset;
        barrier.size = (VkDeviceSize)shownWidth * shownHeight * 4;
        vkCmdPipelineBarrier(
            cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &barrier, 0, nullptr);
    }
    frame.transition(image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, frame.window);

    SubmitSync sync;
    sync.signal = target.renderSemaphores[imageIndex];
    if (capturing) {
        /* Waits; the arena is only rewound, so the copy is still there. */
        frame.finish(&sync);
    } else {
        frame.submit(&sync);
    }

    if (capturing) {
        target.capturedWidth = (int)shownWidth;
        target.capturedHeight = (int)shownHeight;
        target.captured.assign(capture.pointer, capture.pointer + (size_t)shownWidth * shownHeight * 4);
        if (swapsRedBlue) {
            for (size_t i = 0; i + 3 < target.captured.size(); i += 4) {
                std::swap(target.captured[i], target.captured[i + 2]);
            }
        }
    }

    VkPresentInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    info.waitSemaphoreCount = 1;
    info.pWaitSemaphores = &target.renderSemaphores[imageIndex];
    info.swapchainCount = 1;
    info.pSwapchains = &target.swapchain;
    info.pImageIndices = &imageIndex;
    const VkResult result = vkQueuePresentKHR(device.queue, &info);
    target.acquired = false;
    frame.advance();
    /* A swapchain that can be copied into for this one frame only: the next
       one is the display's alone again. */
    if (target.swapchainTakesCopy && !target.ownFrames) target.swapchainStale = true;
    if (result == VK_ERROR_OUT_OF_DATE_KHR || (result == VK_SUBOPTIMAL_KHR && !target.turnedBySystem)) {
        target.swapchainStale = true;
    } else if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
        std::fprintf(stderr, "kivy_vkgl: vkQueuePresentKHR failed (%d)\n", (int)result);
        return false;
    }
    return true;
}

}  // namespace vkgl
