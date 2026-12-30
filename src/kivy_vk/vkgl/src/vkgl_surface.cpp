/*
 * vkgl_surface.cpp - framebuffer 0, and getting it on screen.
 *
 * A surface owns framebuffer 0: an offscreen color image and a depth/stencil
 * image, drawn into like any Fbo. With a window it also owns a swapchain, and
 * present copies the color image into the next swapchain image.
 *
 * That copy is the one place a y flip happens. The color image holds GL's
 * rows, bottom row first; the screen wants the top row first. So the blit's
 * destination runs from the bottom up.
 *
 * Present, with a window:
 *
 *   acquire (signals the frame slot's acquire semaphore)
 *   blit framebuffer 0 into the image, leave it PRESENT_SRC: recorded
 *     after the window's pass, in the same part of the frame
 *   submit, waiting on that semaphore, signalling the image's render
 *     semaphore; as every submit, this does not wait for the GPU
 *   vkQueuePresentKHR, waiting on the render semaphore
 *   the frame is over: the next one takes the other slot (Frame::advance)
 *
 * The swapchain is made again when the size changes, when vsync changes, and
 * when acquire or present say it is out of date. While the window has no
 * area (minimized) there is none, and frames are submitted but not shown.
 *
 * The window can go and another one come while framebuffer 0 stays (Android
 * takes an app's window away whenever the app is not in front): see
 * setSurfaceWindow.
 */

#include "vkgl_internal.h"

#include <algorithm>
#include <cstdio>

namespace vkgl {

/* MARK: - Framebuffer 0's images */

bool Context::makeSurfaceImages(Surface &target, int width, int height) {
    width = std::max(1, std::min(width, kMaxTextureSize));
    height = std::max(1, std::min(height, kMaxTextureSize));
    Image *color = Image::create(device, width, height, kColorFormat, 1, kColorUsage, VK_IMAGE_ASPECT_COLOR_BIT);
    Image *depthStencil = makeDepthStencilImage(width, height);
    if (!color || !depthStencil) {
        if (color) color->destroy(device);
        if (depthStencil) depthStencil->destroy(device);
        setLastError("could not allocate framebuffer 0");
        return false;
    }
    target.color = color;
    target.depthStencil = depthStencil;
    target.vkFramebuffer = VK_NULL_HANDLE;
    target.width = width;
    target.height = height;
    return true;
}

void Context::retireSurfaceImages(Surface &target) {
    if (target.vkFramebuffer != VK_NULL_HANDLE) {
        const VkFramebuffer old = target.vkFramebuffer;
        const VkDevice owner = device.device;
        frame.endPassOn(old);
        frame.retire([owner, old] { vkDestroyFramebuffer(owner, old, nullptr); });
    }
    retireImage(target.color);
    retireImage(target.depthStencil);
    target.vkFramebuffer = VK_NULL_HANDLE;
    target.color = nullptr;
    target.depthStencil = nullptr;
}

/* MARK: - Surfaces */

Surface *Context::createSurface(void *nativeHandle, int width, int height) {
    platform::Scope scope;
    std::unique_ptr<Surface> created(new Surface());
    if (!makeSurfaceImages(*created, width, height)) return nullptr;
    created->viewport[2] = created->scissorBox[2] = created->width;
    created->viewport[3] = created->scissorBox[3] = created->height;

    if (nativeHandle && !attachWindow(*created, nativeHandle)) {
        retireSurfaceImages(*created);
        return nullptr;
    }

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
    /* May fail for now (a window with no area yet): present tries again. */
    target.swapchainStale = !makeSwapchain(target);
    return true;
}

/* The other way: framebuffer 0 is left, shown nowhere. */
void Context::detachWindow(Surface &target) {
    destroySwapchain(target);
    for (VkSemaphore &semaphore : target.acquireSemaphores) {
        if (semaphore != VK_NULL_HANDLE) vkDestroySemaphore(device.device, semaphore, nullptr);
        semaphore = VK_NULL_HANDLE;
    }
    if (target.vkSurface != VK_NULL_HANDLE) vkDestroySurfaceKHR(device.instance, target.vkSurface, nullptr);
    target.vkSurface = VK_NULL_HANDLE;
    target.nativeHandle = nullptr;
    target.swapchainStale = false;
}

/* Another window for the surface, or none (nullptr). Always from nothing,
   also for the handle it has: a window that went and came back can be at
   the address it was at. */
bool Context::setSurfaceWindow(Surface &target, void *nativeHandle) {
    platform::Scope scope;
    /* A swapchain image is only written in present, which submits what it
       records: nothing recorded now is for the one that goes, and the GPU is
       waited for before the swapchain is destroyed (destroySwapchain). */
    detachWindow(target);
    return !nativeHandle || attachWindow(target, nativeHandle);
}

bool Context::resizeSurface(Surface &target, int width, int height) {
    platform::Scope scope;
    width = std::max(1, std::min(width, kMaxTextureSize));
    height = std::max(1, std::min(height, kMaxTextureSize));
    if (target.vkSurface != VK_NULL_HANDLE) target.swapchainStale = true;
    if (width == target.width && height == target.height && target.color) return true;
    Surface replacement;
    if (!makeSurfaceImages(replacement, width, height)) return false;
    retireSurfaceImages(target);
    target.color = replacement.color;
    target.depthStencil = replacement.depthStencil;
    target.width = replacement.width;
    target.height = replacement.height;
    return true;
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
    vkDeviceWaitIdle(device.device);
    for (VkSemaphore semaphore : target.renderSemaphores) vkDestroySemaphore(device.device, semaphore, nullptr);
    target.renderSemaphores.clear();
    vkDestroySwapchainKHR(device.device, target.swapchain, nullptr);
    target.swapchain = VK_NULL_HANDLE;
    target.swapchainImages.clear();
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
    VkExtent2D extent = capabilities.currentExtent;
    if (extent.width == UINT32_MAX) {
        extent.width = std::min(
            std::max((uint32_t)target.width, capabilities.minImageExtent.width), capabilities.maxImageExtent.width);
        extent.height = std::min(
            std::max((uint32_t)target.height, capabilities.minImageExtent.height), capabilities.maxImageExtent.height);
    }
    if (extent.width == 0 || extent.height == 0) {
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

    /* The blit needs TRANSFER_DST besides the usual COLOR_ATTACHMENT. */
    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if ((capabilities.supportedUsageFlags & usage) != usage) {
        setLastError("the window surface cannot be copied to");
        destroySwapchain(target);
        return false;
    }
    /* TRANSFER_SRC, where there is, lets a test read back what was shown. */
    target.swapchainReadable = (capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    if (target.swapchainReadable) usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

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
    /* Framebuffer 0 is upright. Where the display is turned against the way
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
    target.swapchainFormat = chosen.format;
    target.swapchainExtent = extent;
    count = 0;
    vkGetSwapchainImagesKHR(device.device, swapchain, &count, nullptr);
    target.swapchainImages.resize(count);
    vkGetSwapchainImagesKHR(device.device, swapchain, &count, target.swapchainImages.data());
    target.swapchainImages.resize(count);
    VkSemaphoreCreateInfo semaphoreInfo{};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (uint32_t index = 0; index < count; index++) {
        VkSemaphore semaphore = VK_NULL_HANDLE;
        if (vkCreateSemaphore(device.device, &semaphoreInfo, nullptr, &semaphore) != VK_SUCCESS) {
            setLastError("could not create the semaphores of the swapchain");
            destroySwapchain(target);
            return false;
        }
        target.renderSemaphores.push_back(semaphore);
    }
    return true;
}

/* MARK: - Present */

static void swapchainBarrier(
    VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags sourceAccess,
    VkAccessFlags destinationAccess, VkPipelineStageFlags sourceStage, VkPipelineStageFlags destinationStage) {
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = sourceAccess;
    barrier.dstAccessMask = destinationAccess;
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, sourceStage, destinationStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

bool Context::present(Surface &target) {
    platform::Scope scope;
    frame.endPass(frame.window);
    if (target.vkSurface == VK_NULL_HANDLE) {
        /* Nothing to show it on: the frame is just finished. */
        frame.finish();
        return true;
    }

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
    if (!acquired || !target.color) {
        frame.finish();
        return false;
    }

    const VkImage image = target.swapchainImages[imageIndex];
    Image &color = *target.color;
    frame.transition(color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, frame.window);
    VkCommandBuffer cmd = frame.record(frame.window);
    /* Every pixel is written: what the image held doesn't matter. The source
       stage is the one the submit waits for the acquire in. */
    swapchainBarrier(
        cmd, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {color.width, color.height, 1};
    /* Bottom up: GL's first row is the screen's last. */
    blit.dstOffsets[0] = {0, (int32_t)target.swapchainExtent.height, 0};
    blit.dstOffsets[1] = {(int32_t)target.swapchainExtent.width, 0, 1};
    const bool sameSize = (uint32_t)color.width == target.swapchainExtent.width &&
                          (uint32_t)color.height == target.swapchainExtent.height;
    vkCmdBlitImage(
        cmd, color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
        sameSize ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);

    /* A test asked for what is shown: copy the image out before it goes. */
    const uint32_t shownWidth = target.swapchainExtent.width, shownHeight = target.swapchainExtent.height;
    const bool swapsRedBlue =
        target.swapchainFormat == VK_FORMAT_B8G8R8A8_UNORM || target.swapchainFormat == VK_FORMAT_B8G8R8A8_SRGB;
    const bool fourBytes =
        swapsRedBlue || target.swapchainFormat == VK_FORMAT_R8G8B8A8_UNORM ||
        target.swapchainFormat == VK_FORMAT_R8G8B8A8_SRGB;
    ArenaSlot capture;
    bool capturing = false;
    if (target.captureNext) {
        target.captureNext = false;
        capturing = target.swapchainReadable && fourBytes &&
                    frame.arena().allocate((VkDeviceSize)shownWidth * shownHeight * 4, 4, &capture);
    }
    if (capturing) {
        swapchainBarrier(
            cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy region{};
        region.bufferOffset = capture.offset;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {shownWidth, shownHeight, 1};
        vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, capture.buffer, 1, &region);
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
        swapchainBarrier(
            cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_ACCESS_TRANSFER_READ_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    } else {
        swapchainBarrier(
            cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }

    SubmitSync sync;
    sync.wait = acquireSemaphore;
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
    frame.advance();
    if (result == VK_ERROR_OUT_OF_DATE_KHR || (result == VK_SUBOPTIMAL_KHR && !target.turnedBySystem)) {
        target.swapchainStale = true;
    } else if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
        std::fprintf(stderr, "kivy_vkgl: vkQueuePresentKHR failed (%d)\n", (int)result);
        return false;
    }
    return true;
}

}  // namespace vkgl
