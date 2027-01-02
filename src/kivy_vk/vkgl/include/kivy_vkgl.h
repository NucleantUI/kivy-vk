/*
 * kivy_vkgl.h - OpenGL ES 2 on Vulkan, for Kivy.
 *
 * Kivy draws everything (canvas, instructions, Fbo, Texture, Shader) through
 * one table of GLES2 functions (GLES2_Context, kivy/graphics/cgl.pxd), filled
 * by a cgl backend. This library implements those functions on Vulkan:
 * cgl_vulkan.pyx asks vkgl_get_proc_address() for each of them, the way
 * cgl_angle.pyx asks eglGetProcAddress(). Nothing above the table changes.
 *
 * What stays true, so that Kivy sees plain GLES2:
 *
 *   - Framebuffer 0 belongs to a surface. With a window it is the image
 *     the window shows the frame from, drawn into directly and handed to
 *     the display by present: as after a swap in GL, what it held is gone
 *     then, depth and stencil too. A surface made without a window layer
 *     has an image of its own and is what tests use.
 *   - GL's conventions hold: viewport, scissor, glReadPixels and
 *     gl_FragCoord count from the bottom left, the first row uploaded to a
 *     texture is its row 0, clip space y is up. Where a picture is stored
 *     the other way up (a window's), the draw is turned over for it.
 *   - Shaders arrive as GLSL ES 1.00 source and are translated and compiled
 *     to SPIR-V at glCompileShader / glLinkProgram.
 *
 * One context per process, main thread only, like every GL call Kivy makes.
 */

#ifndef KIVY_VKGL_H
#define KIVY_VKGL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* MARK: - Context */

/* Creates the Vulkan instance, the device and the GL context, on the
   Vulkan driver `driver` names:

     NULL or ""      the platform's own (MoltenVK on macOS and iOS)
     "swiftshader"   SwiftShader: Vulkan on the CPU, where there is no GPU
     anything else   the path of a Vulkan library

   No Vulkan library is linked: the driver is opened here, and it is the
   only one the process uses. Safe to call again: later calls return what
   the first one did, whatever they name. 1 on success; on failure 0, and
   vkgl_last_error() says why. */
int vkgl_init(const char *driver);

/* Destroys everything vkgl_init and the surfaces made. */
void vkgl_shutdown(void);

/* The reason the last vkgl_init or surface call failed. Never NULL. */
const char *vkgl_last_error(void);

/* The name of the device the driver draws with (the GPU's, or
   SwiftShader's); "" before vkgl_init. */
const char *vkgl_device_name(void);

/* The GLES2 function called `name` ("glClear"), or NULL. */
void *vkgl_get_proc_address(const char *name);

/* MARK: - Surfaces */

/* What framebuffer 0 is: one per window. */
typedef struct vkgl_surface vkgl_surface;

/* `native_handle` is what the platform makes a Vulkan surface on (not
   retained beyond what Vulkan does), or NULL for a surface nothing is shown
   from:

     macOS, iOS    the window's CAMetalLayer *
     Android       the window's ANativeWindow *

   Sizes are in pixels. NULL on failure. */
vkgl_surface *vkgl_surface_create(void *native_handle, int width, int height);

/* New size for framebuffer 0 (its content is lost) and, with a window, the
   swapchain: from the next frame on. 1 on success. */
int vkgl_surface_resize(vkgl_surface *surface, int width, int height);

/* Another window to show the surface in, or none (NULL): the surface
   stays, and what was drawn of a frame is lost. For a window the system
   takes away and gives back (Android, whenever the app is not in front),
   also when the one given back has the handle the one before had. 1 on
   success; on failure 0, and the surface is shown nowhere. */
int vkgl_surface_set_window(vkgl_surface *surface, void *native_handle);

/* Makes `surface` framebuffer 0 for the GL calls that follow. */
void vkgl_surface_make_current(vkgl_surface *surface);

/* Ends the frame: submits what was drawn and, with a window, shows
   framebuffer 0. 0 when there is a window and the frame could not be shown
   (always 1 without a window). A frame that is left unshown without vsync
   (vkgl_surface_set_vsync) is 1 as well. */
int vkgl_surface_present(vkgl_surface *surface);

/* Hands the display the last frame, if vkgl_surface_present() left it
   unshown and the display can take it now: the frame is the last one until
   another is drawn. For the window to call at every refresh. 1 when the
   frame was handed over, 0 when there was none or the display cannot take
   it yet. */
int vkgl_surface_show_unshown(vkgl_surface *surface);

/* Wait for the display in present (the default) or not.

   A display that keeps the images it is handed until its next refresh (a
   Mac's: a CAMetalLayer) is waited for whenever it has no image left, in any
   present mode. Without vsync the frames are there drawn into an image of
   the surface's own, and present hands the display a copy as often as the
   display can take one. A frame that comes sooner is drawn and not shown
   (vkgl_surface_show_unshown shows it later, if it stays the last one). */
void vkgl_surface_set_vsync(vkgl_surface *surface, int vsync);

/* Whether glReadPixels can read a window's framebuffer 0. Off by default:
   the window's images are then for the display alone, which is what it can
   do the most with. From the next frame on (the frame that has its image
   keeps it); a glReadPixels of framebuffer 0 that comes before is an
   INVALID_OPERATION. Returns what it was. A surface without a window can
   always be read. */
int vkgl_surface_set_readable(vkgl_surface *surface, int readable);

/* For tests. How many render passes were opened on framebuffer 0 so far. A
   frame has one, whatever is uploaded or drawn into other targets between
   its draws; a GPU that works in tiles loads and stores what a pass keeps
   of framebuffer 0 for each. */
uint64_t vkgl_surface_passes_opened(vkgl_surface *surface);

/* For tests. How many of framebuffer 0's planes (colour, depth, stencil)
   the passes that were ended on it loaded, and how many they stored, so
   far. A frame that clears and draws loads none and stores one: its
   colour. */
void vkgl_surface_planes(vkgl_surface *surface, uint64_t *loaded, uint64_t *stored);

/* For tests. The next vkgl_surface_present() that shows a frame keeps a copy
   of the image it hands to the display: the swapchain image, once the frame
   is in it. It is what the display shows, short of the system's own
   compositing. Makes the surface readable (vkgl_surface_set_readable), so
   ask before the frame is begun. */
void vkgl_surface_capture_next_present(vkgl_surface *surface);

/* The copy the last captured present kept: 8-bit RGBA, rows from the top of
   the display down. 0 when there is none (no window, or the swapchain's
   images cannot be read). `pixels` receives width * height * 4 bytes; NULL
   to ask for the size only. */
int vkgl_surface_captured(vkgl_surface *surface, int *width, int *height, void *pixels);

void vkgl_surface_destroy(vkgl_surface *surface);

/* MARK: - For whoever shares the device (Skia) */

/* The Vulkan objects, as opaque pointers (VkInstance, VkPhysicalDevice,
   VkDevice, VkQueue are all pointers). The extension name arrays live as
   long as the context. */
typedef struct vkgl_handles {
    void *instance;
    void *physical_device;
    void *device;
    void *queue;
    uint32_t queue_family_index;
    uint32_t api_version;
    /* vkGetInstanceProcAddr of the driver in use: whoever shares the
       device asks its functions from it too, and links no Vulkan library. */
    void *get_instance_proc_addr;
    const char *const *instance_extensions;
    uint32_t instance_extension_count;
    const char *const *device_extensions;
    uint32_t device_extension_count;
} vkgl_handles;

/* 1 when `out` was filled. */
int vkgl_vulkan_handles(vkgl_handles *out);

/* The image behind a GL texture: a VkImage (a 64-bit handle), always
   VK_FORMAT_R8G8B8A8_UNORM, with the layout the GL side left it in. */
typedef struct vkgl_texture_info {
    uint64_t image;
    uint32_t format;
    uint32_t layout;
    uint32_t usage;
    int32_t width;
    int32_t height;
    int32_t levels;
} vkgl_texture_info;

/* 1 when texture `name` exists and has an image. */
int vkgl_texture_info_get(uint32_t name, vkgl_texture_info *out);

/* Tells the GL side the layout someone else left the texture's image in. */
void vkgl_texture_set_layout(uint32_t name, uint32_t layout);

/* Submits everything recorded so far, so that work submitted by someone
   else afterwards comes after it on the queue. Does not wait for the GPU. */
void vkgl_flush_pending(void);

/* MARK: - Drawing into a texture from outside (Skia) */

/* Gets texture `name` ready for someone else to draw into its image on the
   same queue, and fills `out` with that image:

     - a texture with no image yet gets one, `width` x `height`;
     - a mipmapped one gets an image of one level, which is what Skia
       wraps (vkgl_texture_draw_end makes the mipmaps again when asked);
     - what was recorded so far is submitted, as vkgl_flush_pending does:
       but for the draws into framebuffer 0, whose render pass stays open
       unless they sampled this texture.

   0 when there is no such texture or no storage for it. */
int vkgl_texture_draw_begin(uint32_t name, int width, int height, vkgl_texture_info *out);

/* The drawing is submitted and left the image in `layout`. With `mipmaps`,
   the image gets its full mipmap chain, made from what was drawn. */
void vkgl_texture_draw_end(uint32_t name, uint32_t layout, int mipmaps);

/* What draws into the texture's image from outside (a Skia surface), kept
   with the image: `release(drawer)` is called before the image is destroyed
   or replaced. NULL when the image has none. */
void *vkgl_texture_drawer(uint32_t name);
void vkgl_texture_set_drawer(uint32_t name, void *drawer, void (*release)(void *));

/* `callback` is called once, before the device and everything on it is
   destroyed: whoever shares the device lets go of it there. */
void vkgl_at_shutdown(void (*callback)(void));

/* MARK: - Drawing with Vulkan itself */

/* The functions of the direct part: a const vkgl_direct_api *, see
   kivy_vkgl_direct.h. */
const void *vkgl_direct_table(void);

#ifdef __cplusplus
}
#endif

#endif /* KIVY_VKGL_H */
