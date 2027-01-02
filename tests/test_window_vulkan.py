# The Vulkan window provider (kivy_vk.core.window.window_vulkan).
#
# Four kinds of tests:
#
# * Kivy's half on a fake storage. These need no window, and are what
#   test_window_sdl3_*.py check for the SDL window.
# * Kivy's half on the storage it really runs on, the native window, with
#   the storage's events given by hand.
# * The native window: made-up events of the system through to Kivy's events,
#   the size, the image handed to the display, the clipboard.
# * More than one window at once: the provider has nothing that ties it to a
#   single one.
#
# Run with `uv run pytest`: conftest.py imports kivy_vk first and keeps
# the native window off the screen.
from __future__ import annotations

from contextlib import contextmanager
import ctypes
import sys
import time
from typing import TYPE_CHECKING
from unittest import mock

import pytest

from kivy.base import EventLoop

if TYPE_CHECKING:
    from collections.abc import Callable, Iterator, Sequence
    from pathlib import Path
    from types import ModuleType
    from typing import Any, Literal

    from kivy_vk.clock import ClockDisplay, FrameSource
    from kivy_vk.core.window._window_vulkan import _WindowVulkanStorage
    from kivy_vk.core.window.window_vulkan import WindowVulkan
    from kivy.input.motionevent import MotionEvent

    Event = tuple[int | float | str | bytes | None, ...]

PORTRAIT = [440, 956]
LANDSCAPE = [956, 440]

# SDL's scan code of the Android back key.
SCANCODE_AC_BACK = 282

# A phone's window is the size and at the place the system gives it, and has
# no mouse, cursor or second window.
desktop = pytest.mark.skipif(
    sys.platform in ('ios', 'android'), reason='a desktop\'s window')

# The key codes of iOS, for the same: USB usages, as SDL's scan codes.
IOS_KEYS = {
    'a': 4, 'c': 6, 'return': 40, 'escape': 41, 'f1': 58, 'left': 80,
    'keypad1': 89, 'shift': 225, 'command': 227,
}

# And Android's: the key codes of its KeyEvent.
ANDROID_KEYS = {
    'back': 4, 'left': 21, 'a': 29, 'c': 31, 'shift': 59, 'return': 66,
    'escape': 111, 'command': 117, 'f1': 131, 'keypad1': 145,
}

# What happens to an Android app's Activity (KVW_ANDROID_*).
ANDROID_RESUMED, ANDROID_PAUSED = 1, 2

# The actions of Android's MotionEvent and KeyEvent.
ACTION_DOWN, ACTION_UP, ACTION_MOVE = 0, 1, 2

_ANDROID_REQUEST = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_int)


class AndroidRequests(ctypes.Structure):
    # kvw_android_requests of _window_vulkan_android.h.
    _fields_ = [
        ('userdata', ctypes.c_void_p),
        ('text_input', _ANDROID_REQUEST),
        ('keep_screen_on', _ANDROID_REQUEST),
        ('fullscreen', _ANDROID_REQUEST),
    ]


class AndroidHost(ctypes.Structure):
    # kvw_android_host of the same: what an app's host calls.
    _fields_ = [
        ('size', ctypes.c_size_t),
        ('surface', ctypes.CFUNCTYPE(
            None, ctypes.c_void_p, ctypes.c_int, ctypes.c_int)),
        ('activity', ctypes.CFUNCTYPE(None, ctypes.c_int)),
        ('touch', ctypes.CFUNCTYPE(
            None, ctypes.c_int, ctypes.c_int, ctypes.c_double,
            ctypes.c_double, ctypes.c_double)),
        ('key', ctypes.CFUNCTYPE(
            None, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int)),
        ('text', ctypes.CFUNCTYPE(None, ctypes.c_char_p)),
        ('keyboard', ctypes.CFUNCTYPE(None, ctypes.c_double)),
        ('requests', ctypes.CFUNCTYPE(None, ctypes.POINTER(AndroidRequests))),
    ]

# Mac virtual key codes, for the made-up key events of the native window.
MAC_KEYS = {
    'a': 0, 'c': 8, 'e': 14, 'return': 36, 'space': 49, 'backspace': 51,
    'escape': 53, 'command': 55, 'shift': 56, 'option': 58, 'control': 59,
    'keypad1': 83, 'f1': 122, 'left': 123,
}


@pytest.fixture
def window_vulkan() -> ModuleType:
    # Not at import: importing Kivy's window package makes the window.
    from kivy_vk.core.window import window_vulkan
    return window_vulkan


class FakeStorage:
    # Plays a fixed list of events.

    def __init__(
            self, events: Sequence[Event] = (), density: float = 1.0,
            window_size: list[int] | None = None) -> None:
        self.events: list[Event] = list(events)
        self.density: float = density
        self.window_size: list[int] | None = window_size

    def get_window_pixel_density(self) -> float:
        return self.density

    def _get_gl_size(self) -> tuple[int, int]:
        # Asked by Kivy 2.3's WindowBase once the density is not 1.
        width, height = self.window_size or (800, 600)
        return int(width * self.density), int(height * self.density)

    def poll(self) -> Event | Literal[False]:
        if self.events:
            return self.events.pop(0)
        return False

    def show_unshown(self) -> bool:
        # Asked by every pass of the main loop: no frame is left unshown.
        return False


@contextmanager
def fake_window(
        window_vulkan: ModuleType, storage: FakeStorage,
        **attributes: object) -> Iterator[WindowVulkan]:
    # A WindowVulkan on `storage` that never ran __init__: it would open a
    # real window. (WindowVulkan is no singleton: this is an object of its
    # own, and the real window, if there is one, is not touched.)
    cls = window_vulkan.WindowVulkan
    with mock.patch.object(EventLoop, 'quit', False):
        window = cls.__new__(cls)
        # First: Kivy 2.3's WindowBase asks it for its size as soon as the
        # density is not 1.
        window._win = storage
        window._density = storage.density
        window._size = [800, 600]
        window._do_resize_ev = None
        window._pause_loop = False
        window.initialized = True
        for name, value in attributes.items():
            setattr(window, name, value)
        yield window


# -----------------------------------------------------------------------------
# Kivy's half on a fake storage


@pytest.mark.parametrize('platform, expected', [
    ('android', 27),
    ('linux', SCANCODE_AC_BACK | (1 << 30)),
])
def test_back_key_is_escape_on_android(
        window_vulkan: ModuleType, platform: str, expected: int) -> None:
    events = [('keydown', 0, window_vulkan.SDLK_AC_BACK, SCANCODE_AC_BACK,
               None)]
    keys = []

    def on_keyboard(
            window: WindowVulkan, key: int,
            *largs: int | str | list[str] | None) -> bool:
        keys.append(key)
        return True

    def poll() -> tuple[str | int | None, ...] | Literal[False]:
        return events.pop(0) if events else False

    cls = window_vulkan.WindowVulkan
    with mock.patch.object(window_vulkan, 'platform', platform), \
            mock.patch.object(
                window_vulkan, '_WindowVulkanStorage') as storage, \
            mock.patch.object(window_vulkan.WindowBase, '__init__'), \
            mock.patch.object(EventLoop, 'quit', False):
        storage.return_value.poll.side_effect = poll
        window = cls()
        window.bind(on_keyboard=on_keyboard)
        window.mainloop()
    assert keys == [expected]


def test_update_density_schedules_resize_when_density_changes(
        window_vulkan: ModuleType) -> None:
    with fake_window(window_vulkan, FakeStorage()) as window:
        window._win.density = 1.25
        with mock.patch.object(window, '_schedule_resize') as schedule:
            window._update_density()
        assert window._density == 1.25
        schedule.assert_called_once_with()


def test_update_density_skips_resize_when_unchanged_or_uninitialized(
        window_vulkan: ModuleType) -> None:
    with fake_window(window_vulkan, FakeStorage(density=1.25)) as window:
        with mock.patch.object(window, '_schedule_resize') as schedule:
            window._update_density()
        schedule.assert_not_called()

    with fake_window(
            window_vulkan, FakeStorage(), initialized=False) as window:
        window._win.density = 2.0
        with mock.patch.object(window, '_schedule_resize') as schedule:
            window._update_density()
        assert window._density == 2.0
        schedule.assert_not_called()


def test_windowpixelsizechanged_schedules_resize_on_density_change(
        window_vulkan: ModuleType) -> None:
    storage = FakeStorage(events=[('windowpixelsizechanged', )])
    with fake_window(window_vulkan, storage) as window:
        storage.density = 2.0
        with mock.patch.object(window, '_schedule_resize') as schedule:
            window.mainloop()
        assert window._density == 2.0
        schedule.assert_called_once_with()


class PausedStorage(FakeStorage):
    # Plays its events while paused, then ends the pause on the next wait,
    # as the event filter does when the app comes back to the foreground.

    window: WindowVulkan | None = None

    def wait_event(self) -> None:
        if not self.events:
            self.window._pause_loop = False

    def poll(self) -> Event | Literal[False]:
        if self.window._pause_loop and self.events:
            return self.events.pop(0)
        return False


@contextmanager
def paused_window(
        window_vulkan: ModuleType, events: Sequence[Event],
        window_size: list[int], pause: bool = True,
) -> Iterator[tuple[WindowVulkan, mock.MagicMock, mock.MagicMock]]:
    storage = PausedStorage(events=events, window_size=window_size)
    with fake_window(
            window_vulkan, storage, _size=list(PORTRAIT)) as window, \
            mock.patch.object(window, '_update_density') as density, \
            mock.patch.object(window_vulkan, 'Clock') as clock:
        storage.window = window
        window._pause_loop = pause
        window.mainloop()
        yield window, density, clock.schedule_once


def test_resize_discarded_while_paused_is_applied_on_resume(
        window_vulkan: ModuleType) -> None:
    events = [('windowresized', *LANDSCAPE), ('windowpixelsizechanged', )]
    with paused_window(window_vulkan, events, LANDSCAPE) as (
            window, update_density, schedule_once):
        assert list(window._size) == LANDSCAPE
        update_density.assert_called_once_with()
        schedule_once.assert_called_once_with(window._do_resize, .1)


def test_resume_without_size_change_schedules_nothing(
        window_vulkan: ModuleType) -> None:
    with paused_window(window_vulkan, [], list(PORTRAIT)) as (
            window, update_density, schedule_once):
        assert list(window._size) == PORTRAIT
        update_density.assert_not_called()
        schedule_once.assert_not_called()


def test_unpaused_mainloop_does_not_read_size_back(
        window_vulkan: ModuleType) -> None:
    # The storage's size differs, but no pause ran: the resize event owns
    # this, not the check made on resume.
    with paused_window(window_vulkan, [], LANDSCAPE, pause=False) as (
            window, update_density, schedule_once):
        assert list(window._size) == PORTRAIT
        schedule_once.assert_not_called()


# -----------------------------------------------------------------------------
# Kivy's half on its real storage


class Recorder:
    # Kivy's window events, as (name, *args) in the order they came.

    NAMES: tuple[str, ...] = (
        'on_mouse_down', 'on_mouse_up', 'on_mouse_move', 'on_key_down',
        'on_key_up', 'on_textinput', 'on_resize', 'on_cursor_enter',
        'on_cursor_leave', 'on_request_close', 'on_drop_file',
        'on_drop_text')

    handlers: dict[str, Callable[..., bool]]

    def __init__(self, window: WindowVulkan) -> None:
        self.window: WindowVulkan = window
        self.events: list[tuple[Any, ...]] = []
        self.handlers = {name: self._handler(name) for name in self.NAMES}
        window.bind(**self.handlers)

    def _handler(self, name: str) -> Callable[..., bool]:
        def handler(window: WindowVulkan, *args: Any, **kwargs: Any) -> bool:
            self.events.append((name, ) + args)
            # A close that is asked for is refused: the tests go on.
            return name == 'on_request_close'
        return handler

    def release(self) -> None:
        self.window.unbind(**self.handlers)

    def named(self, *names: str) -> list[tuple[Any, ...]]:
        return [event for event in self.events if event[0] in names]


def turn(window: WindowVulkan, count: int = 2) -> None:
    # What EventLoop.mainloop() does `count` times.
    for _ in range(count):
        EventLoop.idle()
        window.mainloop()


@pytest.fixture
def window(window_vulkan: ModuleType) -> Iterator[WindowVulkan]:
    from kivy.core.window import Window
    assert isinstance(Window, window_vulkan.WindowVulkan)
    EventLoop.ensure_window()
    if sys.platform == 'android' and not Window._win.get_native_handle():
        # A place to draw in comes from the app's Activity, and a test app
        # gives none: one of the test's own, shown nowhere.
        Window._win.test_event('surface', *PORTRAIT)
        turn(Window, 10)
    # Other tests leave the window turned, or with a density of their own.
    old_rotation, old_density = Window.rotation, Window._density
    Window.rotation = 0
    Window._density = Window._win.get_window_pixel_density()
    old_size = tuple(Window.system_size)
    old_modifiers = Window._modifiers
    Window._mouse_buttons_down.clear()
    recorder = Recorder(Window)
    with mock.patch.object(EventLoop, 'quit', False):
        turn(Window)
        del recorder.events[:]
        Window.recorder = recorder
        yield Window
        if tuple(Window.system_size) != old_size:
            Window.system_size = old_size
            turn(Window, 10)
    del Window.recorder
    recorder.release()
    Window.rotation, Window._density = old_rotation, old_density
    Window._modifiers = old_modifiers
    Window._mouse_buttons_down.clear()


def test_pushed_mouse_events_reach_kivy(window: WindowVulkan) -> None:
    win = window._win
    win.push('mousemotion', 30, 20)
    win.push('mousebuttondown', 30, 20, 1)
    win.push('mousemotion', 40, 25)
    win.push('mousebuttonup', 40, 25, 1)
    win.push('mousebuttondown', 5, 5, 3)
    win.push('mousebuttonup', 5, 5, 3)
    turn(window)
    assert window.recorder.named(
        'on_mouse_down', 'on_mouse_move', 'on_mouse_up') == [
        ('on_mouse_down', 30, 20, 'left', []),
        ('on_mouse_move', 40, 25, []),
        ('on_mouse_up', 40, 25, 'left', []),
        ('on_mouse_down', 5, 5, 'right', []),
        ('on_mouse_up', 5, 5, 'right', []),
    ]
    # Kivy's y goes up, in pixels.
    density = window._density
    assert tuple(window.mouse_pos) == (
        5 * density, (window.system_size[1] - 1 - 5) * density)


@pytest.mark.parametrize('mod, modifiers', [
    ('KMOD_NONE', []),
    ('KMOD_NUM', ['numlock']),
    ('KMOD_LALT', ['alt']),
])
def test_numpad_0_modifiers(
        window: WindowVulkan, window_vulkan: ModuleType, mod: str,
        modifiers: list[str]) -> None:
    # Key codes and the KMOD_* bits overlap: numpad 0 is Kivy's 256, which
    # is KMOD_LALT.
    window._win.push(
        'keydown', getattr(window_vulkan, mod), window_vulkan.SDLK_KP_0, 0,
        None)
    turn(window)
    (_, key, _, _, seen), = window.recorder.named('on_key_down')
    assert (key, sorted(seen)) == (256, modifiers)


@pytest.mark.parametrize('key, mod, expected', [
    ('SDLK_LALT', 'KMOD_LALT', (308, ['alt'])),
    ('SDLK_LCTRL', 'KMOD_LCTRL', (305, ['ctrl'])),
])
def test_modifier_key_reports_itself(
        window: WindowVulkan, window_vulkan: ModuleType, key: str, mod: str,
        expected: tuple[int, list[str]]) -> None:
    window._win.push(
        'keydown', getattr(window_vulkan, mod), getattr(window_vulkan, key),
        0, None)
    turn(window)
    (_, key, _, _, seen), = window.recorder.named('on_key_down')
    assert (key, sorted(seen)) == expected


def test_pushed_text_and_close(window: WindowVulkan) -> None:
    win = window._win
    win.push('textinput', 'héllo')
    win.push('windowclose')
    turn(window)
    assert window.recorder.named('on_textinput') == [
        ('on_textinput', 'héllo')]
    assert window.recorder.named('on_request_close') == [
        ('on_request_close', )]
    assert EventLoop.quit is False


@desktop
def test_system_size_resizes_window_and_surface(window: WindowVulkan) -> None:
    win = window._win
    width, height = window.system_size
    window.system_size = (width + 40, height + 20)
    turn(window, 12)        # the resize is delayed by a tenth of a second
    assert list(win.window_size) == [width + 40, height + 20]
    assert window.recorder.named('on_resize')[-1] == (
        'on_resize', (width + 40) * window._density,
        (height + 20) * window._density)
    if win.surface is not None:
        assert tuple(win.surface.size) == tuple(win.window_pixel_size)


# -----------------------------------------------------------------------------
# The native window


@pytest.fixture
def native(window: WindowVulkan) -> WindowVulkan:
    # The window, for the tests of its native half.
    assert window._win.get_native_handle()
    return window


def send(window: WindowVulkan, *events: Event) -> None:
    # Give the system's made-up events to the native window.
    for event in events:
        if not window._win.test_event(*event):
            pytest.skip('this platform cannot make up %r' % (event[0], ))
    turn(window)


@pytest.fixture
def mac(native: WindowVulkan) -> WindowVulkan:
    from kivy.utils import platform
    if platform != 'macosx':
        pytest.skip('the key codes of this test are the Mac\'s')
    return native


def test_native_mouse(native: WindowVulkan) -> None:
    send(native,
         ('mousemove', 100, 50),
         ('mousedown', 100, 50, 1), ('mousemove', 120, 60),
         ('mouseup', 120, 60, 1),
         ('mousedown', 30, 30, 3), ('mouseup', 30, 30, 3))
    assert native.recorder.named(
        'on_mouse_down', 'on_mouse_move', 'on_mouse_up') == [
        ('on_mouse_down', 100, 50, 'left', []),
        ('on_mouse_move', 120, 60, []),
        ('on_mouse_up', 120, 60, 'left', []),
        ('on_mouse_down', 30, 30, 'right', []),
        ('on_mouse_up', 30, 30, 'right', []),
    ]


def test_native_wheel_names(native: WindowVulkan) -> None:
    # Kivy's half asks where the pointer is before it passes a wheel on, and
    # the pointer is not the test's to move: the storage is read directly.
    win = native._win
    turn(native)
    seen = []
    for x, y in ((0, 1), (0, -1), (1, 0), (-1, 0)):
        if not win.test_event('wheel', x, y):
            pytest.skip('this platform cannot make up a wheel')
        event = win.poll()
        while event and not event[0].startswith('mousewheel'):
            event = win.poll()
        seen.append(event[0] if event else None)
    assert seen == [
        'mousewheeldown', 'mousewheelup', 'mousewheelright',
        'mousewheelleft']


def test_native_keys(mac: WindowVulkan, window_vulkan: ModuleType) -> None:
    shift, command = window_vulkan.KMOD_LSHIFT, window_vulkan.KMOD_LGUI
    send(mac,
         ('keydown', 0, 0, MAC_KEYS['a'], 0, 'a'),
         ('keyup', 0, 0, MAC_KEYS['a'], 0, 'a'),
         ('keydown', 0, 0, MAC_KEYS['shift'], shift),
         ('keydown', 0, 0, MAC_KEYS['a'], shift, 'A'),
         ('keyup', 0, 0, MAC_KEYS['a'], shift, 'A'),
         ('keyup', 0, 0, MAC_KEYS['shift'], 0),
         ('keydown', 0, 0, MAC_KEYS['left'], 0, '\uf702'),
         ('keydown', 0, 0, MAC_KEYS['return'], 0, '\r'),
         ('keydown', 0, 0, MAC_KEYS['escape'], 0, '\x1b'),
         ('keydown', 0, 0, MAC_KEYS['f1'], 0, '\uf704'),
         ('keydown', 0, 0, MAC_KEYS['keypad1'], 0, '1'),
         ('keydown', 0, 0, MAC_KEYS['command'], command),
         ('keydown', 0, 0, MAC_KEYS['c'], command, 'c'),
         ('keyup', 0, 0, MAC_KEYS['c'], command, 'c'),
         ('keyup', 0, 0, MAC_KEYS['command'], 0))
    # key, scan code (a USB usage, as SDL's) and modifiers
    downs = [(key, scancode, sorted(modifiers)) for _, key, scancode, _,
             modifiers in mac.recorder.named('on_key_down')]
    assert downs == [
        (97, 4, []),
        (304, 225, ['shift']),
        (97, 4, ['shift']),         # the key, not the character it types
        (276, 80, []),
        (13, 40, []),
        (27, 41, []),
        (282, 58, []),
        (257, 89, []),
        (309, 227, ['meta']),
        (99, 6, ['meta']),
    ]
    ups = [event[1:] for event in mac.recorder.named('on_key_up')]
    assert ups == [(97, 4), (97, 4), (304, 225), (99, 6), (309, 227)]
    assert mac.modifiers == []


@pytest.fixture
def ios(native: WindowVulkan) -> WindowVulkan:
    from kivy.utils import platform
    if platform != 'ios':
        pytest.skip('the key codes of this test are those of iOS')
    return native


def test_native_keys_of_a_hardware_keyboard_on_ios(
        ios: WindowVulkan, window_vulkan: ModuleType) -> None:
    shift, command = window_vulkan.KMOD_LSHIFT, window_vulkan.KMOD_LGUI
    send(ios,
         ('keydown', 0, 0, IOS_KEYS['a'], 0, 'a'),
         ('keyup', 0, 0, IOS_KEYS['a'], 0, 'a'),
         ('keydown', 0, 0, IOS_KEYS['shift'], shift),
         ('keydown', 0, 0, IOS_KEYS['a'], shift, 'a'),
         ('keyup', 0, 0, IOS_KEYS['a'], shift, 'a'),
         ('keyup', 0, 0, IOS_KEYS['shift'], 0),
         ('keydown', 0, 0, IOS_KEYS['left'], 0),
         ('keydown', 0, 0, IOS_KEYS['return'], 0, '\r'),
         ('keydown', 0, 0, IOS_KEYS['escape'], 0),
         ('keydown', 0, 0, IOS_KEYS['f1'], 0),
         ('keydown', 0, 0, IOS_KEYS['keypad1'], 0, '1'),
         ('keydown', 0, 0, IOS_KEYS['command'], command),
         ('keydown', 0, 0, IOS_KEYS['c'], command, 'c'),
         ('keyup', 0, 0, IOS_KEYS['c'], command, 'c'),
         ('keyup', 0, 0, IOS_KEYS['command'], 0))
    downs = [(key, scancode, sorted(modifiers)) for _, key, scancode, _,
             modifiers in ios.recorder.named('on_key_down')]
    assert downs == [
        (97, 4, []),
        (304, 225, ['shift']),
        (97, 4, ['shift']),
        (276, 80, []),
        (13, 40, []),
        (27, 41, []),
        (282, 58, []),
        (257, 89, []),
        (309, 227, ['meta']),
        (99, 6, ['meta']),
    ]
    ups = [event[1:] for event in ios.recorder.named('on_key_up')]
    assert ups == [(97, 4), (97, 4), (304, 225), (99, 6), (309, 227)]
    assert ios.modifiers == []


@pytest.fixture
def android(native: WindowVulkan) -> WindowVulkan:
    from kivy.utils import platform
    if platform != 'android':
        pytest.skip('this test is about the window of Android')
    return native


def test_native_keys_of_android(
        android: WindowVulkan, window_vulkan: ModuleType) -> None:
    shift, command = window_vulkan.KMOD_LSHIFT, window_vulkan.KMOD_LGUI
    send(android,
         ('keydown', 0, 0, ANDROID_KEYS['a'], 0, 'a'),
         ('keyup', 0, 0, ANDROID_KEYS['a'], 0, 'a'),
         ('keydown', 0, 0, ANDROID_KEYS['shift'], shift),
         ('keydown', 0, 0, ANDROID_KEYS['a'], shift, 'a'),
         ('keyup', 0, 0, ANDROID_KEYS['a'], shift, 'a'),
         ('keyup', 0, 0, ANDROID_KEYS['shift'], 0),
         ('keydown', 0, 0, ANDROID_KEYS['left'], 0),
         ('keydown', 0, 0, ANDROID_KEYS['return'], 0),
         ('keydown', 0, 0, ANDROID_KEYS['escape'], 0),
         ('keydown', 0, 0, ANDROID_KEYS['f1'], 0),
         ('keydown', 0, 0, ANDROID_KEYS['keypad1'], 0, '1'),
         ('keydown', 0, 0, ANDROID_KEYS['command'], command),
         ('keydown', 0, 0, ANDROID_KEYS['c'], command, 'c'),
         ('keyup', 0, 0, ANDROID_KEYS['c'], command, 'c'),
         ('keyup', 0, 0, ANDROID_KEYS['command'], 0),
         # The back button is Kivy's escape.
         ('keydown', 0, 0, ANDROID_KEYS['back'], 0),
         ('keyup', 0, 0, ANDROID_KEYS['back'], 0))
    downs = [(key, scancode, sorted(modifiers)) for _, key, scancode, _,
             modifiers in android.recorder.named('on_key_down')]
    assert downs == [
        (97, 4, []),
        (304, 225, ['shift']),
        (97, 4, ['shift']),
        (276, 80, []),
        (13, 40, []),
        (27, 41, []),
        (282, 58, []),
        (257, 89, []),
        (309, 227, ['meta']),
        (99, 6, ['meta']),
        (27, SCANCODE_AC_BACK, []),
    ]
    ups = [event[1:] for event in android.recorder.named('on_key_up')]
    assert ups == [
        (97, 4), (97, 4), (304, 225), (99, 6), (309, 227),
        (27, SCANCODE_AC_BACK)]
    assert android.modifiers == []
    # Nothing was typed: the keyboard was not asked for.
    assert android.recorder.named('on_textinput') == []


def test_native_text_of_the_keyboard_on_android(
        android: WindowVulkan) -> None:
    from kivy.uix.widget import Widget

    def closed() -> None:
        pass

    keyboard = android.request_keyboard(closed, Widget(), 'text')
    try:
        turn(android)
        assert android._win.is_keyboard_shown()
        del android.recorder.events[:]
        # What the system's keyboard commits comes with no key of its own;
        # a new line is the return key.
        send(android,
             ('keydown', 0, 0, ANDROID_KEYS['a'], 0, 'a'),
             ('keyup', 0, 0, ANDROID_KEYS['a'], 0, 'a'),
             ('keydown', 0, 0, 0, 0, 'h\u00e9 \u65e5\n'))
        assert android.recorder.named('on_textinput') == [
            ('on_textinput', 'a'), ('on_textinput', 'h\u00e9 \u65e5')]
        assert [event[1:3] for event in android.recorder.named(
            'on_key_down')] == [(97, 4), (13, 40)]

        # Up, then put away by the user: no longer asked for.
        send(android, ('keyboard', 0, 300))
        assert android._win.is_keyboard_shown()
        send(android, ('keyboard', 0, 0))
        assert not android._win.is_keyboard_shown()
    finally:
        keyboard.release()
        turn(android)
    assert not android._win.is_keyboard_shown()


def test_native_place_to_draw_in_goes_and_comes_back_on_android(
        android: WindowVulkan) -> None:
    # Android takes an app's place to draw in away whenever the app is not
    # in front, and gives it another when it is again. The window, its
    # surface and everything drawn with stay.
    from kivy.graphics import Color, Rectangle
    storage = android._win
    surface = storage.surface
    width, height = storage.window_size
    assert surface.has_window
    instructions = [
        Color(0, 0, 1, 1), Rectangle(pos=(0, 0), size=(4000, 4000))]
    for instruction in instructions:
        android.canvas.add(instruction)
    try:
        # In the order the Activity says it: paused, the place gone, resumed,
        # another place, of another size.
        storage.test_event('activity', a=ANDROID_PAUSED)
        storage.test_event('surface', 0, 0)
        storage.test_event('activity', a=ANDROID_RESUMED)
        turn(android)
        assert storage.surface is surface
        assert not surface.has_window
        assert not storage.get_native_handle()
        # A frame meanwhile is drawn, and shown nowhere.
        android.canvas.ask_update()
        turn(android)

        storage.test_event('surface', height, width)
        turn(android, 10)
        assert surface.has_window
        assert storage.get_native_handle()
        assert tuple(storage.window_size) == (height, width)
        assert tuple(android.size) == (height, width)
        assert tuple(surface.size) == (height, width)

        surface.capture_next_present()
        android.canvas.ask_update()
        turn(android)
        shown = surface.captured()
        if shown is not None:
            assert shown[:2] == (height, width)
            assert tuple(shown[2][:3]) == (0, 0, 255)
            assert tuple(shown[2][-4:-1]) == (0, 0, 255)
    finally:
        for instruction in instructions:
            android.canvas.remove(instruction)
        storage.test_event('surface', width, height)
        android.canvas.ask_update()
        turn(android, 10)
    assert tuple(android.size) == (width, height)


def test_native_host_tells_the_window_on_android(
        android: WindowVulkan) -> None:
    # What an app's host does: it takes the functions out of the capsule, and
    # calls them from the Activity's thread, which is not Python's.
    import threading
    from kivy.uix.widget import Widget
    from kivy_vk.core.window import _window_vulkan
    storage = android._win
    surface = storage.surface
    width, height = storage.window_size

    name = b'kivy_vk.core.window._window_vulkan.host'
    get_pointer = ctypes.pythonapi.PyCapsule_GetPointer
    get_pointer.restype = ctypes.c_void_p
    get_pointer.argtypes = [ctypes.py_object, ctypes.c_char_p]
    host = AndroidHost.from_address(get_pointer(_window_vulkan.host, name))
    assert host.size == ctypes.sizeof(AndroidHost)

    def tell(*calls: Callable[[], None], turns: int = 2) -> None:
        def run() -> None:
            for call in calls:
                call()

        thread = threading.Thread(target=run)
        thread.start()
        thread.join()
        turn(android, turns)

    asked: list[tuple[str, int]] = []

    def request(name: str) -> Callable[[int | None, int], None]:
        def handler(userdata: int | None, value: int) -> None:
            asked.append((name, value))
        return handler

    requests = AndroidRequests(
        None, _ANDROID_REQUEST(request('text_input')),
        _ANDROID_REQUEST(request('keep_screen_on')),
        _ANDROID_REQUEST(request('fullscreen')))
    seen: list[tuple[str, float, float]] = []

    def record(name: str) -> Callable[[WindowVulkan, MotionEvent], None]:
        def handler(window: WindowVulkan, touch: MotionEvent) -> None:
            seen.append((name, round(touch.sx, 3), round(touch.sy, 3)))
        return handler

    handlers = {name: record(name) for name in (
        'on_touch_down', 'on_touch_move', 'on_touch_up')}
    android.bind(**handlers)
    keyboard = None
    try:
        # Touches, one a frame (see the test of the fingers).
        tell(lambda: host.touch(ACTION_DOWN, 0, width / 4, height / 4, 1.))
        tell(lambda: host.touch(ACTION_MOVE, 0, width / 2, height / 2, 1.))
        tell(lambda: host.touch(ACTION_UP, 0, width / 2, height / 2, 0.))
        assert seen == [
            ('on_touch_down', .25, .75),
            ('on_touch_move', .5, .5),
            ('on_touch_up', .5, .5),
        ]

        # Keys.
        tell(lambda: host.key(ACTION_DOWN, ANDROID_KEYS['a'], 0, 0),
             lambda: host.key(ACTION_UP, ANDROID_KEYS['a'], 0, 0))
        assert [event[1:3] for event in android.recorder.named(
            'on_key_down', 'on_key_up')] == [(97, 4), (97, 4)]

        # What the window asks of the host: what is wanted by the time the
        # host says whom to ask, and each change after.
        tell(lambda: host.requests(ctypes.byref(requests)))
        assert sorted(name for name, _ in asked) == [
            'fullscreen', 'keep_screen_on', 'text_input']
        assert ('text_input', 0) in asked
        del asked[:]

        def closed() -> None:
            pass

        keyboard = android.request_keyboard(closed, Widget(), 'text')
        turn(android)
        assert asked == [('text_input', 1)]
        # The keyboard the host then shows, and what is typed on it.
        tell(lambda: host.keyboard(120.),
             lambda: host.text('h\u00e9'.encode('utf-8')))
        assert android.keyboard_height == 120
        assert android.recorder.named('on_textinput') == [
            ('on_textinput', 'h\u00e9')]
        keyboard.release()
        keyboard = None
        turn(android)
        assert asked == [('text_input', 1), ('text_input', 0)]
        tell(lambda: host.keyboard(0.))
        assert android.keyboard_height == 0

        # The place to draw in goes, and comes back where it was.
        place = storage.get_native_handle()
        tell(lambda: host.surface(None, 0, 0))
        assert not surface.has_window
        assert not storage.get_native_handle()
        tell(lambda: host.surface(place, 0, 0), turns=10)
        assert surface.has_window
        assert storage.get_native_handle() == place
        assert tuple(storage.window_size) == (width, height)
        surface.capture_next_present()
        android.canvas.ask_update()
        turn(android)
        shown = surface.captured()
        if shown is not None:
            assert shown[:2] == (width, height)
    finally:
        if keyboard is not None:
            keyboard.release()
        android.unbind(**handlers)
        # Before the functions above are gone.
        tell(lambda: host.requests(None))


def test_native_fingers_are_kivys_touches(native: WindowVulkan) -> None:
    seen: list[tuple[str, float, float]] = []

    def record(name: str) -> Callable[[WindowVulkan, MotionEvent], None]:
        def handler(window: WindowVulkan, touch: MotionEvent) -> None:
            seen.append((name, round(touch.sx, 3), round(touch.sy, 3)))
        return handler

    handlers = {name: record(name) for name in (
        'on_touch_down', 'on_touch_move', 'on_touch_up')}
    width, height = native._win.window_size
    native.bind(**handlers)
    try:
        # One a frame: Kivy hands a frame's touches on at its end, each as
        # it is by then.
        send(native, ('fingerdown', width / 4, height / 4))
        send(native, ('fingermove', width / 2, height / 2))
        send(native, ('fingerup', width / 2, height / 2))
    finally:
        native.unbind(**handlers)
    # Where on the window as a part of it, and Kivy's y goes up.
    assert seen == [
        ('on_touch_down', .25, .75),
        ('on_touch_move', .5, .5),
        ('on_touch_up', .5, .5),
    ]


def test_native_keyboard_height_is_kivys(native: WindowVulkan) -> None:
    assert native.keyboard_height == 0
    try:
        send(native, ('keyboard', 0, 120))
        assert native._win.get_keyboard_height() == 120
        assert native.keyboard_height == 120 * native._density
    finally:
        native._win.test_event('keyboard', 0, 0)
        turn(native)
    assert native.keyboard_height == 0


def test_native_text_input_only_while_keyboard_is_requested(
        mac: WindowVulkan) -> None:
    typed = (
        ('keydown', 0, 0, MAC_KEYS['a'], 0, 'a'),
        ('keyup', 0, 0, MAC_KEYS['a'], 0, 'a'),
        ('keydown', 0, 0, MAC_KEYS['e'], 0, 'é'),
        ('keyup', 0, 0, MAC_KEYS['e'], 0, 'é'),
        ('keydown', 0, 0, MAC_KEYS['return'], 0, '\r'),
        ('keyup', 0, 0, MAC_KEYS['return'], 0, '\r'),
        ('keydown', 0, 0, MAC_KEYS['backspace'], 0, '\x7f'),
        ('keyup', 0, 0, MAC_KEYS['backspace'], 0, '\x7f'))
    send(mac, *typed)
    assert mac.recorder.named('on_textinput') == []
    assert len(mac.recorder.named('on_key_down')) == 4

    from kivy.uix.widget import Widget

    def closed() -> None:
        pass

    keyboard = mac.request_keyboard(closed, Widget(), 'text')
    try:
        turn(mac)
        assert mac._win.is_keyboard_shown()
        del mac.recorder.events[:]
        send(mac, *typed)
        # Text comes besides the keys; return and backspace are keys only.
        assert mac.recorder.named('on_textinput') == [
            ('on_textinput', 'a'), ('on_textinput', 'é')]
        assert len(mac.recorder.named('on_key_down')) == 4
    finally:
        keyboard.release()
        turn(mac)
    assert not mac._win.is_keyboard_shown()


def test_native_close_button_asks_kivy(native: WindowVulkan) -> None:
    send(native, ('close', ))
    assert native.recorder.named('on_request_close') == [
        ('on_request_close', )]
    assert EventLoop.quit is False


def test_native_live_resize_draws_from_inside_the_pump(
        native: WindowVulkan) -> None:
    # While an edge of the window is dragged the system keeps the event
    # loop: the storage calls back, and Kivy draws from there.
    win = native._win
    width, height = win.window_size
    idles = []
    idle = EventLoop.idle

    def counting_idle() -> bool:
        idles.append(native._size[:])
        return idle()

    with mock.patch.object(EventLoop, 'idle', counting_idle):
        if not win.test_event('liveresize', width + 60, height + 30):
            pytest.skip('this platform cannot make up a live resize')
        native.mainloop()       # the pump, and the frame from inside it
    assert [width + 60, height + 30] in [list(size) for size in idles]
    turn(native, 12)
    assert list(win.window_size) == [width + 60, height + 30]
    assert tuple(native.system_size) == (width + 60, height + 30)
    if win.surface is not None:
        assert tuple(win.surface.size) == tuple(win.window_pixel_size)


def test_native_presents_the_frame_the_right_way_up(
        native: WindowVulkan) -> None:
    from kivy.graphics import Color, Rectangle
    from kivy.graphics.opengl import (
        GL_RGBA, GL_UNSIGNED_BYTE, glReadPixels)
    surface = native._win.surface

    width, height = (int(v) for v in native.size)
    with native.canvas:
        instructions = [
            Color(1, 0, 0, 1),
            Rectangle(pos=(0, 0), size=(40, 30)),                  # bottom
            Color(0, 1, 0, 1),
            Rectangle(pos=(width - 40, height - 30), size=(40, 30)),  # top
        ]
    try:
        surface.capture_next_present()
        native.canvas.ask_update()
        turn(native)
        shown = surface.captured()
        if shown is None:
            pytest.skip('the swapchain cannot be read back here')
        shown_width, shown_height, shown_pixels = shown
        assert (shown_width, shown_height) == (width, height)

        def at(x: int, y_from_top: int) -> tuple[int, ...]:
            offset = (y_from_top * shown_width + x) * 4
            return tuple(shown_pixels[offset:offset + 3])

        assert at(5, height - 5) == (255, 0, 0)        # bottom left
        assert at(width - 5, 5) == (0, 255, 0)         # top right
        assert at(5, 5) == at(width - 5, height - 5)   # the two others

        # And the whole of it is GL's framebuffer, first row last.
        native.dispatch('on_draw')
        drawn = bytes(glReadPixels(
            0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE))
        row = width * 4
        flipped = b''.join(
            drawn[y * row:(y + 1) * row] for y in reversed(range(height)))
        assert flipped == shown_pixels
    finally:
        for instruction in instructions:
            native.canvas.remove(instruction)
        native.canvas.ask_update()
        turn(native)


def _frame(native: WindowVulkan) -> None:
    # One frame of the window, whatever the loop would have done.
    native.dispatch('on_draw')
    native.dispatch('on_flip')


def test_native_frame_is_drawn_into_the_image_the_window_shows(
        native: WindowVulkan) -> None:
    # Nothing is copied to get a frame on screen, and a frame costs a GPU
    # that works in tiles one pass that loads nothing and stores the colour:
    # depth and stencil are there while it is drawn and not kept after.
    from kivy.graphics import (
        Color, Rectangle, StencilPop, StencilPush, StencilUnUse, StencilUse)
    surface = native._win.surface
    width, height = (int(v) for v in native.size)
    with native.canvas:
        instructions = [
            StencilPush(),
            Rectangle(pos=(0, 0), size=(width // 2, height)),
            StencilUse(),
            Color(0, 1, 0, 1),
            Rectangle(pos=(0, 0), size=(width, height)),
            StencilUnUse(),
            Rectangle(pos=(0, 0), size=(width // 2, height)),
            StencilPop(),
        ]
    try:
        _frame(native)
        for _ in range(3):
            opened = surface.passes_opened()
            loaded, stored = surface.planes()
            _frame(native)
            assert surface.passes_opened() - opened == 1
            assert surface.planes() == (loaded, stored + 1)

        surface.capture_next_present()
        opened = surface.passes_opened()
        loaded, stored = surface.planes()
        _frame(native)
        assert surface.passes_opened() - opened == 1
        assert surface.planes() == (loaded, stored + 1)
        shown = surface.captured()
        if shown is None:
            pytest.skip('the swapchain cannot be read back here')
        shown_width, shown_height, pixels = shown
        assert (shown_width, shown_height) == (width, height)

        def at(x: int, y_from_top: int) -> tuple[int, ...]:
            offset = (y_from_top * shown_width + x) * 4
            return tuple(pixels[offset:offset + 3])

        # The stencil clipped the fill to the left half.
        assert at(5, 5) == at(5, height - 5) == (0, 255, 0)
        assert at(width - 5, 5) == at(width - 5, height - 5) == (0, 0, 0)
    finally:
        for instruction in instructions:
            native.canvas.remove(instruction)
        native.canvas.ask_update()
        turn(native)


def test_native_frame_keeps_its_stencil_when_its_pass_is_opened_again(
        native: WindowVulkan) -> None:
    # A texture that changes after the frame drew it ends the window's pass
    # in the middle of the frame. That pass stores everything and the one
    # after it loads everything: the stencil still clips.
    from kivy.graphics import (
        Callback, Color, Rectangle, StencilPop, StencilPush, StencilUnUse,
        StencilUse)
    from kivy.graphics.texture import Texture
    surface = native._win.surface
    width, height = (int(v) for v in native.size)
    texture = Texture.create(size=(1, 1), colorfmt='rgba')
    texture.blit_buffer(bytes([255, 255, 255, 255]), colorfmt='rgba')

    def change(instruction: Callback) -> None:
        texture.blit_buffer(bytes([0, 0, 255, 255]), colorfmt='rgba')

    with native.canvas:
        instructions = [
            StencilPush(),
            Rectangle(pos=(0, 0), size=(width // 2, height)),
            StencilUse(),
            Color(1, 1, 1, 1),
            Rectangle(texture=texture, pos=(0, 0), size=(4, 4)),
            Callback(change),
            Rectangle(texture=texture, pos=(0, 0), size=(width, height)),
            StencilUnUse(),
            Rectangle(pos=(0, 0), size=(width // 2, height)),
            StencilPop(),
        ]
    try:
        _frame(native)
        surface.capture_next_present()
        opened = surface.passes_opened()
        loaded, stored = surface.planes()
        _frame(native)
        assert surface.passes_opened() - opened == 2
        assert surface.planes() == (loaded + 3, stored + 3 + 1)
        shown = surface.captured()
        if shown is None:
            pytest.skip('the swapchain cannot be read back here')
        shown_width, shown_height, pixels = shown

        def at(x: int, y_from_top: int) -> tuple[int, ...]:
            offset = (y_from_top * shown_width + x) * 4
            return tuple(pixels[offset:offset + 3])

        assert at(width // 4, height // 2) == (0, 0, 255)
        assert at(width - 5, height // 2) == (0, 0, 0)
    finally:
        for instruction in instructions:
            native.canvas.remove(instruction)
        native.canvas.ask_update()
        turn(native)


def test_native_shader_counts_rows_from_the_bottom(
        native: WindowVulkan) -> None:
    # The window's image has its top row first, and GL counts from the
    # bottom: gl_FragCoord.y and dFdy are GL's all the same. Red in the 16
    # rows at the bottom, green where a row up is one more.
    from kivy.graphics import Rectangle, RenderContext
    surface = native._win.surface
    width, height = (int(v) for v in native.size)
    rows = RenderContext(
        use_parent_projection=True, use_parent_modelview=True,
        use_parent_frag_modelview=True)
    rows.shader.fs = '''
#extension GL_OES_standard_derivatives : enable
$HEADER$
void main (void){
    float up = dFdy(gl_FragCoord.y);
    gl_FragColor = vec4(
        gl_FragCoord.y < 16.0 ? 1.0 : 0.0, up > 0.5 ? 1.0 : 0.0, 0.0, 1.0);
}
'''
    assert rows.shader.success
    with rows:
        Rectangle(pos=(0, 0), size=(width, height))
    native.canvas.add(rows)
    try:
        surface.capture_next_present()
        _frame(native)
        shown = surface.captured()
        if shown is None:
            pytest.skip('the swapchain cannot be read back here')
        shown_width, shown_height, pixels = shown

        def at(x: int, y_from_top: int) -> tuple[int, ...]:
            offset = (y_from_top * shown_width + x) * 4
            return tuple(pixels[offset:offset + 3])

        assert at(10, height - 1) == at(10, height - 16) == (255, 255, 0)
        assert at(10, height - 17) == at(10, 0) == (0, 255, 0)
    finally:
        native.canvas.remove(rows)
        native.canvas.ask_update()
        turn(native)


def test_native_window_is_read_only_when_that_was_asked_for(
        native: WindowVulkan) -> None:
    # A window's images are the display's alone, unless the surface was
    # made readable before the frame.
    from kivy.graphics import Color, Rectangle
    from kivy.graphics.opengl import (
        GL_INVALID_OPERATION, GL_NO_ERROR, GL_RGBA, GL_UNSIGNED_BYTE,
        glGetError, glReadPixels)
    surface = native._win.surface
    with native.canvas:
        instructions = [
            Color(1, 0, 0, 1), Rectangle(pos=(0, 0), size=native.size)]
    try:
        turn(native)
        surface.set_readable(False)
        while glGetError() != GL_NO_ERROR:
            pass
        native.dispatch('on_draw')
        glReadPixels(2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE)
        assert glGetError() == GL_INVALID_OPERATION
        native.dispatch('on_flip')

        assert surface.set_readable(True) is False
        native.dispatch('on_draw')
        assert tuple(glReadPixels(
            2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE)) == (255, 0, 0, 255)
        assert glGetError() == GL_NO_ERROR
        native.dispatch('on_flip')
        assert surface.set_readable(False) is True
    finally:
        surface.set_readable(False)
        for instruction in instructions:
            native.canvas.remove(instruction)
        native.canvas.ask_update()
        turn(native)


def test_native_frame_nothing_was_drawn_in_is_black(
        native: WindowVulkan) -> None:
    storage = native._win
    storage.make_current()
    storage.surface.capture_next_present()
    storage.flip()
    shown = storage.surface.captured()
    if shown is None:
        pytest.skip('the swapchain cannot be read back here')
    _, _, pixels = shown
    assert tuple(pixels[:4]) == tuple(pixels[-4:]) == (0, 0, 0, 255)
    native.canvas.ask_update()
    turn(native)


def _layer_of(window: int) -> int:
    # What a surface of an NSWindow is made on: its content view's layer.
    from ctypes.util import find_library
    objc = ctypes.CDLL(find_library('objc'))
    objc.sel_registerName.restype = ctypes.c_void_p
    objc.sel_registerName.argtypes = [ctypes.c_char_p]
    send = objc.objc_msgSend
    send.restype = ctypes.c_void_p
    send.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    view = send(window, objc.sel_registerName(b'contentView'))
    return send(view, objc.sel_registerName(b'layer'))


@pytest.mark.skipif(
    sys.platform != 'darwin', reason='takes the window\'s layer from AppKit')
def test_native_surface_loses_its_window_in_the_middle_of_a_frame(
        native: WindowVulkan) -> None:
    # What a phone does to an app that is not in front. The frame was begun
    # in an image of the window: it goes on in an image of the surface's
    # own, shown nowhere, and the window that comes back is drawn into
    # again.
    from kivy.graphics.opengl import (
        GL_COLOR_BUFFER_BIT, GL_NO_ERROR, GL_RGBA, GL_UNSIGNED_BYTE, glClear,
        glClearColor, glGetError, glReadPixels)
    storage = native._win
    surface = storage.surface
    handle = _layer_of(storage.get_native_handle())
    storage.make_current()
    try:
        glClearColor(1, 0, 0, 1)
        glClear(GL_COLOR_BUFFER_BIT)
        surface.set_window(0)
        assert not surface.has_window
        glClearColor(0, 1, 0, 1)
        glClear(GL_COLOR_BUFFER_BIT)
        assert tuple(glReadPixels(
            2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE)) == (0, 255, 0, 255)
        assert glGetError() == GL_NO_ERROR
        assert surface.present() is True
    finally:
        surface.set_window(handle)
    assert surface.has_window
    size, start, end = _clear_and_show(storage, (0, 0, 1, 1))
    assert size == tuple(storage.window_pixel_size)
    assert start == end == (0, 0, 255, 255)
    native.canvas.ask_update()
    turn(native)


def test_native_handle_and_metrics(native: WindowVulkan) -> None:
    win = native._win
    assert native.native_handle
    width, height = win.window_size
    pixel_width, pixel_height = win.window_pixel_size
    density = win.get_window_pixel_density()
    assert density >= 1
    assert (pixel_width, pixel_height) == (
        round(width * density), round(height * density))
    assert native._density == density
    assert native.get_system_theme() in ('light', 'dark', 'unknown')


def test_native_screenshot_is_what_the_window_shows(
        native: WindowVulkan, tmp_path: Path) -> None:
    # Saved by the first loader that can: every loader Kivy has is asked.
    from kivy.core.image import Image
    from kivy.graphics import Color, Rectangle
    instructions = [
        Color(1, 0, 0, 1), Rectangle(pos=(0, 0), size=native.size)]
    for instruction in instructions:
        native.canvas.add(instruction)
    try:
        turn(native)
        saved = native.screenshot(name=str(tmp_path / 'shot.png'))
        assert saved == str(tmp_path / 'shot0001.png')
        image = Image(saved, nocache=True, keep_data=True)
        assert image.size == tuple(int(value) for value in native.size)
        assert image.read_pixel(0, 0) == [1.0, 0.0, 0.0, 1.0]
    finally:
        for instruction in instructions:
            native.canvas.remove(instruction)
        native.canvas.ask_update()
        turn(native)


@desktop
def test_native_cursor_names(native: WindowVulkan) -> None:
    assert native.set_system_cursor('hand') is True
    assert native.set_system_cursor('no such cursor') is False
    assert native.set_system_cursor('arrow') is True


def test_clipboard_round_trip(window_vulkan: ModuleType) -> None:
    from kivy_vk.core.window import _window_vulkan as native
    from kivy_vk.core.clipboard.clipboard_vulkan import ClipboardVulkan

    # A clipboard of the test's own: what the user copied stays.
    native.clipboard_use_private(True)
    try:
        clipboard = ClipboardVulkan()
        assert clipboard.paste() == ''
        for text in ('Hello 1', 'kivy 😀 😁 🤣',
                     'two\nlines\tand é ü 日本語'):
            clipboard.copy(text)
            assert clipboard.paste() == text
    finally:
        native.clipboard_use_private(False)


# -----------------------------------------------------------------------------
# More than one window


def test_every_window_is_an_object_of_its_own(
        window_vulkan: ModuleType) -> None:
    cls = window_vulkan.WindowVulkan
    with mock.patch.object(window_vulkan.WindowBase, '__init__'), \
            mock.patch.object(
                window_vulkan, '_WindowVulkanStorage', FakeStorage):
        one, two = cls(), cls()
    assert one is not two
    assert one._win is not two._win
    assert one.key_map is not two.key_map


def test_touch_providers_do_not_share_their_touches(
        window_vulkan: ModuleType) -> None:
    one = window_vulkan.VulkanMotionEventProvider('vulkan', '')
    two = window_vulkan.VulkanMotionEventProvider('vulkan', '')
    one.q.appendleft(('fingerdown', 1, .5, .5, 1.))
    seen = []

    def note(etype: str, touch: MotionEvent) -> None:
        seen.append(etype)

    two.update(note)
    assert seen == []
    one.update(note)
    assert seen == ['begin']
    assert not two.touchmap


def _clear_and_show(
        storage: _WindowVulkanStorage, color: Sequence[float],
) -> tuple[tuple[int, int], tuple[int, ...], tuple[int, ...]]:
    # Fill the storage's surface with `color`; return what it then hands
    # to the display, as the colour of its first and last pixel.
    from kivy.graphics.opengl import (
        GL_COLOR_BUFFER_BIT, glClear, glClearColor)
    storage.make_current()
    # Asked for before the frame is begun: its image is then one that can
    # be read.
    storage.surface.capture_next_present()
    glClearColor(*color)
    glClear(GL_COLOR_BUFFER_BIT)
    storage.flip()
    shown = storage.surface.captured()
    if shown is None:
        pytest.skip('the swapchain cannot be read back here')
    width, height, pixels = shown
    return (width, height), tuple(pixels[:4]), tuple(pixels[-4:])


@pytest.fixture
def display(native: WindowVulkan) -> Iterator[ModuleType]:
    # The native window counted as shown by a display, though it is hidden;
    # the test makes up the refreshes. Gives the module that waits for them.
    from kivy_vk.core.window import _window_vulkan
    storage = native._win
    assert storage.frame_sync
    if not storage.test_event('framesync', a=1):
        pytest.skip('this platform cannot make up a refresh')
    _window_vulkan.wait_frame(0)
    yield _window_vulkan
    storage.test_event('framesync', a=0)
    _window_vulkan.wait_frame(0)


class WatchedDisplay:
    # The display of the windows, asked the way a frame source written in
    # Python is: the clock calls these methods, which a test can watch. The
    # display itself is asked without a call of Python.

    def __init__(self, source: FrameSource) -> None:
        self.source: FrameSource = source
        self.frames: list[tuple[float, float] | None] = []
        self.may_wait: bool = True

    @property
    def active(self) -> bool:
        return self.source.active

    def wait_frame(self, timeout: float) -> tuple[float, float] | None:
        assert self.may_wait, 'the loop must not stay in it'
        self.frames.append(self.source.wait_frame(timeout))
        return self.frames[-1]

    def take_frame(self) -> tuple[float, float] | None:
        return self.source.take_frame()

    def fileno(self) -> int:
        return self.source.fileno()

    def interrupt(self) -> None:
        self.source.interrupt()


def display_clock() -> ClockDisplay:
    # A clock of the default kind on the display of the windows, whichever
    # kind the application's own is (KIVY_CLOCK).
    from kivy.clock import Clock
    from kivy_vk.clock import ClockDisplay
    clock = ClockDisplay()
    clock.frame_source = Clock.frame_source
    return clock


def test_native_display_clocks_the_window_shown_or_not(
        native: WindowVulkan) -> None:
    # The window is hidden in a test run. It is still on a display, and that
    # display's refreshes are its frames: nothing sleeps towards maxfps.
    from kivy.clock import Clock
    from kivy_vk.core.window import _window_vulkan
    storage = native._win
    assert storage.frame_sync
    assert _window_vulkan.frame_sync_active()
    assert Clock.frame_source is not None and Clock.frame_source.active
    # The clock asks this one without a call of Python.
    from kivy_vk.clock import NativeFrameSource
    assert isinstance(Clock.frame_source, NativeFrameSource)

    _window_vulkan.wait_frame(1)        # one that had come already
    frames = [_window_vulkan.wait_frame(1) for _ in range(4)]
    if None in frames:
        pytest.skip('the display refreshes nothing (it sleeps)')
    rate = storage.get_refresh_rate()
    for (before, _), (timestamp, period) in zip(frames, frames[1:]):
        assert timestamp - before == pytest.approx(period, rel=.2)
        if rate:
            assert period == pytest.approx(1 / rate, rel=.2)

    clock = display_clock()
    clock.idle()            # the refreshes waited for above went by
    clock.idle()
    start = time.perf_counter()
    for _ in range(4):
        clock.idle()
        assert clock.frametime == pytest.approx(period, rel=.2)
    assert time.perf_counter() - start == pytest.approx(4 * period, rel=.3)


def test_native_display_is_asked_for_the_rate_the_clock_wants(
        native: WindowVulkan) -> None:
    # A clock that wants half the frames the display has refreshes. Where
    # the display can be asked (iOS, macOS) it tells that many: none comes
    # that goes by unused, with its turn taken late by a frame that takes
    # longer than a refresh to make.
    if sys.platform == 'android':
        pytest.skip('Android tells every refresh')
    from kivy.clock import Clock
    from kivy_vk.clock import ClockDisplay
    from kivy_vk.core.window import _window_vulkan
    rate = native._win.get_refresh_rate()
    _window_vulkan.wait_frame(1)        # one that had come already
    if not rate or not _window_vulkan.wait_frame(1):
        pytest.skip('the display refreshes nothing (it sleeps)')

    def told() -> list[tuple[float, float]]:
        # The first ones may still be of the rate before.
        for _ in range(4):
            _window_vulkan.wait_frame(1)
        frames = [_window_vulkan.wait_frame(1) for _ in range(4)]
        if None in frames:
            pytest.skip('the display refreshes nothing (it sleeps)')
        return frames

    clock = ClockDisplay()
    clock._max_fps = rate / 2
    try:
        clock.frame_source = Clock.frame_source
        frames = told()
        for (before, _), (timestamp, period) in zip(frames, frames[1:]):
            assert period == pytest.approx(2 / rate, rel=.2)
            assert timestamp - before == pytest.approx(2 / rate, rel=.2)
        clock.idle()
        for _ in range(3):
            clock.idle()
            assert clock.frametime == pytest.approx(2 / rate, rel=.2)
    finally:
        # What the application's clock wants.
        Clock.frame_source = Clock.frame_source
    if Clock._max_fps and Clock._max_fps < rate:
        return
    for _, period in told():
        assert period == pytest.approx(1 / rate, rel=.2)


def test_native_async_loop_is_clocked_by_the_display_too(
        native: WindowVulkan) -> None:
    # An async loop cannot stay in the wait for a refresh: its other tasks
    # have to run. The refreshes reach it through a file descriptor.
    import asyncio
    from kivy.clock import Clock
    from kivy_vk.core.window import _window_vulkan
    storage = native._win
    assert storage.frame_sync
    rate = storage.get_refresh_rate()
    if not _window_vulkan.wait_frame(1):
        pytest.skip('the display refreshes nothing (it sleeps)')
    turns = 0

    async def other() -> None:
        nonlocal turns
        while True:
            await asyncio.sleep(.001)
            turns += 1

    async def run(clock: ClockDisplay) -> tuple[list[float], float]:
        task = asyncio.ensure_future(other())
        await clock.async_idle()
        await clock.async_idle()
        start = time.perf_counter()
        dts = []
        for _ in range(6):
            await clock.async_idle()
            dts.append(clock.frametime)
        task.cancel()
        return dts, time.perf_counter() - start

    # The display itself, and then watched: no wait is asked of it.
    watched = WatchedDisplay(Clock.frame_source)
    watched.may_wait = False
    for source in (Clock.frame_source, watched):
        clock = display_clock()
        clock.frame_source = source
        turns = 0
        dts, took = asyncio.run(run(clock))
        period = 1 / rate if rate else dts[0]
        assert dts == [pytest.approx(period, rel=.2)] * 6
        assert took == pytest.approx(6 * period, rel=.3)
        # The other task ran all the while.
        assert turns > 6


def test_native_refreshes_through_a_file_descriptor(
        native: WindowVulkan, display: ModuleType) -> None:
    import select
    storage = native._win
    fd = display.frame_fileno()
    assert fd >= 0
    display.take_frame()

    def readable(timeout: float = 0) -> bool:
        return bool(select.select([fd], [], [], timeout)[0])

    assert not readable()
    assert display.take_frame() is None

    # A refresh: something to read, until it is taken.
    storage.test_event('frame', .25)
    assert readable(1)
    timestamp, period = display.take_frame()
    assert period == pytest.approx(.25)
    assert timestamp > 0
    assert not readable()
    assert display.take_frame() is None
    display.wait_frame(0)

    # An interrupt: something to read, and no refresh.
    display.interrupt_frame_wait()
    assert readable(1)
    assert display.take_frame() is None
    assert not readable()


def test_native_wait_for_a_refresh_can_be_interrupted(
        native: WindowVulkan, display: ModuleType) -> None:
    import threading
    storage = native._win

    # From another thread, while the wait goes on.
    timer = threading.Timer(.05, display.interrupt_frame_wait)
    timer.start()
    start = time.perf_counter()
    assert display.wait_frame(2) is None
    waited = time.perf_counter() - start
    timer.join()
    assert .03 < waited < 1

    # Before the wait: it is the next one that ends at once.
    display.interrupt_frame_wait()
    start = time.perf_counter()
    assert display.wait_frame(2) is None
    assert time.perf_counter() - start < .5

    # And only that one.
    storage.test_event('frame', .25, .05)
    assert display.wait_frame(2) is not None


def test_native_window_follows_its_display_whatever_vsync_says(
        native: WindowVulkan) -> None:
    # `vsync` is about handing a frame over to the display. The refreshes
    # clock the frames either way.
    from kivy.config import Config
    from kivy_vk.core.window._window_vulkan import _WindowVulkanStorage
    old = Config.get('graphics', 'vsync')
    Config.set('graphics', 'vsync', '0')
    second = _WindowVulkanStorage()
    try:
        second.setup_window(
            None, None, 200, 120, False, False, True, 'hidden')
        assert second.frame_sync
    finally:
        Config.set('graphics', 'vsync', old)
        second.teardown_window()
        native._win.make_current()
        native.canvas.ask_update()
        turn(native)


def test_native_wait_frame(native: WindowVulkan, display: ModuleType) -> None:
    storage = native._win
    assert display.frame_sync_active()

    # A refresh that has come already.
    storage.test_event('frame', .5)
    timestamp, period = display.wait_frame(2)
    assert period == pytest.approx(.5)
    assert timestamp > 0

    # One that comes while waiting.
    storage.test_event('frame', .25, .05)
    start = time.perf_counter()
    timestamp, period = display.wait_frame(2)
    waited = time.perf_counter() - start
    assert period == pytest.approx(.25)
    assert .03 < waited < 1

    # What the system queued meanwhile is in the window's queue after.
    made_up: Event = ('mousebuttondown', 12, 13, 1)
    if not storage.test_event('mousedown', 12, 13, 1):
        # A touch screen: a finger, where on the window as a part of it.
        width, height = storage.window_size
        storage.test_event('fingerdown', 12, 13)
        made_up = ('fingerdown', 0, 12 / width, 13 / height, 1.)
    storage.test_event('frame', .25, .02)
    assert display.wait_frame(2) is not None
    events = []
    event = storage.poll()
    while event is not False:
        events.append(event)
        event = storage.poll()
    assert made_up in events
    native._mouse_buttons_down.clear()

    # None comes: the timeout, and no more.
    start = time.perf_counter()
    assert display.wait_frame(.05) is None
    assert .04 < time.perf_counter() - start < 1


def test_native_refresh_while_a_frame_is_made_starts_the_next(
        native: WindowVulkan, display: ModuleType) -> None:
    storage = native._win

    # A frame, which is being made from here on.
    storage.test_event('frame', .25, .02)
    assert display.wait_frame(2) is not None
    # It takes longer than to the next refresh. That one is the start of
    # the next frame all the same, late: it is not waited for the refresh
    # after it.
    storage.test_event('frame', .25)
    start = time.perf_counter()
    told = display.wait_frame(2)
    assert told is not None and told[1] == pytest.approx(.25)
    assert time.perf_counter() - start < .2
    # Once: the next frame waits for a refresh of its own.
    start = time.perf_counter()
    assert display.wait_frame(.05) is None
    assert .04 < time.perf_counter() - start < 1

    # The same when the system's events were run in between.
    storage.test_event('frame', .25, .02)
    assert display.wait_frame(2) is not None
    storage.test_event('frame', .25)
    while storage.poll() is not False:
        pass
    start = time.perf_counter()
    assert display.wait_frame(2) is not None
    assert time.perf_counter() - start < .2

    # More than one went by while the frame was made: the next frame is
    # one frame, started from the last of them.
    storage.test_event('frame', .25, .02)
    assert display.wait_frame(2) is not None
    storage.test_event('frame', .25)
    storage.test_event('frame', .5)
    told = display.wait_frame(2)
    assert told is not None and told[1] == pytest.approx(.5)
    assert display.wait_frame(.05) is None


def test_native_refresh_while_a_frame_of_an_async_loop_is_made(
        native: WindowVulkan, display: ModuleType) -> None:
    import select
    storage = native._win
    fd = display.frame_fileno()
    assert fd >= 0
    display.take_frame()

    def readable(timeout: float = 0) -> bool:
        return bool(select.select([fd], [], [], timeout)[0])

    # A frame, which is being made from here on.
    storage.test_event('frame', .01)
    assert readable(1)
    assert display.take_frame() is not None
    # A refresh comes while it is: the start of the next frame, once.
    time.sleep(.02)
    storage.test_event('frame', .01)
    assert readable(1)
    assert display.take_frame() is not None
    assert not readable()
    assert display.take_frame() is None
    # And the one after it of the frame after.
    time.sleep(.02)
    storage.test_event('frame', .01)
    assert readable(1)
    assert display.take_frame() is not None
    display.wait_frame(0)


def test_native_clock_is_ticked_by_the_display(
        native: WindowVulkan, display: ModuleType) -> None:
    from kivy.clock import Clock
    storage = native._win
    source = Clock.frame_source
    assert source is not None and source.active
    clock = display_clock()
    clock._max_fps = 0.
    watched = clock.frame_source = WatchedDisplay(source)

    storage.test_event('frame', 1 / 60, .02)
    clock.idle()
    storage.test_event('frame', 1 / 60, .02)
    start = time.perf_counter()
    clock.idle()
    waited = time.perf_counter() - start
    frames = watched.frames
    assert len(frames) == 2 and None not in frames
    assert .01 < waited < 1
    # The time between the two frames on the display, not our own.
    assert clock.frametime == frames[1][0] - frames[0][0]


@desktop
def test_native_refresh_during_a_live_resize_draws_a_frame(
        native: WindowVulkan, display: ModuleType) -> None:
    from kivy.clock import Clock
    storage = native._win
    old_size = list(storage.window_size)
    seen = []

    def spy(action: str, *args: int) -> int:
        before = Clock.frames
        result = native._event_filter(action, *args)
        seen.append((action, Clock.frames - before))
        return result

    storage.set_event_filter(spy)
    try:
        storage.test_event('liveresize', 500, 300, a=1)
        turn(native)
    finally:
        storage.set_event_filter(native._event_filter)
        storage.resize_window(*old_size)
        native.canvas.ask_update()
        turn(native)
    # The system held the loop: both the new size and the refresh drew a
    # frame of their own from inside it.
    assert seen == [('windowresized', 1), ('displayframe', 1)]


def test_native_frames_are_not_waited_for_and_keep_what_they_draw(
        native: WindowVulkan) -> None:
    # A frame is handed to the GPU and the next one is recorded meanwhile,
    # with its own vertices, uniforms and texture upload; the texture of the
    # frame before is deleted while that frame may still be drawn. What is
    # shown in the end is the last frame's.
    from kivy.graphics import Color, Rectangle
    from kivy.graphics.texture import Texture
    surface = native._win.surface
    width, height = (int(v) for v in native.size)
    colors = [
        (255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 0), (0, 255, 255),
        (255, 0, 255), (255, 255, 255)]
    with native.canvas:
        color = Color(1, 1, 1, 1)
        rectangle = Rectangle(pos=(0, 0), size=(width, height))
    try:
        for rgb in colors:
            texture = Texture.create(size=(4, 4), colorfmt='rgb')
            texture.blit_buffer(
                bytes(rgb) * 16, colorfmt='rgb', bufferfmt='ubyte')
            rectangle.texture = texture
            del texture
            if rgb is colors[-1]:
                surface.capture_next_present()
            native.canvas.ask_update()
            turn(native, 1)
        shown = surface.captured()
        if shown is None:
            pytest.skip('the swapchain cannot be read back here')
        shown_width, shown_height, pixels = shown
        middle = ((shown_height // 2) * shown_width + shown_width // 2) * 4
        for offset in (0, middle, len(pixels) - 4):
            assert tuple(pixels[offset:offset + 3]) == colors[-1]
    finally:
        native.canvas.remove(color)
        native.canvas.remove(rectangle)
        native.canvas.ask_update()
        turn(native)


@pytest.fixture
def without_vsync(native: WindowVulkan) -> Iterator[WindowVulkan]:
    # The native window, with frames that do not wait for the display.
    surface = native._win.surface
    surface.set_vsync(False)
    try:
        yield native
    finally:
        surface.set_vsync(True)
        native.canvas.ask_update()
        turn(native)


def test_native_frame_without_vsync_is_shown_the_right_way_up(
        without_vsync: WindowVulkan) -> None:
    # Where the display keeps its images (a Mac's), such a frame is drawn
    # into the surface's own image and copied into the display's: every
    # pixel, and GL's first row last.
    test_native_presents_the_frame_the_right_way_up(without_vsync)


def test_native_frames_without_vsync_keep_what_they_draw(
        without_vsync: WindowVulkan) -> None:
    # Frames that come sooner than the display can take them are drawn and
    # not shown. The one that is shown in the end is the last one.
    test_native_frames_are_not_waited_for_and_keep_what_they_draw(
        without_vsync)


def test_native_frames_without_vsync_are_not_waited_for_by_the_display(
        without_vsync: WindowVulkan) -> None:
    # A Mac's display has three images and keeps the ones it is handed until
    # its next refresh: frames drawn into them come two to a refresh, vsync
    # or not. Drawn into the surface's own image they come as they are made,
    # every one of them drawn.
    if sys.platform != 'darwin':
        pytest.skip('a display that is not waited for without vsync')
    from kivy.graphics.opengl import (
        GL_COLOR_BUFFER_BIT, glClear, glClearColor)
    storage = without_vsync._win
    surface = storage.surface
    rate = storage.get_refresh_rate() or 60.
    storage.make_current()

    def frame() -> None:
        glClearColor(0, 0, 1, 1)
        glClear(GL_COLOR_BUFFER_BIT)
        storage.flip()

    for _ in range(4):      # the swapchain without vsync, and its first frames
        frame()
    frames = 60
    passes = surface.passes_opened()
    loaded, stored = surface.planes()
    start = time.perf_counter()
    for _ in range(frames):
        frame()
    taken = time.perf_counter() - start
    # Twice as fast as two to a refresh is far from what the display allows,
    # and far from what a frame that clears takes.
    assert taken < frames / (2 * rate) / 2
    assert surface.passes_opened() - passes == frames
    assert surface.planes() == (loaded, stored + frames)


def test_native_frame_left_unshown_without_vsync_is_shown_later(
        without_vsync: WindowVulkan) -> None:
    # A frame that comes sooner than the display can take it is not shown.
    # It is the last one until another is drawn, and the screen gets it as
    # soon as the display can take it: the window asks at every refresh.
    if sys.platform != 'darwin':
        pytest.skip('a display that is not waited for without vsync')
    from kivy.graphics.opengl import (
        GL_COLOR_BUFFER_BIT, glClear, glClearColor)
    storage = without_vsync._win
    surface = storage.surface
    rate = storage.get_refresh_rate() or 60.
    storage.make_current()

    def frame(color: Sequence[float]) -> None:
        glClearColor(*color)
        glClear(GL_COLOR_BUFFER_BIT)
        storage.flip()

    for _ in range(4):      # the swapchain without vsync, and its first frames
        frame((0, 0, 1, 1))
    time.sleep(2 / rate)
    frame((0, 0, 1, 1))     # handed over
    frame((0, 1, 0, 1))     # too soon after it: drawn, and not shown
    assert not storage.show_unshown()       # still too soon
    time.sleep(2 / rate)
    surface.capture_next_present()
    assert storage.show_unshown()
    shown = surface.captured()
    if shown is None:
        pytest.skip('the swapchain cannot be read back here')
    width, height, pixels = shown
    assert tuple(pixels[:4]) == (0, 255, 0, 255)
    assert tuple(pixels[-4:]) == (0, 255, 0, 255)
    # Shown once: there is nothing left to show.
    time.sleep(2 / rate)
    assert not storage.show_unshown()


def test_native_frame_drawn_before_vsync_is_turned_on_is_shown(
        without_vsync: WindowVulkan) -> None:
    # A frame that was left unshown is in the surface's own image. With
    # vsync turned on the display's images are its alone again: the one this
    # frame goes to is still one it can be copied into.
    if sys.platform != 'darwin':
        pytest.skip('a display that is not waited for without vsync')
    from kivy.graphics.opengl import (
        GL_COLOR_BUFFER_BIT, glClear, glClearColor)
    storage = without_vsync._win
    surface = storage.surface
    rate = storage.get_refresh_rate() or 60.
    storage.make_current()

    def frame(color: Sequence[float]) -> None:
        glClearColor(*color)
        glClear(GL_COLOR_BUFFER_BIT)
        storage.flip()

    for _ in range(4):
        frame((0, 0, 1, 1))
    time.sleep(2 / rate)
    frame((0, 0, 1, 1))
    frame((1, 0, 0, 1))     # drawn, and not shown
    surface.set_vsync(True)
    time.sleep(2 / rate)
    surface.capture_next_present()
    assert storage.show_unshown()
    shown = surface.captured()
    if shown is None:
        pytest.skip('the swapchain cannot be read back here')
    width, height, pixels = shown
    assert tuple(pixels[:4]) == (255, 0, 0, 255)
    assert tuple(pixels[-4:]) == (255, 0, 0, 255)
    # And the frames after it are drawn into the display's images again.
    assert _clear_and_show(storage, (0, 1, 0, 1))[1] == (0, 255, 0, 255)


def test_native_frames_are_whole_after_the_swapchain_is_replaced(
        native: WindowVulkan) -> None:
    # Replacing the swapchain, at another size or at the same, leaves the
    # frames whole. (MoltenVK 1.3.0 can leave the window's layer with
    # drawables of one pixel; that needs a frame the display never took, which
    # this does not produce by itself. The whole test suite in one run does.)
    storage = native._win
    red = (1, 0, 0, 1)
    old_size = list(storage.window_size)
    try:
        for width, height in ((320, 200), (320, 200)):
            for _ in range(3):
                _clear_and_show(storage, red)
            # The same size again replaces the swapchain too.
            storage.resize_window(width, height)
            size, start, end = _clear_and_show(storage, red)
            assert size == tuple(storage.window_pixel_size)
            assert start == end == (255, 0, 0, 255)
    finally:
        storage.resize_window(*old_size)
        native.canvas.ask_update()
        turn(native)


@desktop
def test_two_native_windows_keep_their_events_and_frames_apart(
        native: WindowVulkan) -> None:
    from kivy_vk.core.window._window_vulkan import _WindowVulkanStorage
    first = native._win
    turn(native)

    second = _WindowVulkanStorage()
    second.setup_window(
        None, None, 200, 120, False, False, True, 'hidden')
    try:
        assert list(second.window_size) == [200, 120]
        assert second.get_native_handle() != first.get_native_handle()

        # An event is read by the window it happened in, whichever window
        # runs the pump.
        if not second.test_event('mousedown', 20, 21, 3):
            pytest.skip('this platform cannot make up a mouse event')
        first.test_event('mousedown', 10, 11, 1)
        first.test_event('close')

        def drain(storage: _WindowVulkanStorage) -> list[Event]:
            events = []
            event = storage.poll()
            while event is not False:
                if event and event[0] in ('mousebuttondown', 'windowclose'):
                    events.append(event)
                event = storage.poll()
            return events

        assert drain(first) == [
            ('mousebuttondown', 10, 11, 1), ('windowclose', )]
        assert drain(second) == [('mousebuttondown', 20, 21, 3)]
        native._mouse_buttons_down.clear()

        # Each window shows what was drawn into it, in any order.
        red, blue = (1, 0, 0, 1), (0, 0, 1, 1)
        size, start, end = _clear_and_show(second, blue)
        assert (size, start, end) == (
            tuple(second.window_pixel_size), (0, 0, 255, 255),
            (0, 0, 255, 255))
        size, start, end = _clear_and_show(first, red)
        assert (size, start, end) == (
            tuple(first.window_pixel_size), (255, 0, 0, 255),
            (255, 0, 0, 255))
        size, start, end = _clear_and_show(second, blue)
        assert start == end == (0, 0, 255, 255)

        # A size is a window's own.
        second.resize_window(240, 100)
        assert list(second.window_size) == [240, 100]
        assert tuple(second.surface.size) == tuple(second.window_pixel_size)
        assert tuple(first.surface.size) == tuple(first.window_pixel_size)
    finally:
        second.teardown_window()
        first.make_current()
        native.canvas.ask_update()
        turn(native)


@desktop
def test_two_kivy_windows_side_by_side(
        window: WindowVulkan, window_vulkan: ModuleType) -> None:
    # A second WindowVulkan, whole: its own storage, canvas and events.
    #
    # Stock Kivy's EventLoop knows one window, so this second one is not
    # given to it: the test turns it by hand, which is what a loop of its own
    # would do.
    from kivy.graphics import Color, Rectangle
    from kivy.graphics.opengl import (
        GL_RGBA, GL_UNSIGNED_BYTE, glReadPixels)

    first = window
    listeners = list(EventLoop.event_listeners)
    providers = list(EventLoop.input_providers)
    try:
        with mock.patch.dict(
                'os.environ', {'KCFG_GRAPHICS_WINDOW_STATE': 'hidden'}), \
                mock.patch.object(
                    window_vulkan.Config, 'get',
                    side_effect=_hidden_config(window_vulkan.Config.get)):
            second = window_vulkan.WindowVulkan(width=180, height=90)
    finally:
        # Kivy's base gave the loop to the newest window: give it back.
        EventLoop.window = first
        EventLoop.event_listeners[:] = listeners
        EventLoop.input_providers[:] = providers

    try:
        assert second is not first
        assert second._win is not first._win
        assert second.canvas is not first.canvas
        assert tuple(second.system_size) == (180, 90)
        assert tuple(first.system_size) != (180, 90)

        with second.canvas:
            Color(0, 0, 1, 1)
            Rectangle(pos=(0, 0), size=second.size)
        with first.canvas:
            marks = [Color(1, 0, 0, 1), Rectangle(pos=(0, 0), size=(8, 8))]

        def pixel(target: WindowVulkan) -> tuple[int, ...]:
            target.dispatch('on_draw')
            return tuple(glReadPixels(2, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE))

        # Drawn in turn, each into its own surface. A window's picture is
        # read only when that was asked for before its frame.
        readable = [
            target._win.surface.set_readable(True)
            for target in (first, second)]
        assert pixel(second) == (0, 0, 255, 255)
        assert pixel(first) == (255, 0, 0, 255)
        assert pixel(second) == (0, 0, 255, 255)
        second.dispatch('on_flip')
        first.dispatch('on_flip')
        for target, was in zip((first, second), readable):
            target._win.surface.set_readable(was)

        # An event of the second window is the second window's.
        seen = []

        def note(
                window: WindowVulkan, x: float, y: float, button: str,
                modifiers: list[str]) -> None:
            seen.append((x, y, button))

        second.bind(on_mouse_down=note)
        second._win.push('mousebuttondown', 5, 6, 1)
        second._win.push('mousebuttonup', 5, 6, 1)
        second.mainloop()
        first.mainloop()
        assert seen == [(5, 6, 'left')]
        assert first.recorder.named('on_mouse_down') == []
    finally:
        for mark in marks:
            first.canvas.remove(mark)
        second.close()
        first.canvas.ask_update()
        turn(first)
    # Closing one window leaves the other drawing.
    assert first.initialized
    first.dispatch('on_draw')


def _hidden_config(get: Callable[..., str]) -> Callable[..., str]:
    # Config.get, but with a window that is not shown.
    def hidden_get(
            section: str, option: str, *args: Any, **kwargs: Any) -> str:
        if (section, option) == ('graphics', 'window_state'):
            return 'hidden'
        return get(section, option, *args, **kwargs)
    return hidden_get
