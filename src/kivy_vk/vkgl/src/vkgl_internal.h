/*
 * vkgl_internal.h - everything the vkgl sources share.
 *
 * The pieces:
 *
 *   Device       instance, device, queue, memory           vkgl_device.cpp
 *   Image        a VkImage with its memory, view, layout   vkgl_device.cpp
 *   Frame        the two command buffers being recorded,
 *                render passes, barriers, the arena        vkgl_frame.cpp
 *   Context      GL state and objects                      vkgl_context.cpp
 *     textures, framebuffers, clear, read back             vkgl_images.cpp
 *     shaders, programs, uniforms                          vkgl_programs.cpp
 *     pipelines and the draw                               vkgl_draw.cpp
 *   GLSL*        GLSL ES 1.00 to Vulkan GLSL 450           vkgl_glsl.cpp
 *   Surface      framebuffer 0 and the swapchain           vkgl_surface.cpp
 *   the direct part: SPIR-V programs, targets          vkgl_direct.cpp
 *                    (see vkgl_direct.h)                vkgl_spirv.cpp
 *   the gl* entry points and the C api                     vkgl_api.cpp
 *
 * Rules that hold everywhere:
 *
 *   - A submit does not wait for the GPU. What it reads belongs to one of
 *     two frame slots, rewound when the slot is taken again; retired
 *     objects are destroyed once every submit that can refer to them is
 *     finished. Only Frame::finish() waits (vkgl_frame.cpp).
 *   - What is drawn into a window's framebuffer 0 is recorded apart from
 *     everything else, and submitted after it: its render pass is not
 *     closed for an upload or for a draw into another target.
 *   - A window's framebuffer 0 is the swapchain image the frame is shown
 *     from: nothing is copied to get it on screen. Its pass is begun when it
 *     ends (Frame::endPass), so that the last one of a frame keeps nothing
 *     of depth and stencil.
 *   - No y flip where GL's rows are stored: GL's window row 0 and the
 *     image's row 0 are the same row, and front faces are inverted to make
 *     up for it. What is stored the other way up (RenderTarget::topDown: a
 *     swapchain image, a target of the direct part) GL's draws are turned
 *     over for.
 *   - Every color image of ours is RGBA8; a swapchain image is what the
 *     window takes.
 *   - Cache keys are serial numbers, never addresses.
 */

#ifndef VKGL_INTERNAL_H
#define VKGL_INTERNAL_H

/* The only platform-specific part of the library; Vulkan itself comes
   through it. */
#include "vkgl_platform.h"

/* Kivy's own GL types and constants (kivy/include). */
#include "common_subset.h"

#include "kivy_vkgl.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

/* GL constants Kivy's subset header leaves out. */
#ifndef GL_BGRA
#define GL_BGRA 0x80E1
#endif
#ifndef GL_BGR
#define GL_BGR 0x80E0
#endif
#ifndef GL_RED
#define GL_RED 0x1903
#endif
#ifndef GL_RG
#define GL_RG 0x8227
#endif
#ifndef GL_RGB8
#define GL_RGB8 0x8051
#endif
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_RGB565
#define GL_RGB565 0x8D62
#endif
#ifndef GL_DEPTH24_STENCIL8_OES
#define GL_DEPTH24_STENCIL8_OES 0x88F0
#endif
#ifndef GL_DEPTH_STENCIL_ATTACHMENT
#define GL_DEPTH_STENCIL_ATTACHMENT 0x821A
#endif
#ifndef GL_UNPACK_ROW_LENGTH
#define GL_UNPACK_ROW_LENGTH 0x0CF2
#endif
#ifndef GL_FRAMEBUFFER_INCOMPLETE_DIMENSIONS
#define GL_FRAMEBUFFER_INCOMPLETE_DIMENSIONS 0x8CD9
#endif
#ifndef GL_IMPLEMENTATION_COLOR_READ_TYPE
#define GL_IMPLEMENTATION_COLOR_READ_TYPE 0x8B9A
#endif
#ifndef GL_IMPLEMENTATION_COLOR_READ_FORMAT
#define GL_IMPLEMENTATION_COLOR_READ_FORMAT 0x8B9B
#endif
#ifndef GL_SHADER_COMPILER
#define GL_SHADER_COMPILER 0x8DFA
#endif
#ifndef GL_NUM_SHADER_BINARY_FORMATS
#define GL_NUM_SHADER_BINARY_FORMATS 0x8DF9
#endif
#ifndef GL_MAX_VERTEX_UNIFORM_VECTORS
#define GL_MAX_VERTEX_UNIFORM_VECTORS 0x8DFB
#endif
#ifndef GL_MAX_VARYING_VECTORS
#define GL_MAX_VARYING_VECTORS 0x8DFC
#endif
#ifndef GL_MAX_FRAGMENT_UNIFORM_VECTORS
#define GL_MAX_FRAGMENT_UNIFORM_VECTORS 0x8DFD
#endif

/* The direct part's objects (kivy_vkgl_direct.h, vkgl_direct.cpp). */
struct vkgl_program;
struct vkgl_target;

namespace vkgl {

constexpr int kMaxVertexAttributes = 16;
constexpr int kMaxTextureUnits = 16;
constexpr int kMaxTextureSize = 8192;

constexpr VkFormat kColorFormat = VK_FORMAT_R8G8B8A8_UNORM;
constexpr VkImageUsageFlags kColorUsage =
    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

/* A number no other object has: what caches are keyed by. */
uint64_t makeSerial();

/* Remembers why something failed, for vkgl_last_error(). */
void setLastError(const std::string &message);
const std::string &lastError();

/* MARK: - Device */

struct Device {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamilyIndex = 0;
    VkCommandPool commandPool = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memoryProperties{};
    VkPhysicalDeviceProperties properties{};
    /* D24S8, else D32S8, else D16S8: whichever the GPU renders to. */
    VkFormat depthStencilFormat = VK_FORMAT_UNDEFINED;
    /* The queue runs compute shaders too. */
    bool hasCompute = false;
    /* Window support: the surface extensions and VK_KHR_swapchain. */
    bool hasSurfaceExtensions = false;
    bool hasSwapchain = false;
    /* VK_GOOGLE_display_timing: how long a refresh of a window's display
       takes can be asked. */
    bool hasDisplayTiming = false;
    uint32_t apiVersion = VK_API_VERSION_1_2;
    std::vector<std::string> instanceExtensions;
    std::vector<std::string> deviceExtensions;
    /* The same names as C strings, for vkgl_vulkan_handles. */
    std::vector<const char *> instanceExtensionPointers;
    std::vector<const char *> deviceExtensionPointers;

    /* `driver`: see platform::loadDriver. */
    bool create(const std::string &driver, std::string &error);
    void destroy();

    /* VK_NULL_HANDLE when nothing fits. */
    VkDeviceMemory allocate(const VkMemoryRequirements &requirements, VkMemoryPropertyFlags properties) const;
};

/* MARK: - Objects */

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    int width = 0;
    int height = 0;
    int levels = 1;
    VkImageAspectFlags aspect = 0;
    VkImageUsageFlags usage = 0;
    uint64_t serial = 0;
    /* The layout the commands recorded so far leave it in. */
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    /* The round (Frame::round) in which the window's part of the frame
       uses it: draws into it or samples it. */
    uint64_t usedByWindow = 0;
    /* An image of a swapchain: the window's own, only the view is ours. */
    bool swapchain = false;
    /* Something outside drawing into this image (a Skia surface); released
       before the image is. */
    void *external = nullptr;
    void (*releaseExternal)(void *) = nullptr;

    bool isDepthStencil() const { return (aspect & VK_IMAGE_ASPECT_COLOR_BIT) == 0; }

    /* nullptr when the image or its memory can't be had. */
    static Image *create(
        const Device &device, int width, int height, VkFormat format, int levels,
        VkImageUsageFlags usage, VkImageAspectFlags aspect);
    /* For an image of a swapchain. nullptr when its view can't be had. */
    static Image *wrap(
        const Device &device, VkImage image, int width, int height, VkFormat format, VkImageUsageFlags usage);
    /* Destroys the Vulkan objects and deletes this. */
    void destroy(const Device &device);
};

struct Buffer {
    std::vector<uint8_t> data;
    GLenum usage = GL_STATIC_DRAW;
    /* New on every write: what an upload is cached by. */
    uint64_t version = makeSerial();
};

struct Texture {
    Image *image = nullptr;
    GLenum minFilter = GL_NEAREST_MIPMAP_LINEAR;
    GLenum magFilter = GL_LINEAR;
    GLenum wrapS = GL_REPEAT;
    GLenum wrapT = GL_REPEAT;
    GLenum internalFormat = GL_RGBA;
};

struct Renderbuffer {
    Image *image = nullptr;
    GLenum internalFormat = GL_RGBA4;
};

struct Attachment {
    enum Kind { None, TextureKind, RenderbufferKind };
    Kind kind = None;
    GLuint name = 0;
};

struct Framebuffer {
    Attachment color;
    Attachment depth;
    Attachment stencil;
    VkFramebuffer vkFramebuffer = VK_NULL_HANDLE;
    /* Serials of the images vkFramebuffer was made for (color, depth). */
    uint64_t builtFor[2] = {0, 0};
};

struct VertexAttribute {
    bool enabled = false;
    GLint size = 4;
    GLenum type = GL_FLOAT;
    bool normalized = false;
    GLsizei stride = 0;
    size_t offset = 0;
    GLuint buffer = 0;
    float current[4] = {0, 0, 0, 1};
};

struct StencilFace {
    GLenum function = GL_ALWAYS;
    GLint reference = 0;
    GLuint valueMask = 0xFFFFFFFFu;
    GLuint writeMask = 0xFFFFFFFFu;
    GLenum fail = GL_KEEP;
    GLenum depthFail = GL_KEEP;
    GLenum pass = GL_KEEP;
};

/* MARK: - GLSL */

enum class GLSLType {
    Float, Vec2, Vec3, Vec4,
    Int, IVec2, IVec3, IVec4,
    Bool, BVec2, BVec3, BVec4,
    Mat2, Mat3, Mat4,
    Sampler2D, SamplerCube,
};

struct GLSLTypeInfo {
    const char *name;
    /* Scalars, or rows for a matrix. */
    int components;
    /* Columns of a matrix; 1 for everything else. */
    int columns;
    bool isInteger;
    bool isBool;
    bool isSampler;
    /* What glGetActiveUniform / glGetActiveAttrib report. */
    GLenum glType;
};

const GLSLTypeInfo &glslInfo(GLSLType type);
bool glslParseType(const std::string &name, GLSLType *out);

/* One declared name: `vec4 color`, `vec2 offsets[9]`. */
struct GLSLVariable {
    std::string name;
    GLSLType type = GLSLType::Float;
    /* -1 when not an array. */
    int arraySize = -1;

    int count() const { return arraySize < 0 ? 1 : arraySize; }
    /* Interface locations it takes. */
    int locations() const { return glslInfo(type).columns * count(); }
    std::string declaration() const;
};

enum class GLSLStage { Vertex, Fragment };
enum class GLSLStorage { Attribute, Varying, Uniform };

struct GLSLDeclaration {
    GLSLStorage storage;
    std::vector<GLSLVariable> variables;
    /* The whole statement, `;` included, as byte offsets in the text. */
    size_t begin;
    size_t end;
};

/* What one shader declares, and where, in its comment-free source. */
struct GLSLShaderSource {
    std::string text;
    std::vector<GLSLDeclaration> declarations;

    /* false with `error` set for a declaration of a type not handled. */
    bool parse(const std::string &source, std::string &error);
    std::vector<GLSLVariable> variables(GLSLStorage storage) const;
};

/* What both stages of a program have to agree on. */
struct GLSLInterface {
    std::map<std::string, int> attributeLocations;
    std::map<std::string, int> varyingLocations;
    /* The plain uniforms, in block order; empty for no block. */
    std::vector<GLSLVariable> blockUniforms;
    /* Sampler name to binding (1...). */
    std::map<std::string, int> samplerBindings;

    /* For one stage on its own (glCompileShader). */
    static GLSLInterface single(const GLSLShaderSource &shader);
    /* For a program: attributes already placed, vertex stage first. */
    static GLSLInterface program(
        const std::vector<const GLSLShaderSource *> &stages, const std::map<std::string, int> &attributes);
};

/* The fragment stage reads gl_FragCoord or takes dFdy: what depends on
   which way the rows of the picture run. */
bool glslReadsRows(const GLSLShaderSource &fragment);

/* Vulkan GLSL 450 for `shader` as `stage`. */
std::string glslTranslate(const GLSLInterface &interface, const GLSLShaderSource &shader, GLSLStage stage);

/* Where each plain uniform sits in the std140 block. */
struct GLSLBlockLayout {
    struct Member {
        GLSLVariable variable;
        int offset;
        /* Between array elements; the value's size for a non-array. */
        int stride;
    };
    std::vector<Member> members;
    int size = 0;

    explicit GLSLBlockLayout(const std::vector<GLSLVariable> &uniforms);
};

/* MARK: - Programs */

struct Shader {
    GLSLStage stage = GLSLStage::Vertex;
    std::string source;
    bool compiled = false;
    std::string infoLog;
    bool hasParsed = false;
    GLSLShaderSource parsed;
    bool deletePending = false;
};

struct Program {
    uint64_t serial = makeSerial();
    std::vector<GLuint> shaders;
    std::map<std::string, int> boundAttributes;
    bool linked = false;
    std::string infoLog;
    bool deletePending = false;

    struct Attribute {
        GLSLVariable variable;
        int location;
    };
    struct Uniform {
        GLSLVariable variable;
        /* Of element 0; element i is location + i. */
        int location;
        /* In the block; -1 for a sampler. */
        int offset;
        int stride;
        /* Descriptor binding of a sampler; -1 for a block member. */
        int binding;
    };
    std::vector<Attribute> attributes;
    std::vector<Uniform> uniforms;
    /* Location to (index in uniforms, array element). */
    std::vector<std::pair<int, int>> locations;
    int blockSize = 0;
    std::vector<uint8_t> blockData;
    /* Sampler binding to the texture unit of each element. */
    std::map<int, std::vector<int>> samplerUnits;

    VkShaderModule vertexModule = VK_NULL_HANDLE;
    VkShaderModule fragmentModule = VK_NULL_HANDLE;
    /* The vertex stage with clip space turned over, and the text it is
       compiled from when first needed (Context::turnedVertexModule). */
    VkShaderModule vertexModuleTurned = VK_NULL_HANDLE;
    std::string vertexSource;
    /* The fragment stage reads where a row is (glslReadsRows): each draw
       tells it which way the rows of its target run. */
    bool readsRows = false;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    /* Its pipelines, by the state they were made for (vkgl_draw.cpp). */
    std::unordered_map<std::string, VkPipeline> pipelines;
};

/* MARK: - Frame */

/* What the passes on a framebuffer 0 did so far: how many were opened, and
   how many planes (colour, depth, stencil) they loaded and stored. */
struct PassCount {
    uint64_t passes = 0;
    uint64_t loaded = 0;
    uint64_t stored = 0;
};

/* What a render pass draws into. */
struct RenderTarget {
    Image *color = nullptr;
    Image *depthStencil = nullptr;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    /* Framebuffer 0 of a window. */
    bool window = false;
    /* Where the passes opened on it are counted, if they are. */
    PassCount *counts = nullptr;
    /* Its first row is the top of the picture (a swapchain image, a target
       of the direct part), where everything else GL draws into has the
       bottom. */
    bool topDown = false;
    /* Where its bottom left corner is in the pixels GL's viewport and
       scissor box are given in. */
    int originX = 0;
    int originY = 0;
};

/* Where the arena put something. */
struct ArenaSlot {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    uint8_t *pointer = nullptr;
};

/* Host-visible memory for everything streamed in a frame: vertex and index
   data, uniform blocks, texture uploads, read backs. Rewound when its frame
   slot is taken again. */
struct StreamArena {
    static constexpr VkDeviceSize kChunkSize = 4 * 1024 * 1024;

    struct Chunk {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        uint8_t *mapped = nullptr;
        VkDeviceSize size = 0;
    };

    const Device *device = nullptr;
    std::vector<Chunk> chunks;
    size_t current = 0;
    VkDeviceSize used = 0;

    /* false when out of memory. */
    bool allocate(VkDeviceSize size, VkDeviceSize alignment, ArenaSlot *out);
    bool upload(const void *bytes, size_t size, VkDeviceSize alignment, ArenaSlot *out);
    void reset();
    void destroy();
};

/* What the submit that finishes a swapchain image signals, for its present
   to wait for. */
struct SubmitSync {
    VkSemaphore signal = VK_NULL_HANDLE;
};

/* One submit: its command buffer, and the fence that says the GPU is done
   with it. */
struct Submission {
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    /* Its place among all submits. */
    uint64_t serial = 0;
    /* Submitted, and not seen finished. */
    bool pending = false;
};

/* What a frame leaves in flight: its submits, and what they read. */
struct FrameSlot {
    std::vector<Submission> submissions;
    /* How many of them the frame has taken. */
    size_t used = 0;
    /* The command buffers that passes on a window are recorded in
       (Recording::passCommands), and how many the frame has taken. */
    std::vector<VkCommandBuffer> passBuffers;
    size_t passBuffersUsed = 0;
    StreamArena arena;
    std::vector<VkDescriptorPool> pools;
    size_t currentPool = 0;
    /* Buffer version to where it sits in the arena this frame. */
    std::unordered_map<uint64_t, ArenaSlot> uploadedBuffers;
    /* Nothing of the frame it held before is left in it. */
    bool rewound = true;
};

/* What a render pass starts from in place of what its images hold. */
struct PassClear {
    /* VK_IMAGE_ASPECT_COLOR_BIT, _DEPTH_BIT, _STENCIL_BIT. */
    VkImageAspectFlags aspects = 0;
    VkClearColorValue color = {};
    VkClearDepthStencilValue depthStencil = {1.0f, 0};
};

/* What a render pass does with what its images hold, by aspect. */
struct PassOps {
    /* Starts from the clear values. */
    VkImageAspectFlags cleared = 0;
    /* Holds nothing: there is nothing to load. */
    VkImageAspectFlags fresh = 0;
    /* Depth and stencil are not kept when the pass ends. */
    bool dropDepthStencil = false;

    int key() const { return (int)cleared | ((int)fresh << 8) | (dropDepthStencil ? 1 << 16 : 0); }
};

/* One of the two command buffers a frame records into. */
struct Recording {
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    bool recording = false;
    /* Which of the slot's submissions it is, while it records. */
    size_t submission = 0;
    /* The framebuffer of the render pass that is open in it, if one is. */
    VkFramebuffer passFramebuffer = VK_NULL_HANDLE;
    /* A pass on a window: its draws are recorded in a command buffer of
       their own, and the pass is begun around them when it ends, which is
       when it is known what has to be kept of it (Frame::endPass). What it
       draws into, what it starts from, and what held nothing when it was
       opened. */
    VkCommandBuffer passCommands = VK_NULL_HANDLE;
    RenderTarget passTarget;
    PassClear passClear;
    VkImageAspectFlags passFresh = 0;
};

struct Frame {
    /* Frames in flight: a frame is recorded while the GPU still works on
       the one before. */
    static constexpr size_t kSlots = 2;
    /* A frame that has submitted this often waits for the GPU (finish). */
    static constexpr size_t kSubmitsAFrame = 32;

    const Device *device = nullptr;
    FrameSlot slots[kSlots];
    /* The slot of the frame being recorded. */
    size_t current = 0;
    /* What is recorded, in two parts that go onto the queue one after the
       other. `window` holds the draws into a window's framebuffer 0;
       `ahead` holds everything else: uploads, copies, the passes on other
       targets. */
    Recording ahead;
    Recording window;
    /* Counts the submits of the window's part. What that part has used
       since the last one (Image::usedByWindow) is as it found it: nothing
       recorded ahead changes it. */
    uint64_t round = 1;
    /* What the next submit of the window's part waits for: the acquire of
       each swapchain image that part draws into for the first time. */
    std::vector<VkSemaphore> windowWaits;
    std::vector<VkPipelineStageFlags> waitStages;
    /* How many submits there were. */
    uint64_t submitted = 0;
    /* What to destroy, each once the submit it names and every one before
       it are finished. kWithWindow: the submit of the window's part, which
       is still being recorded. */
    static constexpr uint64_t kWithWindow = UINT64_MAX;
    std::vector<std::pair<uint64_t, std::function<void()>>> retired;
    /* Render passes by (color format, depth/stencil format, PassOps::key). */
    std::map<std::tuple<int, int, int>, VkRenderPass> renderPasses;
    /* Fences to wait for or reset in one call. */
    std::vector<VkFence> fences;

    bool create(const Device &device, std::string &error);
    void destroy();

    /* The slot of this frame, rewound. Its first use in a frame waits for
       the frame before last, whose slot it was: that is the only wait a
       frame has. */
    FrameSlot &slot();
    StreamArena &arena() { return slot().arena; }
    std::unordered_map<uint64_t, ArenaSlot> &uploadedBuffers() { return slot().uploadedBuffers; }

    /* The part's command buffer, begun if it wasn't. */
    VkCommandBuffer begin(Recording &part);
    /* begin(), with no render pass open in the part: for a barrier, a copy,
       a dispatch. */
    VkCommandBuffer record(Recording &part);
    /* Ends the passes and submits both parts. Doesn't wait: what was
       streamed and bound stays until the slot is taken again. Does nothing
       when nothing was recorded. */
    void submit(const SubmitSync *sync = nullptr);
    /* For someone else who is about to draw into `image` on the same
       queue: submits what is recorded ahead. The window's part goes with
       it only when it uses the image; else its pass stays open. */
    void submitAhead(const Image &image);
    /* submit(), then waits for everything in flight. After it both slots
       are rewound and everything retired is destroyed. */
    void finish(const SubmitSync *sync = nullptr);
    /* The frame is over: the next one takes the other slot. */
    void advance();
    /* Runs `release` once the GPU is done with everything that can refer to
       what it destroys: what is being recorded and every submit so far. Now,
       when that is nothing. */
    void retire(std::function<void()> release);

    /* false when there is no memory for another command buffer. */
    bool addSubmission(FrameSlot &slot);
    /* `sync` is for the last part that goes. */
    void submitRecorded(const SubmitSync *sync, bool withWindow = true);
    /* A command buffer for the draws of a pass on a window, the slot's
       next; VK_NULL_HANDLE when there is no memory for another. */
    VkCommandBuffer passBuffer();
    /* Waits for the slot's submits. */
    void wait(FrameSlot &slot);
    /* Only after wait(). */
    void rewind(FrameSlot &slot);
    /* Runs what was retired for submits the GPU is done with. Never waits. */
    void release();

    /* The command buffer to record the target's draws in, with the
       target's pass open. With `clear`, a pass that this call begins starts
       from those values and loads nothing: `cleared` says whether it did. */
    VkCommandBuffer beginPass(const RenderTarget &target, const PassClear *clear = nullptr, bool *cleared = nullptr);
    /* `last`: nothing draws into the pass's target again before it is
       presented, so depth and stencil are not kept. */
    void endPass(Recording &part, bool last = false);
    /* Ends the pass that is open on `framebuffer`, if one is. */
    void endPassOn(VkFramebuffer framebuffer);
    /* VK_NULL_HANDLE on failure. All of one pair of formats are compatible:
       a pipeline or a framebuffer made for one works with the others. */
    VkRenderPass renderPass(VkFormat color, VkFormat depthStencil, const PassOps &ops = PassOps());
    /* A barrier to `layout` for the whole image, if it isn't there,
       recorded in `part` outside its render pass. Ahead of the window's
       part only what that part has not used: else both are submitted
       first, so get the command buffer after this, never before. */
    void transition(Image &image, VkImageLayout layout, Recording &part);
    VkDescriptorSet allocateSet(VkDescriptorSetLayout layout);
};

/* MARK: - Context */

}  // namespace vkgl

/* Framebuffer 0: one per window. The C api's opaque type. */
struct vkgl_surface {
    /* Framebuffer 0 where there is no swapchain image to draw into (no
       window, a window without area): an image of the surface's own, made
       when it is first drawn into. */
    vkgl::Image *color = nullptr;
    VkFramebuffer vkFramebuffer = VK_NULL_HANDLE;
    /* For whichever is drawn into, at its size. */
    vkgl::Image *depthStencil = nullptr;
    /* The size the app gave it. */
    int width = 0;
    int height = 0;
    /* GL's viewport and scissor box while this isn't the current surface. */
    GLint viewport[4] = {0, 0, 0, 0};
    GLint scissorBox[4] = {0, 0, 0, 0};

    /* With a window. */
    void *nativeHandle = nullptr; /* the window's, see platform::createSurface */
    VkSurfaceKHR vkSurface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    std::vector<vkgl::Image *> swapchainImages;
    /* One for each image, with the depth/stencil image: made when the
       image is first drawn into. */
    std::vector<VkFramebuffer> swapchainFramebuffers;
    /* The swapchain image that is framebuffer 0 until present: acquired by
       the frame's first call that needs framebuffer 0. */
    bool acquired = false;
    uint32_t imageIndex = 0;
    /* The frame got none (no area, an error): until present its framebuffer
       0 is the surface's own image, and nothing of it is shown. */
    bool withoutImage = false;
    /* One for each frame slot: the acquire of a frame is waited for by the
       first submit that draws into the image, which is finished when the
       slot is taken again. */
    VkSemaphore acquireSemaphores[vkgl::Frame::kSlots] = {};
    /* One for each swapchain image: signalled by the submit that fills the
       image, waited for by its present, which is over when the image is
       acquired again. */
    std::vector<VkSemaphore> renderSemaphores;
    bool vsync = true;
    /* Without vsync on a display that keeps its images (see
       vkgl_surface.cpp): with a window too, framebuffer 0 is `color`, and
       present hands the display a copy of it when the display can take
       one. Set when the swapchain is made. */
    bool ownFrames = false;
    /* For that: how long a refresh of the display takes, when that was
       asked, and when a frame was last handed over. Nanoseconds; 0 for
       not yet. */
    uint64_t refreshNanoseconds = 0;
    uint64_t refreshAsked = 0;
    uint64_t handedOver = 0;
    /* The last frame is in `color` and the display was not handed it: it is
       still what the screen is to get (Context::showUnshown). */
    bool unshown = false;
    /* The image acquired next gets `color` copied into it: a swapchain that
       is made for it is one that can be copied into, whatever it is for
       otherwise. And whether the one there is can be. */
    bool copiesOwn = false;
    bool swapchainTakesCopy = false;
    /* Make a new swapchain before the next image is acquired. */
    bool swapchainStale = false;
    /* The display is turned, and the system turns what it is handed (see
       makeSwapchain). */
    bool turnedBySystem = false;

    /* For tests, see vkgl_surface_passes_opened and vkgl_surface_planes. */
    vkgl::PassCount counts;

    /* The swapchain's images are to be ones that can be copied from
       (vkgl_surface_set_readable), and whether those of this one are. */
    bool readable = false;
    bool swapchainReadable = false;

    /* For tests, see vkgl_surface_capture_next_present. */
    bool captureNext = false;
    std::vector<uint8_t> captured;  /* RGBA, the display's first row first */
    int capturedWidth = 0;
    int capturedHeight = 0;
};

namespace vkgl {

using Surface = ::vkgl_surface;

struct Context {
    Device device;
    Frame frame;

    /* MARK: Objects. One counter for every kind of name. */
    GLuint nextName = 1;
    std::unordered_map<GLuint, std::unique_ptr<Buffer>> buffers;
    std::unordered_map<GLuint, std::unique_ptr<Texture>> textures;
    std::unordered_map<GLuint, std::unique_ptr<Renderbuffer>> renderbuffers;
    std::unordered_map<GLuint, std::unique_ptr<Framebuffer>> framebuffers;
    std::unordered_map<GLuint, std::unique_ptr<Shader>> shaders;
    std::unordered_map<GLuint, std::unique_ptr<Program>> programs;

    /* MARK: Bindings */
    GLuint arrayBuffer = 0;
    GLuint elementArrayBuffer = 0;
    int activeTexture = 0;
    GLuint textureUnits[kMaxTextureUnits] = {};
    GLuint boundFramebuffer = 0;
    GLuint boundRenderbuffer = 0;
    GLuint currentProgram = 0;
    VertexAttribute vertexAttributes[kMaxVertexAttributes];

    /* MARK: Fixed-function state */
    GLint viewport[4] = {0, 0, 0, 0};
    GLint scissorBox[4] = {0, 0, 0, 0};
    bool scissorTest = false;
    bool blend = false;
    GLenum blendSourceRGB = GL_ONE, blendSourceAlpha = GL_ONE;
    GLenum blendDestinationRGB = GL_ZERO, blendDestinationAlpha = GL_ZERO;
    GLenum blendEquationRGB = GL_FUNC_ADD, blendEquationAlpha = GL_FUNC_ADD;
    float blendColor[4] = {0, 0, 0, 0};
    bool colorMask[4] = {true, true, true, true};
    float clearColor[4] = {0, 0, 0, 0};
    GLint clearStencil = 0;
    bool depthTest = false;
    bool depthMask = true;
    GLenum depthFunc = GL_LESS;
    bool stencilTest = false;
    StencilFace stencilFront;
    StencilFace stencilBack;
    bool cullFace = false;
    GLenum cullFaceMode = GL_BACK;
    GLenum frontFace = GL_CCW;
    bool dither = true;
    bool polygonOffsetFill = false;
    float lineWidth = 1;
    int unpackAlignment = 4;
    int unpackRowLength = 0;
    int packAlignment = 4;
    GLenum error = GL_NO_ERROR;

    /* MARK: Framebuffer 0 */
    Surface *surface = nullptr;
    std::vector<Surface *> surfaces;

    /* MARK: Caches */
    std::map<std::string, VkSampler> samplers;
    Image *blankImage = nullptr;
    /* Translated GLSL (with a stage prefix) to SPIR-V. */
    std::unordered_map<std::string, std::vector<uint32_t>> spirvCache;
    void *shaderCompiler = nullptr;
    std::string shaderError;

    /* MARK: The direct part (vkgl_direct.cpp) */
    std::vector<::vkgl_program *> directPrograms;
    std::vector<::vkgl_target *> directTargets;
    /* The targets drawn into in place of what GL has bound, the innermost
       last. */
    std::vector<::vkgl_target *> targetStack;
    ::vkgl_program *blitProgram = nullptr;
    /* The SPIR-V of the vertex stage a fragment stage alone is given. */
    std::vector<uint32_t> fullscreenVertex;

    bool create(const std::string &driver, std::string &error);
    void destroy();

    void setError(GLenum code) {
        if (error == GL_NO_ERROR) error = code;
    }

    /* vkgl_context.cpp */
    void generate(GLsizei count, GLuint *out, int kind);
    void deleteBuffers(GLsizei n, const GLuint *names);
    void deleteTextures(GLsizei n, const GLuint *names);
    void deleteRenderbuffers(GLsizei n, const GLuint *names);
    void deleteFramebuffers(GLsizei n, const GLuint *names);
    void bindBuffer(GLenum target, GLuint name);
    void bindTexture(GLenum target, GLuint name);
    void bindFramebuffer(GLenum target, GLuint name);
    void bindRenderbuffer(GLenum target, GLuint name);
    Buffer *bufferFor(GLenum target);
    Texture *boundTexture();
    void bufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage);
    void bufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data);
    void vertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *pointer);
    void setCapability(GLenum cap, bool on);
    GLboolean isEnabled(GLenum cap);
    void pixelStore(GLenum pname, GLint value);
    void setStencilFunc(GLenum face, GLenum function, GLint reference, GLuint mask);
    void setStencilOp(GLenum face, GLenum fail, GLenum depthFail, GLenum pass);
    void setStencilMask(GLenum face, GLuint mask);
    /* How many values were written to `out` (at most 4); 0 for an unknown name. */
    int getIntegers(GLenum pname, GLint *out);
    int getFloats(GLenum pname, GLfloat *out);
    const GLubyte *getString(GLenum name);
    void retireImage(Image *image);

    /* vkgl_images.cpp */
    void texImage2D(GLenum target, GLint level, GLint internalFormat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const void *pixels);
    void texSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, const void *pixels);
    void texParameter(GLenum target, GLenum pname, GLint value);
    bool getTexParameter(GLenum target, GLenum pname, GLint *out);
    void generateMipmap(GLenum target);
    void generateMipmapOf(Texture &texture);
    /* vkgl_texture_draw_begin / _end. */
    Image *beginExternalDraw(GLuint name, int width, int height);
    void endExternalDraw(GLuint name, VkImageLayout layout, bool mipmaps);
    bool upload(const uint8_t *rgba, Image &image, int level, int x, int y, int width, int height);
    bool unpackRGBA(const void *pixels, int width, int height, GLenum format, GLenum type, std::vector<uint8_t> &out);
    VkSampler samplerFor(const Texture &texture, int levels);
    Image *blankTexture();
    Image *makeDepthStencilImage(int width, int height);
    void renderbufferStorage(GLenum target, GLenum internalFormat, GLsizei width, GLsizei height);
    bool getRenderbufferParameter(GLenum pname, GLint *out);
    void framebufferTexture2D(GLenum target, GLenum attachment, GLenum textureTarget, GLuint texture, GLint level);
    void framebufferRenderbuffer(GLenum target, GLenum attachment, GLenum renderbufferTarget, GLuint renderbuffer);
    bool getFramebufferAttachmentParameter(GLenum attachment, GLenum pname, GLint *out);
    Image *imageOf(const Attachment &attachment);
    GLenum checkFramebufferStatus(GLenum target);
    /* false when the bound framebuffer is incomplete. */
    bool currentTarget(RenderTarget *out);
    VkFramebuffer makeVkFramebuffer(VkRenderPass pass, Image &color, Image *depthStencil);
    void clear(GLbitfield mask);
    /* false when nothing is left of the scissor box in the target. */
    bool clipRect(const RenderTarget &target, VkRect2D *out);
    void readPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void *pixels);

    /* vkgl_programs.cpp */
    GLuint createShader(GLenum type);
    void shaderSource(GLuint name, GLsizei count, const GLchar *const *strings, const GLint *lengths);
    void compileShader(GLuint name);
    bool compileSPIRV(const std::string &glsl, GLSLStage stage, std::vector<uint32_t> &out);
    VkShaderModule turnedVertexModule(Program &program);
    void deleteShader(GLuint name);
    bool getShader(GLuint name, GLenum pname, GLint *out);
    GLuint createProgram();
    void attachShader(GLuint program, GLuint shader);
    void detachShader(GLuint program, GLuint shader);
    void bindAttribLocation(GLuint program, GLuint index, const char *name);
    void linkProgram(GLuint name);
    bool makeLayouts(Program &program);
    void destroyPipelineObjects(Program &program);
    void useProgram(GLuint name);
    void deleteProgram(GLuint name);
    void removeProgram(GLuint name);
    bool shaderIsAttached(GLuint shader);
    bool getProgram(GLuint name, GLenum pname, GLint *out);
    std::string activeName(const GLSLVariable &variable);
    GLint getAttribLocation(GLuint program, const char *name);
    GLint getUniformLocation(GLuint program, const char *name);
    /* `count` values of `components` scalars each, as floats or as ints
       (the other pointer is null). */
    void setUniform(GLint location, GLsizei count, int components, const GLfloat *floats, const GLint *ints);
    void setUniformMatrix(GLint location, GLsizei count, int size, bool transpose, const GLfloat *values);
    /* How many floats were written to `out` (at most 16); 0 on error. */
    int getUniform(GLuint program, GLint location, GLfloat *out);

    /* vkgl_draw.cpp */
    void drawArrays(GLenum mode, GLint first, GLsizei count);
    void drawElements(GLenum mode, GLsizei count, GLenum type, const void *offsetPointer);
    void draw(GLenum mode, const std::vector<uint32_t> *indices, int vertexCount, int firstVertex);
    VkPipeline pipelineFor(Program &program, const RenderTarget &target, VkPrimitiveTopology topology, const std::vector<uint32_t> &inputs);

    /* vkgl_surface.cpp */
    Surface *createSurface(void *nativeHandle, int width, int height);
    bool resizeSurface(Surface &surface, int width, int height);
    bool setSurfaceWindow(Surface &surface, void *nativeHandle);
    bool attachWindow(Surface &surface, void *nativeHandle);
    void detachWindow(Surface &surface);
    void makeCurrent(Surface *surface);
    /* `again`: the frame that present left unshown, for showUnshown. */
    bool present(Surface &surface, bool again = false);
    /* The surface's last frame, if present left it unshown and the display
       can take it now. Whether it was handed over. */
    bool showUnshown(Surface &surface);
    void destroySurface(Surface *surface);
    /* Framebuffer 0 of the surface for this frame, ready to render into:
       the swapchain image, acquired if it wasn't, or the surface's own
       (no image to be had, or `ownFrames`). */
    bool surfaceTarget(Surface &surface, RenderTarget *out);
    bool acquireImage(Surface &surface);
    /* For a surface with `ownFrames`: whether the display can be handed a
       frame now without being waited for. Counts it as handed over. */
    bool displayTakesFrame(Surface &surface);
    bool setSurfaceReadable(Surface &surface, bool readable);
    void retireSurfaceFramebuffers(Surface &surface);
    void retireSurfaceImages(Surface &surface);
    bool makeSwapchain(Surface &surface);
    void destroySwapchain(Surface &surface);
};

/* The one context; nullptr before vkgl_init. */
extern Context *g_context;

/* GL's compare functions and stencil operations as Vulkan's
   (vkgl_draw.cpp). */
VkCompareOp vulkanCompareOp(GLenum value);
VkStencilOp vulkanStencilOp(GLenum value);

/* The target of the direct part that stands in for what GL has bound;
   false when none does (vkgl_direct.cpp). */
bool directTarget(Context &context, RenderTarget *out);
/* Destroys every program and target of the direct part. */
void directDestroyAll(Context &context);

}  // namespace vkgl

#endif /* VKGL_INTERNAL_H */
