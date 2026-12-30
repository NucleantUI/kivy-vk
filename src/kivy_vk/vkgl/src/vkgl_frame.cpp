/*
 * vkgl_frame.cpp - recording.
 *
 * GL calls are recorded into command buffers, begun by the first call that
 * needs one. They are submitted by present, by glFinish and glReadPixels,
 * and before someone else draws on the same queue.
 *
 * There are two at a time. What is drawn into a window's framebuffer 0 is
 * recorded in one (`window`), everything else in the other (`ahead`):
 * uploads, copies, the passes on other targets, the barriers for what the
 * window's draws sample. A submit puts `ahead` on the queue first. So the
 * window's render pass stays open while a texture is uploaded or another
 * target is drawn in between its draws, and a frame has one pass on the
 * window, however many other things it draws. A GPU that works in tiles
 * loads and stores the whole of the pass's images each time one is opened.
 *
 * That one pass loads and stores as little as there is to: the draws of a
 * pass on a window go into a command buffer of their own, and the pass is
 * begun around them only when it ends (endPass). By then it is known what
 * it started from (a clear, an image that held nothing) and whether it is
 * the frame's last, whose depth and stencil nobody reads again. A frame that
 * clears and draws stores its colour and nothing else.
 *
 * What the window's part has used is as that part found it: when something
 * is to be recorded ahead that changes an image the window's draws sample,
 * or that reads what they drew, both parts are submitted first, and the
 * window's pass is opened again after it.
 *
 * A submit does not wait for the GPU. What its command buffer reads (the
 * arena that vertex data, uniforms and uploads were streamed into, the
 * descriptor sets) belongs to the frame's slot and stays as it is until the
 * slot is taken again. There are two slots, taken in turn, and present ends a
 * frame: so a frame is recorded while the GPU still works on the one before,
 * and the only wait in a frame is for the one before that, at the slot's
 * first use. What is deleted meanwhile is destroyed once every submit that
 * can refer to it is finished.
 *
 * finish() is the submit that does wait, for everything in flight: for what
 * is read back, and before anything goes that the GPU may still use.
 *
 * Render passes are opened lazily, by the first draw or clear into a
 * framebuffer, and closed when something else needs their command buffer
 * (another framebuffer, an upload, a read back). One that is closed before
 * its frame ends stores everything, so closing and reopening it loses
 * nothing; a pass that a clear of the whole target opens starts cleared and
 * loads nothing. Layouts are tracked per image and changed with explicit
 * barriers between passes; an image in no layout (UNDEFINED) holds nothing.
 */

#include "vkgl_internal.h"

#include <algorithm>
#include <cstdio>

namespace vkgl {

/* MARK: - Arena */

bool StreamArena::allocate(VkDeviceSize size, VkDeviceSize alignment, ArenaSlot *out) {
    if (size == 0) size = 1;
    if (alignment == 0) alignment = 16;
    for (;;) {
        if (current < chunks.size()) {
            Chunk &chunk = chunks[current];
            VkDeviceSize offset = (used + alignment - 1) / alignment * alignment;
            if (offset + size <= chunk.size) {
                out->buffer = chunk.buffer;
                out->offset = offset;
                out->pointer = chunk.mapped + offset;
                used = offset + size;
                return true;
            }
            current++;
            used = 0;
            continue;
        }

        Chunk chunk;
        chunk.size = std::max(kChunkSize, size);
        VkBufferCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        info.size = chunk.size;
        info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                     VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(device->device, &info, nullptr, &chunk.buffer) != VK_SUCCESS) return false;
        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(device->device, chunk.buffer, &requirements);
        chunk.memory = device->allocate(
            requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        void *mapped = nullptr;
        if (chunk.memory == VK_NULL_HANDLE ||
            vkBindBufferMemory(device->device, chunk.buffer, chunk.memory, 0) != VK_SUCCESS ||
            vkMapMemory(device->device, chunk.memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) {
            vkDestroyBuffer(device->device, chunk.buffer, nullptr);
            if (chunk.memory != VK_NULL_HANDLE) vkFreeMemory(device->device, chunk.memory, nullptr);
            return false;
        }
        chunk.mapped = (uint8_t *)mapped;
        chunks.push_back(chunk);
        current = chunks.size() - 1;
        used = 0;
    }
}

bool StreamArena::upload(const void *bytes, size_t size, VkDeviceSize alignment, ArenaSlot *out) {
    if (!allocate(size, alignment, out)) return false;
    if (size > 0) std::memcpy(out->pointer, bytes, size);
    return true;
}

void StreamArena::reset() {
    current = 0;
    used = 0;
}

void StreamArena::destroy() {
    for (Chunk &chunk : chunks) {
        vkUnmapMemory(device->device, chunk.memory);
        vkDestroyBuffer(device->device, chunk.buffer, nullptr);
        vkFreeMemory(device->device, chunk.memory, nullptr);
    }
    chunks.clear();
    reset();
}

/* MARK: - Frame */

bool Frame::addSubmission(FrameSlot &slot) {
    Submission added;
    VkCommandBufferAllocateInfo allocation{};
    allocation.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocation.commandPool = device->commandPool;
    allocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocation.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(device->device, &allocation, &added.commandBuffer) != VK_SUCCESS) return false;
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(device->device, &fenceInfo, nullptr, &added.fence) != VK_SUCCESS) {
        vkFreeCommandBuffers(device->device, device->commandPool, 1, &added.commandBuffer);
        return false;
    }
    slot.submissions.push_back(added);
    return true;
}

bool Frame::create(const Device &owner, std::string &error) {
    device = &owner;
    for (FrameSlot &slot : slots) {
        slot.arena.device = &owner;
        if (!addSubmission(slot)) {
            error = "could not allocate a command buffer and its fence";
            return false;
        }
    }
    return true;
}

void Frame::destroy() {
    if (!device || device->device == VK_NULL_HANDLE) return;
    finish();
    for (auto &entry : renderPasses) vkDestroyRenderPass(device->device, entry.second, nullptr);
    renderPasses.clear();
    for (FrameSlot &slot : slots) {
        for (VkDescriptorPool pool : slot.pools) vkDestroyDescriptorPool(device->device, pool, nullptr);
        slot.pools.clear();
        slot.arena.destroy();
        for (Submission &submission : slot.submissions) vkDestroyFence(device->device, submission.fence, nullptr);
        /* The command buffers go with the device's pool. */
        slot.submissions.clear();
    }
    ahead = Recording();
    window = Recording();
}

void Frame::wait(FrameSlot &slot) {
    fences.clear();
    for (Submission &submission : slot.submissions) {
        if (submission.pending) fences.push_back(submission.fence);
        submission.pending = false;
    }
    if (!fences.empty()) {
        vkWaitForFences(device->device, (uint32_t)fences.size(), fences.data(), VK_TRUE, UINT64_MAX);
    }
}

void Frame::rewind(FrameSlot &slot) {
    /* One that went in the same submit as another was never signalled:
       resetting it does nothing. */
    fences.clear();
    for (size_t index = 0; index < slot.used; index++) fences.push_back(slot.submissions[index].fence);
    if (!fences.empty()) vkResetFences(device->device, (uint32_t)fences.size(), fences.data());
    slot.used = 0;
    slot.passBuffersUsed = 0;
    slot.arena.reset();
    for (size_t index = 0; index <= slot.currentPool && index < slot.pools.size(); index++) {
        vkResetDescriptorPool(device->device, slot.pools[index], 0);
    }
    slot.currentPool = 0;
    slot.uploadedBuffers.clear();
    slot.rewound = true;
}

FrameSlot &Frame::slot() {
    FrameSlot &taken = slots[current];
    if (!taken.rewound) {
        /* The frame before last: done long ago, unless the GPU cannot keep
           up with the frames it is given. */
        wait(taken);
        rewind(taken);
        release();
    }
    return taken;
}

VkCommandBuffer Frame::begin(Recording &part) {
    if (!part.recording) {
        FrameSlot &taken = slot();
        if (taken.used == taken.submissions.size() && !addSubmission(taken)) {
            /* No more to be had: the ones the frame has are used again, once
               the GPU is done with them, the other part's as well. What
               they read stays. */
            submitRecorded(nullptr);
            wait(taken);
            fences.clear();
            for (Submission &submission : taken.submissions) fences.push_back(submission.fence);
            vkResetFences(device->device, (uint32_t)fences.size(), fences.data());
            taken.used = 0;
            taken.passBuffersUsed = 0;
        }
        part.submission = taken.used++;
        part.commandBuffer = taken.submissions[part.submission].commandBuffer;
        vkResetCommandBuffer(part.commandBuffer, 0);
        VkCommandBufferBeginInfo info{};
        info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(part.commandBuffer, &info);
        part.recording = true;
    }
    return part.commandBuffer;
}

VkCommandBuffer Frame::record(Recording &part) {
    endPass(part);
    return begin(part);
}

void Frame::submitRecorded(const SubmitSync *sync, bool withWindow) {
    if (!ahead.recording && !(withWindow && window.recording)) return;
    platform::Scope scope;

    /* One submit for both, `ahead` first: its fence is the one of the part
       that goes last. */
    FrameSlot &taken = slots[current];
    Recording *const parts[2] = {&ahead, withWindow ? &window : nullptr};
    VkCommandBuffer commandBuffers[2];
    uint32_t count = 0;
    Submission *last = nullptr;
    bool windowGoes = false;
    for (Recording *part : parts) {
        if (!part || !part->recording) continue;
        endPass(*part);
        vkEndCommandBuffer(part->commandBuffer);
        part->recording = false;
        commandBuffers[count++] = part->commandBuffer;
        last = &taken.submissions[part->submission];
        if (part == &window) windowGoes = true;
    }

    Submission &submission = *last;
    VkSubmitInfo info{};
    info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    info.commandBufferCount = count;
    info.pCommandBuffers = commandBuffers;
    if (windowGoes && !windowWaits.empty()) {
        /* The swapchain images the window's part draws into for the first
           time are the display's until their acquire says so. The stage is
           the one their first barrier names (transition). */
        waitStages.assign(windowWaits.size(), VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        info.waitSemaphoreCount = (uint32_t)windowWaits.size();
        info.pWaitSemaphores = windowWaits.data();
        info.pWaitDstStageMask = waitStages.data();
    }
    if (sync && sync->signal != VK_NULL_HANDLE) {
        info.signalSemaphoreCount = 1;
        info.pSignalSemaphores = &sync->signal;
    }
    const VkResult result = vkQueueSubmit(device->queue, 1, &info, submission.fence);
    if (result == VK_SUCCESS) {
        submission.serial = ++submitted;
        submission.pending = true;
    } else {
        std::fprintf(stderr, "kivy_vkgl: vkQueueSubmit failed (%d)\n", (int)result);
    }
    if (windowGoes) {
        windowWaits.clear();
        /* What was retired while it was recorded goes once it is done. */
        for (auto &entry : retired) {
            if (entry.first == kWithWindow) entry.first = submitted;
        }
        round++;
    }
}

void Frame::submit(const SubmitSync *sync) {
    submitRecorded(sync);
    if (slots[current].used >= kSubmitsAFrame) {
        /* A frame without an end (nothing is presented, nothing read back)
           must not keep everything it ever streamed. */
        finish();
    } else {
        release();
    }
}

void Frame::submitAhead(const Image &image) {
    /* What the window's draws sampled of it is what they are to show. */
    const bool withWindow = image.usedByWindow == round;
    submitRecorded(nullptr, withWindow);
    if (slots[current].used >= kSubmitsAFrame) {
        finish();
    } else {
        release();
    }
}

void Frame::finish(const SubmitSync *sync) {
    submitRecorded(sync);
    fences.clear();
    for (FrameSlot &slot : slots) {
        for (Submission &submission : slot.submissions) {
            if (submission.pending) fences.push_back(submission.fence);
            submission.pending = false;
        }
    }
    if (!fences.empty()) {
        vkWaitForFences(device->device, (uint32_t)fences.size(), fences.data(), VK_TRUE, UINT64_MAX);
    }
    /* Nothing is in flight now. */
    for (FrameSlot &slot : slots) rewind(slot);
    release();
}

void Frame::advance() {
    current = (current + 1) % kSlots;
    slots[current].rewound = false;
}

void Frame::release() {
    if (retired.empty()) return;
    /* Every submit before the oldest one still out is finished. */
    uint64_t finished = submitted;
    for (FrameSlot &slot : slots) {
        for (Submission &submission : slot.submissions) {
            if (!submission.pending) continue;
            if (vkGetFenceStatus(device->device, submission.fence) == VK_SUCCESS) {
                submission.pending = false;
            } else {
                finished = std::min(finished, submission.serial - 1);
            }
        }
    }
    /* A release may retire more: the list is in order before any runs. */
    std::vector<std::function<void()>> due;
    size_t kept = 0;
    for (size_t index = 0; index < retired.size(); index++) {
        if (retired[index].first <= finished) {
            due.push_back(std::move(retired[index].second));
        } else {
            if (kept != index) retired[kept] = std::move(retired[index]);
            kept++;
        }
    }
    retired.resize(kept);
    for (auto &run : due) run();
}

void Frame::retire(std::function<void()> run) {
    /* What is being recorded may refer to it as well: the window's part,
       whenever that is submitted, or else the other, which is the next
       submit. */
    const uint64_t last = window.recording ? kWithWindow : submitted + (ahead.recording ? 1 : 0);
    retired.emplace_back(last, std::move(run));
    release();
}

/* What a pass that is begun with `ops` loads and stores of its target. */
static void countPlanes(const RenderTarget &target, const PassOps &ops) {
    if (!target.counts) return;
    VkImageAspectFlags all = VK_IMAGE_ASPECT_COLOR_BIT;
    if (target.depthStencil) all |= VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    const VkImageAspectFlags loaded = all & ~(ops.cleared | ops.fresh);
    const VkImageAspectFlags stored = ops.dropDepthStencil ? all & VK_IMAGE_ASPECT_COLOR_BIT : all;
    for (VkImageAspectFlags aspect = 1; aspect <= VK_IMAGE_ASPECT_STENCIL_BIT; aspect <<= 1) {
        if (loaded & aspect) target.counts->loaded++;
        if (stored & aspect) target.counts->stored++;
    }
}

VkCommandBuffer Frame::passBuffer() {
    FrameSlot &taken = slot();
    if (taken.passBuffersUsed == taken.passBuffers.size()) {
        VkCommandBufferAllocateInfo allocation{};
        allocation.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocation.commandPool = device->commandPool;
        allocation.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
        allocation.commandBufferCount = 1;
        VkCommandBuffer added = VK_NULL_HANDLE;
        if (vkAllocateCommandBuffers(device->device, &allocation, &added) != VK_SUCCESS) return VK_NULL_HANDLE;
        taken.passBuffers.push_back(added);
    }
    return taken.passBuffers[taken.passBuffersUsed++];
}

VkCommandBuffer Frame::beginPass(const RenderTarget &target, const PassClear *clear, bool *cleared) {
    Recording &part = target.window ? window : ahead;
    if (cleared) *cleared = false;
    if (part.passFramebuffer == target.framebuffer && part.passFramebuffer != VK_NULL_HANDLE) {
        return part.passCommands != VK_NULL_HANDLE ? part.passCommands : part.commandBuffer;
    }
    const VkFormat depthStencilFormat = target.depthStencil ? target.depthStencil->format : VK_FORMAT_UNDEFINED;
    PassOps ops;
    ops.cleared = clear ? clear->aspects : 0;
    if (target.window) {
        /* What is in no layout holds nothing: a swapchain image just
           acquired, depth and stencil after the frame before. */
        if (target.color->layout == VK_IMAGE_LAYOUT_UNDEFINED) ops.fresh |= VK_IMAGE_ASPECT_COLOR_BIT;
        if (target.depthStencil && target.depthStencil->layout == VK_IMAGE_LAYOUT_UNDEFINED) {
            ops.fresh |= VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        }
    }
    if (!target.depthStencil) ops.cleared &= VK_IMAGE_ASPECT_COLOR_BIT;
    ops.fresh &= ~ops.cleared;
    transition(*target.color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, part);
    if (target.depthStencil) {
        transition(*target.depthStencil, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, part);
    }
    const VkCommandBuffer cmd = record(part);

    /* A window's: its draws go into a command buffer of their own, and the
       pass is begun around them when it ends (endPass). Both passes it can
       end as are made now, so that one that cannot be had is known here. */
    PassOps last = ops;
    last.dropDepthStencil = target.depthStencil != nullptr;
    const bool apart =
        target.window && renderPass(target.color->format, depthStencilFormat, ops) != VK_NULL_HANDLE &&
        renderPass(target.color->format, depthStencilFormat, last) != VK_NULL_HANDLE;
    const VkCommandBuffer commands = apart ? passBuffer() : VK_NULL_HANDLE;
    if (commands != VK_NULL_HANDLE) {
        VkCommandBufferInheritanceInfo inheritance{};
        inheritance.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
        inheritance.renderPass = target.renderPass;
        inheritance.framebuffer = target.framebuffer;
        VkCommandBufferBeginInfo begun{};
        begun.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begun.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
        begun.pInheritanceInfo = &inheritance;
        vkResetCommandBuffer(commands, 0);
        vkBeginCommandBuffer(commands, &begun);
        part.passCommands = commands;
        part.passTarget = target;
        part.passClear = clear ? *clear : PassClear();
        part.passClear.aspects = ops.cleared;
        part.passFresh = ops.fresh;
        part.passFramebuffer = target.framebuffer;
        if (cleared) *cleared = ops.cleared != 0;
        if (target.counts) target.counts->passes++;
        return commands;
    }

    VkRenderPassBeginInfo info{};
    info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    info.renderPass = target.renderPass;
    info.framebuffer = target.framebuffer;
    info.renderArea.extent = {(uint32_t)target.color->width, (uint32_t)target.color->height};
    VkClearValue values[2]{};
    const VkRenderPass starting =
        ops.cleared != 0 || ops.fresh != 0 ? renderPass(target.color->format, depthStencilFormat, ops)
                                           : VK_NULL_HANDLE;
    if (starting != VK_NULL_HANDLE) {
        info.renderPass = starting;
        if (ops.cleared != 0) {
            values[0].color = clear->color;
            values[1].depthStencil = clear->depthStencil;
            info.clearValueCount = target.depthStencil ? 2 : 1;
            info.pClearValues = values;
            if (cleared) *cleared = true;
        }
    }
    vkCmdBeginRenderPass(cmd, &info, VK_SUBPASS_CONTENTS_INLINE);
    part.passFramebuffer = target.framebuffer;
    if (target.counts) target.counts->passes++;
    countPlanes(target, starting != VK_NULL_HANDLE ? ops : PassOps());
    return cmd;
}

void Frame::endPass(Recording &part, bool last) {
    if (part.passFramebuffer == VK_NULL_HANDLE) return;
    part.passFramebuffer = VK_NULL_HANDLE;
    if (part.passCommands == VK_NULL_HANDLE) {
        vkCmdEndRenderPass(part.commandBuffer);
        return;
    }
    /* The window's: begun now, around what was drawn. */
    const VkCommandBuffer commands = part.passCommands;
    part.passCommands = VK_NULL_HANDLE;
    vkEndCommandBuffer(commands);
    const RenderTarget &target = part.passTarget;
    PassOps ops;
    ops.cleared = part.passClear.aspects;
    ops.fresh = part.passFresh;
    ops.dropDepthStencil = last && target.depthStencil != nullptr;
    VkRenderPassBeginInfo info{};
    info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    info.renderPass = renderPass(
        target.color->format, target.depthStencil ? target.depthStencil->format : VK_FORMAT_UNDEFINED, ops);
    info.framebuffer = target.framebuffer;
    info.renderArea.extent = {(uint32_t)target.color->width, (uint32_t)target.color->height};
    VkClearValue values[2]{};
    if (ops.cleared != 0) {
        values[0].color = part.passClear.color;
        values[1].depthStencil = part.passClear.depthStencil;
        info.clearValueCount = target.depthStencil ? 2 : 1;
        info.pClearValues = values;
    }
    vkCmdBeginRenderPass(part.commandBuffer, &info, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
    vkCmdExecuteCommands(part.commandBuffer, 1, &commands);
    vkCmdEndRenderPass(part.commandBuffer);
    countPlanes(target, ops);
    /* What is not kept is as good as never written. */
    if (ops.dropDepthStencil) target.depthStencil->layout = VK_IMAGE_LAYOUT_UNDEFINED;
}

void Frame::endPassOn(VkFramebuffer framebuffer) {
    if (framebuffer == VK_NULL_HANDLE) return;
    if (ahead.passFramebuffer == framebuffer) endPass(ahead);
    if (window.passFramebuffer == framebuffer) endPass(window);
}

VkRenderPass Frame::renderPass(VkFormat color, VkFormat depthStencil, const PassOps &ops) {
    const auto key = std::make_tuple((int)color, (int)depthStencil, ops.key());
    auto found = renderPasses.find(key);
    if (found != renderPasses.end()) return found->second;

    /* Load and store everything, unless told otherwise: a pass can be
       closed and reopened at any draw. What a pass starts cleared is not
       loaded, nor what holds nothing; depth and stencil that nobody reads
       again are not stored. The images are in their attachment layouts on
       both sides; the barriers are ours (transition). */
    const auto load = [&ops](VkImageAspectFlags aspect) {
        if (ops.cleared & aspect) return VK_ATTACHMENT_LOAD_OP_CLEAR;
        return (ops.fresh & aspect) ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
    };
    const VkAttachmentStoreOp storeDepthStencil =
        ops.dropDepthStencil ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
    VkAttachmentDescription attachments[2]{};
    attachments[0].format = color;
    attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[0].loadOp = load(VK_IMAGE_ASPECT_COLOR_BIT);
    attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachments[1].format = depthStencil;
    attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[1].loadOp = load(VK_IMAGE_ASPECT_DEPTH_BIT);
    attachments[1].storeOp = storeDepthStencil;
    attachments[1].stencilLoadOp = load(VK_IMAGE_ASPECT_STENCIL_BIT);
    attachments[1].stencilStoreOp = storeDepthStencil;
    attachments[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    const bool hasDepthStencil = depthStencil != VK_FORMAT_UNDEFINED;
    VkAttachmentReference colorReference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depthReference{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorReference;
    subpass.pDepthStencilAttachment = hasDepthStencil ? &depthReference : nullptr;

    VkRenderPassCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    info.attachmentCount = hasDepthStencil ? 2 : 1;
    info.pAttachments = attachments;
    info.subpassCount = 1;
    info.pSubpasses = &subpass;
    VkRenderPass pass = VK_NULL_HANDLE;
    if (vkCreateRenderPass(device->device, &info, nullptr, &pass) != VK_SUCCESS) return VK_NULL_HANDLE;
    renderPasses[key] = pass;
    return pass;
}

/* What a layout is used for: the accesses and the stages they happen in. */
static void layoutUse(VkImageLayout layout, VkAccessFlags *access, VkPipelineStageFlags *stage) {
    switch (layout) {
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        *access = VK_ACCESS_TRANSFER_WRITE_BIT;
        *stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        break;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        *access = VK_ACCESS_TRANSFER_READ_BIT;
        *stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        break;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        *access = VK_ACCESS_SHADER_READ_BIT;
        *stage = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        break;
    case VK_IMAGE_LAYOUT_GENERAL:
        /* An image a shader of the direct part writes. */
        *access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        *stage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        break;
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        *access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        *stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        break;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        *access = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        *stage = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        break;
    case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
        /* Handed to the display: nothing of ours follows. */
        *access = 0;
        *stage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        break;
    default:
        *access = 0;
        *stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        break;
    }
}

void Frame::transition(Image &image, VkImageLayout layout, Recording &part) {
    /* Reading twice needs nothing in between; anything else that follows a
       write does, even in the same layout. */
    if (image.layout == layout && layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) return;
    if (&part != &window && image.usedByWindow == round) {
        /* The window's part has drawn into it or sampled it, and that comes
           first: what is recorded from here on is ahead of what the
           window's part records next. */
        submitRecorded(nullptr);
    }
    VkCommandBuffer cmd = record(part);
    if (&part == &window) image.usedByWindow = round;
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    VkPipelineStageFlags sourceStage, destinationStage;
    layoutUse(image.layout, &barrier.srcAccessMask, &sourceStage);
    layoutUse(layout, &barrier.dstAccessMask, &destinationStage);
    /* A swapchain image just acquired: not before the acquire is over, which
       the submit waits for in this stage (submitRecorded). */
    if (image.swapchain && image.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        sourceStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    }
    barrier.oldLayout = image.layout;
    barrier.newLayout = layout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image.image;
    barrier.subresourceRange = {image.aspect, 0, (uint32_t)image.levels, 0, 1};
    vkCmdPipelineBarrier(cmd, sourceStage, destinationStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    image.layout = layout;
}

VkDescriptorSet Frame::allocateSet(VkDescriptorSetLayout layout) {
    FrameSlot &taken = slot();
    std::vector<VkDescriptorPool> &pools = taken.pools;
    size_t &currentPool = taken.currentPool;
    for (;;) {
        if (currentPool < pools.size()) {
            VkDescriptorSetAllocateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            info.descriptorPool = pools[currentPool];
            info.descriptorSetCount = 1;
            info.pSetLayouts = &layout;
            VkDescriptorSet set = VK_NULL_HANDLE;
            if (vkAllocateDescriptorSets(device->device, &info, &set) == VK_SUCCESS) return set;
            /* Full: on to the next pool. */
            currentPool++;
            continue;
        }
        /* The last two are the direct part's. */
        VkDescriptorPoolSize sizes[4] = {
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1024},
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4096},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 256},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 256},
        };
        VkDescriptorPoolCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        info.maxSets = 1024;
        info.poolSizeCount = 4;
        info.pPoolSizes = sizes;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        if (vkCreateDescriptorPool(device->device, &info, nullptr, &pool) != VK_SUCCESS) return VK_NULL_HANDLE;
        pools.push_back(pool);
        currentPool = pools.size() - 1;
    }
}

}  // namespace vkgl
