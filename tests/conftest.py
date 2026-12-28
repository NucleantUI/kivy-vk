from __future__ import annotations

import os
import sys
from pathlib import Path
from types import ModuleType

# Before Kivy is imported: it reads these when it is.
# - Its settings and logs stay in this checkout, not in the user's own.
# - The window of the tests is not shown.
os.environ.setdefault(
    'KIVY_HOME', str(Path(__file__).resolve().parent.parent / '.kivy'))
os.environ.setdefault('KIVY_NO_ARGS', '1')
os.environ.setdefault('KCFG_GRAPHICS_WINDOW_STATE', 'hidden')



def open_wheel_frameworks() -> None:
    # iOS, in a test app that no project made for the wheel: nothing took
    # the frameworks of the wheel's .frameworks into the app's Frameworks,
    # where the extensions linked against them look. Opened from where the
    # wheel put them, so that they are open already.
    import ctypes
    from importlib.util import find_spec

    spec = find_spec('kivy_vk')
    if spec is None or spec.origin is None:
        return
    frameworks = Path(spec.origin).parent.parent / '.frameworks'
    simulator = sys.implementation._multiarch.endswith('simulator')
    for framework in frameworks.glob('*.xcframework/*/*.framework'):
        if framework.parent.name.endswith('-simulator') == simulator:
            ctypes.CDLL(str(framework / framework.stem))


if sys.platform == 'ios':
    open_wheel_frameworks()



def ios_module() -> ModuleType:
    # The module named ios that Kivy's metrics ask on iOS. The project that
    # makes an app puts one beside the packages; a test app has none.
    module = ModuleType('ios')

    def get_scale() -> float:
        from kivy.core.window import Window
        return Window._win.get_window_pixel_density()

    def get_dpi() -> float:
        return 163. * get_scale()

    module.get_scale = get_scale
    module.get_dpi = get_dpi
    return module


# What the launcher of an app for a phone says, and a test app does not:
# Kivy knows from it what it runs on.
if sys.platform in ('ios', 'android'):
    os.environ.setdefault('KIVY_BUILD', sys.platform)
if sys.platform == 'ios':
    sys.modules.setdefault('ios', ios_module())

# Before anything else of Kivy: it hands Kivy the window, the text, the
# images and the clock.
import kivy_vk  # noqa: E402, F401
