'''
Vulkan context
==============

The Vulkan device Kivy's GL calls run on, and the surfaces they draw into.

The implementation is C++ (``kivy_vk/vkgl``), compiled into this extension.
No Vulkan library is linked: :func:`init` opens a Vulkan driver and
creates the instance and the device on it, once per process. A
:class:`VulkanSurface` is what OpenGL calls framebuffer 0: made on a window's
native handle (its ``CAMetalLayer`` on macOS and iOS) it presents to that
window, made without one it is an offscreen surface (what the tests use).
'''

__all__ = ('init', 'shutdown', 'device_name', 'VulkanSurface')


def init() -> None:
    '''Create the Vulkan instance, device and GL context. Does nothing when
    called again.

    The environment variable ``KIVY_VULKAN_DRIVER`` names the Vulkan driver
    to draw with:

    * not set: the platform's own (MoltenVK on macOS and iOS);
    * ``swiftshader``: SwiftShader, Vulkan on the CPU, for a machine with no
      GPU (``tools/build_vulkan_dependencies.py --only swiftshader`` builds
      it);
    * anything else: the path of a Vulkan library.

    :raises: `RuntimeError` when the driver cannot be opened or has no
        usable device.
    '''


def shutdown() -> None:
    '''Destroy the device and everything made on it. Every
    :class:`VulkanSurface` is dead afterwards, and :func:`init` will not
    create a second device.
    '''


def device_name() -> str:
    '''The name of the device the driver draws with (the GPU's, or
    SwiftShader's), or an empty string before :func:`init`.'''


class VulkanSurface:
    '''Framebuffer 0: what Kivy draws a window's content into. With a
    window it is the image the window shows the frame from: nothing is
    copied to get it on screen, and after :meth:`present` it holds nothing.

    :Parameters:
        `width`, `height`: int
            Size in pixels.
        `native_handle`: int, defaults to 0
            Address of what the platform makes a Vulkan surface on: the
            window's ``CAMetalLayer`` on macOS and iOS, its
            ``ANativeWindow`` on Android. Without one the surface is
            offscreen: :meth:`present` finishes the frame and shows
            nothing.

    The first surface created becomes the current one.
    '''

    def __init__(
        self, width: int, height: int, native_handle: int = ...,
    ) -> None: ...

    @property
    def size(self) -> tuple[int, int]:
        '''Size in pixels, as last set.'''

    @property
    def has_window(self) -> bool:
        '''True when the surface presents to a window.'''

    def make_current(self) -> None:
        '''Make this surface framebuffer 0 for the GL calls that follow.'''

    def resize(self, width: int, height: int) -> None:
        '''Change the size, in pixels. What was drawn is lost.'''

    def set_window(self, native_handle: int = ...) -> None:
        '''Show the surface in another window, or with 0 in none. What was
        drawn of a frame is lost.

        For a window the system takes away and gives back, as Android does
        whenever the app is not in front: also when the one given back is at
        the address the one before was at.
        '''

    def present(self) -> bool:
        '''End the frame: submit what was drawn and, with a window, show it.

        Returns False when there is a window and the frame could not be
        shown (it has no area, for instance).
        '''

    def show_unshown(self) -> bool:
        '''Hand the display the last frame, if :meth:`present` left it
        unshown (see :meth:`set_vsync`) and the display can take it now.

        Such a frame is the last one until another is drawn: the window
        asks at every refresh. Returns True when the frame was handed over.
        '''

    def set_vsync(self, vsync: bool) -> None:
        '''Whether :meth:`present` waits for the display. On by default.

        A Mac's display keeps the images it is handed until its next
        refresh, and is waited for whenever it has none left. Without vsync
        the frames are there drawn into an image of the surface's own, and
        :meth:`present` hands the display a copy as often as the display
        can take one: a frame that comes sooner is drawn and not shown,
        until :meth:`show_unshown` finds the display free for it.
        '''

    def set_readable(self, readable: bool) -> bool:
        '''Whether ``glReadPixels`` can read framebuffer 0 of a window. Off
        by default: the window's images are then for the display alone.

        Holds from the next frame on, so ask before the frame that is to be
        read is drawn. Returns what it was. A surface without a window can
        always be read.
        '''

    def passes_opened(self) -> int:
        '''For tests: how many render passes were opened on the surface so
        far. A frame has one, whatever is uploaded or drawn into other
        targets between its draws.
        '''

    def planes(self) -> tuple[int, int]:
        '''For tests: how many of the surface's planes (colour, depth,
        stencil) the render passes ended on it loaded, and how many they
        stored, so far, as ``(loaded, stored)``. A frame that clears and
        draws loads none and stores one: its colour.
        '''

    def capture_next_present(self) -> None:
        '''For tests: make the next :meth:`present` that shows a frame keep
        a copy of the image it hands to the display. :meth:`captured` gives
        it back. Ask before the frame is drawn: it makes the surface
        readable (:meth:`set_readable`).
        '''

    def captured(self) -> tuple[int, int, bytes] | None:
        '''What the last captured :meth:`present` handed to the display, as
        ``(width, height, pixels)``: `pixels` is 8-bit RGBA, the rows from
        the top of the display down. ``None`` when there is none: no
        window, nothing presented since :meth:`capture_next_present`, or a
        swapchain whose images cannot be read.
        '''

    def destroy(self) -> None:
        '''Free the surface. It cannot be used afterwards.'''
