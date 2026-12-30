# Vulkan GL backend tests
# =======================
#
# The OpenGL ES 2 calls Kivy makes, implemented on Vulkan (``kivy_vk/vkgl``),
# checked the way Kivy uses them: through the function table, with Kivy's
# default shader, drawing into an offscreen surface and reading the pixels
# back.
#
# They need a Vulkan device::
#
#     uv run pytest tests/test_vulkan_gl.py
#
# Where there is no GPU the device is SwiftShader, Vulkan on the CPU
# (``uv run tools/build_vulkan_dependencies.py --only swiftshader`` builds
# it)::
#
#     KIVY_VULKAN_DRIVER=swiftshader uv run pytest

from __future__ import annotations

import os
import struct
import subprocess
import sys
from typing import TYPE_CHECKING

import pytest

from kivy.graphics import opengl as gl

from kivy_vk.graphics import cgl_vulkan
from kivy_vk.graphics.vulkan_backend import vulkan_context

if TYPE_CHECKING:
    from collections.abc import Callable, Iterator, Sequence

# Constants kivy.graphics.opengl doesn't export.
GL_BGRA = 0x80E1
GL_DEPTH24_STENCIL8_OES = 0x88F0
GL_DEPTH_STENCIL_ATTACHMENT = 0x821A

RED = (255, 0, 0, 255)
GREEN = (0, 255, 0, 255)
BLUE = (0, 0, 255, 255)
WHITE = (255, 255, 255, 255)
BLACK = (0, 0, 0, 255)

# Kivy's default shader (kivy/data/glsl/default.vs and .fs, with their
# headers), as Kivy hands it to glShaderSource.
KIVY_VERTEX = b'''
#ifdef GL_ES
    precision highp float;
#endif

/* Outputs to the fragment shader */
varying vec4 frag_color;
varying vec2 tex_coord0;

/* vertex attributes */
attribute vec2     vPosition;
attribute vec2     vTexCoords0;

/* uniform variables */
uniform mat4       modelview_mat;
uniform mat4       projection_mat;
uniform vec4       color;
uniform float      opacity;
void main (void) {
  frag_color = color * vec4(1.0, 1.0, 1.0, opacity);
  tex_coord0 = vTexCoords0;
  gl_Position = projection_mat * modelview_mat * vec4(vPosition.xy, 0.0, 1.0);
}
'''

KIVY_FRAGMENT = b'''
#ifdef GL_ES
    precision highp float;
#endif

/* Outputs from the vertex shader */
varying vec4 frag_color;
varying vec2 tex_coord0;

/* uniform texture samplers */
uniform sampler2D texture0;

uniform mat4 frag_modelview_mat;
void main (void){
    gl_FragColor = frag_color * texture2D(texture0, tex_coord0);
}
'''


# Red in the 16 rows at the bottom, green where a row up is one more.
ROWS_FRAGMENT = b'''
#extension GL_OES_standard_derivatives : enable
#ifdef GL_ES
    precision highp float;
#endif
varying vec4 frag_color;
varying vec2 tex_coord0;
uniform sampler2D texture0;
void main (void){
    float up = dFdy(gl_FragCoord.y);
    gl_FragColor = vec4(
        gl_FragCoord.y < 16.0 ? 1.0 : 0.0, up > 0.5 ? 1.0 : 0.0, 0.0, 1.0);
}
'''


def floats(*values: float) -> bytes:
    return struct.pack('{}f'.format(len(values)), *values)


class KivyLikeClient:
    # Kivy's side of the table: a surface, and the calls Kivy's graphics
    # code makes to draw into it.

    surface: vulkan_context.VulkanSurface

    def __init__(self, width: int = 64, height: int = 64) -> None:
        self.width: int = width
        self.height: int = height
        self.surface = vulkan_context.VulkanSurface(width, height)
        self.surface.make_current()
        self.reset_state()

    def close(self) -> None:
        gl.glUseProgram(0)
        self.surface.destroy()

    def reset_state(self) -> None:
        # One context serves every test: put back what a test may change.
        gl.glBindFramebuffer(gl.GL_FRAMEBUFFER, 0)
        gl.glViewport(0, 0, self.width, self.height)
        for cap in (gl.GL_BLEND, gl.GL_SCISSOR_TEST, gl.GL_STENCIL_TEST,
                    gl.GL_DEPTH_TEST, gl.GL_CULL_FACE):
            gl.glDisable(cap)
        gl.glColorMask(1, 1, 1, 1)
        gl.glStencilMask(0xFF)
        gl.glStencilFunc(gl.GL_ALWAYS, 0, 0xFF)
        gl.glStencilOp(gl.GL_KEEP, gl.GL_KEEP, gl.GL_KEEP)
        gl.glPixelStorei(gl.GL_UNPACK_ALIGNMENT, 4)
        gl.glPixelStorei(gl.GL_PACK_ALIGNMENT, 4)
        gl.glActiveTexture(gl.GL_TEXTURE0)
        while gl.glGetError() != gl.GL_NO_ERROR:
            pass

    @property
    def error(self) -> int:
        return gl.glGetError()

    def compile(self, kind: int, source: bytes, expect: bool = True) -> int:
        shader = gl.glCreateShader(kind)
        gl.glShaderSource(shader, source)
        gl.glCompileShader(shader)
        if expect:
            assert gl.glGetShaderiv(shader, gl.GL_COMPILE_STATUS) == 1, \
                gl.glGetShaderInfoLog(shader, 4096)
        return shader

    def kivy_program(
            self, vertex: bytes = KIVY_VERTEX,
            fragment: bytes = KIVY_FRAGMENT) -> int:
        # Kivy's default program, linked and in use.
        program = gl.glCreateProgram()
        gl.glAttachShader(program, self.compile(gl.GL_VERTEX_SHADER, vertex))
        gl.glAttachShader(
            program, self.compile(gl.GL_FRAGMENT_SHADER, fragment))
        gl.glLinkProgram(program)
        assert gl.glGetProgramiv(program, gl.GL_LINK_STATUS) == 1, \
            gl.glGetProgramInfoLog(program, 4096)
        gl.glUseProgram(program)
        return program

    def setup_projection(
            self, program: int, color: Sequence[float] = (1, 1, 1, 1),
            width: int | None = None, height: int | None = None) -> None:
        # Kivy's 2D setup: pixel coordinates, origin bottom-left.
        w = float(width or self.width)
        h = float(height or self.height)
        projection = floats(
            2 / w, 0, 0, 0, 0, 2 / h, 0, 0, 0, 0, -1, 0, -1, -1, 0, 1)
        identity = floats(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1)
        location = gl.glGetUniformLocation
        gl.glUniformMatrix4fv(
            location(program, b'projection_mat'), 1, 0, projection)
        gl.glUniformMatrix4fv(
            location(program, b'modelview_mat'), 1, 0, identity)
        gl.glUniform4f(location(program, b'color'), *color)
        gl.glUniform1f(location(program, b'opacity'), 1)
        gl.glUniform1i(location(program, b'texture0'), 0)

    def texture(
            self, width: int, height: int, pixels: Sequence[int],
            filter: int = gl.GL_NEAREST) -> int:
        # A texture of `pixels` (RGBA rows, first row first) bound to unit
        #         0.
        name = gl.glGenTextures(1)[0]
        gl.glActiveTexture(gl.GL_TEXTURE0)
        gl.glBindTexture(gl.GL_TEXTURE_2D, name)
        for pname, value in (
                (gl.GL_TEXTURE_MIN_FILTER, filter),
                (gl.GL_TEXTURE_MAG_FILTER, filter),
                (gl.GL_TEXTURE_WRAP_S, gl.GL_CLAMP_TO_EDGE),
                (gl.GL_TEXTURE_WRAP_T, gl.GL_CLAMP_TO_EDGE)):
            gl.glTexParameteri(gl.GL_TEXTURE_2D, pname, value)
        gl.glTexImage2D(
            gl.GL_TEXTURE_2D, 0, gl.GL_RGBA, width, height, 0, gl.GL_RGBA,
            gl.GL_UNSIGNED_BYTE, bytes(pixels))
        return name

    def rectangle(
            self, program: int, x: float, y: float, width: float,
            height: float, mode: int = gl.GL_TRIANGLES,
            indices: Sequence[int] = (0, 1, 2, 2, 3, 0)) -> None:
        # Kivy's Rectangle: four (x, y, u, v) vertices in one VBO, drawn
        #         with unsigned short indices.
        vertices = floats(
            x, y, 0, 0,
            x + width, y, 1, 0,
            x + width, y + height, 1, 1,
            x, y + height, 0, 1)
        index_data = struct.pack('{}H'.format(len(indices)), *indices)
        vbo, ibo = gl.glGenBuffers(2)
        gl.glBindBuffer(gl.GL_ARRAY_BUFFER, vbo)
        gl.glBufferData(
            gl.GL_ARRAY_BUFFER, len(vertices), vertices, gl.GL_STREAM_DRAW)
        gl.glBindBuffer(gl.GL_ELEMENT_ARRAY_BUFFER, ibo)
        gl.glBufferData(
            gl.GL_ELEMENT_ARRAY_BUFFER, len(index_data), index_data,
            gl.GL_STREAM_DRAW)
        position = gl.glGetAttribLocation(program, b'vPosition')
        tex_coords = gl.glGetAttribLocation(program, b'vTexCoords0')
        gl.glEnableVertexAttribArray(position)
        gl.glEnableVertexAttribArray(tex_coords)
        gl.glVertexAttribPointer(position, 2, gl.GL_FLOAT, 0, 16, 0)
        gl.glVertexAttribPointer(tex_coords, 2, gl.GL_FLOAT, 0, 16, 8)
        gl.glDrawElements(mode, len(indices), gl.GL_UNSIGNED_SHORT, 0)
        gl.glDeleteBuffers(2, struct.pack('2I', vbo, ibo))

    def read(self) -> Callable[[int, int], tuple[int, ...]]:
        # glReadPixels of the whole framebuffer: `pixel(x, y)` with row 0
        #         the bottom.
        data = gl.glReadPixels(
            0, 0, self.width, self.height, gl.GL_RGBA, gl.GL_UNSIGNED_BYTE)
        width = self.width

        def pixel(x: int, y: int) -> tuple[int, ...]:
            offset = (y * width + x) * 4
            return tuple(data[offset:offset + 4])
        return pixel

    def clear(self, r: float, g: float, b: float, a: float) -> None:
        gl.glClearColor(r, g, b, a)
        gl.glClear(gl.GL_COLOR_BUFFER_BIT | gl.GL_STENCIL_BUFFER_BIT)


@pytest.fixture(scope='module', autouse=True)
def vulkan_backend() -> None:
    # What the window does when it is made (WindowVulkan.initialize_gl):
    # Kivy's GL function table is pointed at the Vulkan layer.
    cgl_vulkan.init_backend()


@pytest.fixture
def kivy() -> Iterator[KivyLikeClient]:
    client = KivyLikeClient()
    yield client
    client.close()


def test_the_driver_asked_for_is_the_one_that_draws() -> None:
    driver = os.environ.get('KIVY_VULKAN_DRIVER', '')
    name = vulkan_context.device_name()
    assert name
    if driver == 'swiftshader':
        assert 'SwiftShader' in name, name
    elif driver == '' and sys.platform != 'android':
        # The platform's own. (Android's is whatever the system has: on an
        # emulator without a GPU that is SwiftShader too.)
        assert 'SwiftShader' not in name, name


@pytest.mark.skipif(
    sys.platform in ('ios', 'android'),
    reason='an app there starts no process')
@pytest.mark.parametrize('driver, reason', [
    ('/no/such/driver', 'the Vulkan driver could not be opened'),
    # A library, and not a Vulkan driver.
    (vulkan_context.__file__, 'not a Vulkan driver'),
])
def test_a_driver_that_cannot_be_used_is_an_error(
        driver: str, reason: str) -> None:
    # The driver is the process's: asked for in one of its own. No other
    # driver is tried in its place.
    code = (
        'from kivy_vk.graphics.vulkan_backend import vulkan_context\n'
        'try:\n'
        '    vulkan_context.init()\n'
        'except RuntimeError as error:\n'
        '    print("refused:", error)\n'
        'else:\n'
        '    print("drawing with", vulkan_context.device_name())\n')
    result = subprocess.run(
        [sys.executable, '-c', code], capture_output=True, text=True,
        env=dict(os.environ, KIVY_VULKAN_DRIVER=driver,
                 KIVY_NO_ARGS='1', KIVY_NO_CONSOLELOG='1',
                 # Where this process found kivy_vk.
                 PYTHONPATH=os.pathsep.join(sys.path)))
    assert 'refused: Vulkan: could not initialize: ' + reason \
        in result.stdout, result.stdout + result.stderr


def test_clear_fills_framebuffer_zero(kivy: KivyLikeClient) -> None:
    kivy.clear(1, 0, 0, 1)
    pixel = kivy.read()
    assert all(pixel(x, y) == RED for x in range(64) for y in range(64))
    assert kivy.error == gl.GL_NO_ERROR


def test_scissored_clear_counts_rows_from_the_bottom(
        kivy: KivyLikeClient) -> None:
    kivy.clear(0, 0, 0, 1)
    gl.glEnable(gl.GL_SCISSOR_TEST)
    gl.glScissor(0, 0, 64, 16)
    gl.glClearColor(0, 1, 0, 1)
    gl.glClear(gl.GL_COLOR_BUFFER_BIT)
    gl.glDisable(gl.GL_SCISSOR_TEST)
    pixel = kivy.read()
    # GL's scissor y is from the bottom, and so is glReadPixels' row 0.
    assert pixel(10, 5) == GREEN
    assert pixel(10, 40) == BLACK


def test_kivy_default_shader_links_with_kivys_names(
        kivy: KivyLikeClient) -> None:
    program = kivy.kivy_program()
    assert gl.glGetAttribLocation(program, b'vPosition') >= 0
    assert gl.glGetAttribLocation(program, b'vTexCoords0') >= 0
    for name in (b'modelview_mat', b'projection_mat', b'color', b'opacity',
                 b'texture0', b'frag_modelview_mat'):
        assert gl.glGetUniformLocation(program, name) >= 0, name
    assert gl.glGetUniformLocation(program, b'missing') == -1
    assert kivy.error == gl.GL_NO_ERROR


def test_rectangle_draws_where_kivy_puts_it(kivy: KivyLikeClient) -> None:
    kivy.clear(0, 0, 0, 1)
    program = kivy.kivy_program()
    kivy.setup_projection(program, color=(0, 0, 1, 1))
    kivy.texture(1, 1, [255, 255, 255, 255])
    # Bottom-left quarter, in Kivy's coordinates.
    kivy.rectangle(program, 0, 0, 32, 32)
    pixel = kivy.read()
    assert kivy.error == gl.GL_NO_ERROR
    assert pixel(10, 10) == BLUE
    assert pixel(50, 50) == BLACK
    assert pixel(10, 50) == BLACK


def test_texture_row_zero_is_sampled_at_the_bottom(
        kivy: KivyLikeClient) -> None:
    program = kivy.kivy_program()
    kivy.setup_projection(program)
    # Row 0 (first uploaded) red/green, row 1 blue/white.
    kivy.texture(2, 2, [
        255, 0, 0, 255, 0, 255, 0, 255,
        0, 0, 255, 255, 255, 255, 255, 255])
    kivy.rectangle(program, 0, 0, 64, 64)
    pixel = kivy.read()
    assert pixel(10, 10) == RED
    assert pixel(50, 10) == GREEN
    assert pixel(10, 50) == BLUE
    assert pixel(50, 50) == WHITE


def test_minification_without_mipmaps_uses_the_min_filter(
        kivy: KivyLikeClient) -> None:
    # A texture shrunk with no mipmaps samples level 0 with MIN_FILTER:
    # nearest picks texels, even when MAG_FILTER is linear.
    program = kivy.kivy_program()
    kivy.setup_projection(program)
    # A 1-texel checker, 64x64, drawn at 8x8: every pixel lands between
    # texels, where linear would mix black and white into grey.
    checker = []
    for y in range(64):
        for x in range(64):
            checker += [255, 255, 255, 255] if (x + y) % 2 else [0, 0, 0, 255]
    kivy.texture(64, 64, checker, filter=gl.GL_NEAREST)
    gl.glTexParameteri(
        gl.GL_TEXTURE_2D, gl.GL_TEXTURE_MAG_FILTER, gl.GL_LINEAR)
    kivy.rectangle(program, 0, 0, 8, 8)
    pixel = kivy.read()
    for y in range(8):
        for x in range(8):
            assert pixel(x, y) in (BLACK, WHITE), (x, y)
    assert kivy.error == gl.GL_NO_ERROR


def test_rgb_luminance_and_bgra_uploads_become_rgba() -> None:
    kivy = KivyLikeClient(4, 4)
    try:
        program = kivy.kivy_program()
        kivy.setup_projection(program)
        name = gl.glGenTextures(1)[0]
        gl.glBindTexture(gl.GL_TEXTURE_2D, name)
        gl.glTexParameteri(
            gl.GL_TEXTURE_2D, gl.GL_TEXTURE_MIN_FILTER, gl.GL_NEAREST)
        gl.glTexParameteri(
            gl.GL_TEXTURE_2D, gl.GL_TEXTURE_MAG_FILTER, gl.GL_NEAREST)
        gl.glPixelStorei(gl.GL_UNPACK_ALIGNMENT, 1)

        gl.glTexImage2D(
            gl.GL_TEXTURE_2D, 0, gl.GL_RGB, 1, 1, 0, gl.GL_RGB,
            gl.GL_UNSIGNED_BYTE, bytes([10, 20, 30]))
        kivy.rectangle(program, 0, 0, 4, 4)
        assert kivy.read()(1, 1) == (10, 20, 30, 255)

        gl.glTexImage2D(
            gl.GL_TEXTURE_2D, 0, gl.GL_LUMINANCE, 1, 1, 0, gl.GL_LUMINANCE,
            gl.GL_UNSIGNED_BYTE, bytes([77]))
        kivy.rectangle(program, 0, 0, 4, 4)
        assert kivy.read()(1, 1) == (77, 77, 77, 255)

        gl.glTexImage2D(
            gl.GL_TEXTURE_2D, 0, gl.GL_RGBA, 1, 1, 0, GL_BGRA,
            gl.GL_UNSIGNED_BYTE, bytes([1, 2, 3, 255]))
        kivy.rectangle(program, 0, 0, 4, 4)
        assert kivy.read()(1, 1) == (3, 2, 1, 255)
        assert kivy.error == gl.GL_NO_ERROR
    finally:
        kivy.close()


def test_triangle_fan_and_line_loop_draw(kivy: KivyLikeClient) -> None:
    kivy.clear(0, 0, 0, 1)
    program = kivy.kivy_program()
    kivy.setup_projection(program, color=(0, 1, 0, 1))
    kivy.texture(1, 1, [255, 255, 255, 255])
    # Kivy's Mesh(mode='triangle_fan').
    kivy.rectangle(
        program, 0, 0, 32, 32, mode=gl.GL_TRIANGLE_FAN, indices=(0, 1, 2, 3))
    # And a line loop around the top-right quarter.
    kivy.rectangle(
        program, 40.5, 40.5, 16, 16, mode=gl.GL_LINE_LOOP,
        indices=(0, 1, 2, 3))
    pixel = kivy.read()
    assert kivy.error == gl.GL_NO_ERROR
    assert pixel(10, 20) == GREEN
    assert pixel(20, 10) == GREEN
    assert pixel(40, 48) == GREEN
    assert pixel(48, 48) == BLACK


def test_blending_mixes_like_kivy(kivy: KivyLikeClient) -> None:
    kivy.clear(0, 0, 1, 1)
    program = kivy.kivy_program()
    gl.glEnable(gl.GL_BLEND)
    gl.glBlendFunc(gl.GL_SRC_ALPHA, gl.GL_ONE_MINUS_SRC_ALPHA)
    kivy.setup_projection(program, color=(1, 0, 0, 0.5))
    kivy.texture(1, 1, [255, 255, 255, 255])
    kivy.rectangle(program, 0, 0, 64, 64)
    r, g, b, _ = kivy.read()(32, 32)
    assert abs(r - 128) <= 2
    assert g == 0
    assert abs(b - 128) <= 2


def test_fbo_renders_into_a_texture_kivy_then_draws(
        kivy: KivyLikeClient) -> None:
    program = kivy.kivy_program()

    # Kivy's Fbo: a texture and a depth+stencil renderbuffer.
    color_texture = kivy.texture(16, 16, bytes(16 * 16 * 4))
    framebuffer = gl.glGenFramebuffers(1)[0]
    gl.glBindFramebuffer(gl.GL_FRAMEBUFFER, framebuffer)
    renderbuffer = gl.glGenRenderbuffers(1)[0]
    gl.glBindRenderbuffer(gl.GL_RENDERBUFFER, renderbuffer)
    gl.glRenderbufferStorage(
        gl.GL_RENDERBUFFER, GL_DEPTH24_STENCIL8_OES, 16, 16)
    gl.glFramebufferRenderbuffer(
        gl.GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, gl.GL_RENDERBUFFER,
        renderbuffer)
    gl.glFramebufferTexture2D(
        gl.GL_FRAMEBUFFER, gl.GL_COLOR_ATTACHMENT0, gl.GL_TEXTURE_2D,
        color_texture, 0)
    assert gl.glCheckFramebufferStatus(gl.GL_FRAMEBUFFER) == \
        gl.GL_FRAMEBUFFER_COMPLETE

    # Inside the Fbo: green, then a red bottom half.
    gl.glViewport(0, 0, 16, 16)
    kivy.clear(0, 1, 0, 1)
    kivy.setup_projection(program, color=(1, 0, 0, 1), width=16, height=16)
    kivy.texture(1, 1, [255, 255, 255, 255])
    kivy.rectangle(program, 0, 0, 16, 8)

    # Back on the window: the Fbo's texture over the whole of it.
    gl.glBindFramebuffer(gl.GL_FRAMEBUFFER, 0)
    gl.glViewport(0, 0, 64, 64)
    kivy.clear(0, 0, 0, 1)
    kivy.setup_projection(program)
    gl.glBindTexture(gl.GL_TEXTURE_2D, color_texture)
    kivy.rectangle(program, 0, 0, 64, 64)
    pixel = kivy.read()
    assert kivy.error == gl.GL_NO_ERROR
    assert pixel(32, 10) == RED
    assert pixel(32, 50) == GREEN


def fbo_of(kivy: KivyLikeClient, size: int) -> tuple[int, int]:
    # Kivy's Fbo, `size` pixels a side: its framebuffer, left bound, and
    # the texture it draws into, left bound to unit 0.
    texture = kivy.texture(size, size, bytes(size * size * 4))
    framebuffer = gl.glGenFramebuffers(1)[0]
    gl.glBindFramebuffer(gl.GL_FRAMEBUFFER, framebuffer)
    renderbuffer = gl.glGenRenderbuffers(1)[0]
    gl.glBindRenderbuffer(gl.GL_RENDERBUFFER, renderbuffer)
    gl.glRenderbufferStorage(
        gl.GL_RENDERBUFFER, GL_DEPTH24_STENCIL8_OES, size, size)
    gl.glFramebufferRenderbuffer(
        gl.GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, gl.GL_RENDERBUFFER,
        renderbuffer)
    gl.glFramebufferTexture2D(
        gl.GL_FRAMEBUFFER, gl.GL_COLOR_ATTACHMENT0, gl.GL_TEXTURE_2D,
        texture, 0)
    assert gl.glCheckFramebufferStatus(gl.GL_FRAMEBUFFER) == \
        gl.GL_FRAMEBUFFER_COMPLETE
    return framebuffer, texture


def test_framebuffer_zero_has_one_pass_whatever_comes_between_its_draws(
        kivy: KivyLikeClient) -> None:
    # A GPU that works in tiles loads and stores all of framebuffer 0 each
    # time a pass on it is opened: a frame opens one.
    program = kivy.kivy_program()
    opened = kivy.surface.passes_opened()
    kivy.clear(0, 0, 0, 1)
    kivy.setup_projection(program, color=(1, 0, 0, 1))
    kivy.texture(1, 1, [255, 255, 255, 255])
    kivy.rectangle(program, 0, 0, 32, 32)

    # A texture is uploaded, and drawn.
    kivy.setup_projection(program)
    kivy.texture(1, 1, [0, 255, 0, 255])
    kivy.rectangle(program, 32, 0, 32, 32)

    # Another target is drawn into, and drawn.
    _, texture = fbo_of(kivy, 16)
    gl.glViewport(0, 0, 16, 16)
    kivy.clear(0, 0, 1, 1)
    gl.glBindFramebuffer(gl.GL_FRAMEBUFFER, 0)
    gl.glViewport(0, 0, 64, 64)
    gl.glBindTexture(gl.GL_TEXTURE_2D, texture)
    kivy.rectangle(program, 0, 32, 32, 32)

    pixel = kivy.read()
    assert kivy.error == gl.GL_NO_ERROR
    assert pixel(10, 10) == RED
    assert pixel(50, 10) == GREEN
    assert pixel(10, 50) == BLUE
    assert pixel(50, 50) == BLACK
    assert kivy.surface.passes_opened() - opened == 1


def test_a_texture_that_changes_after_a_draw_is_drawn_as_it_was(
        kivy: KivyLikeClient) -> None:
    # The upload is not put ahead of a draw that came before it.
    kivy.clear(0, 0, 0, 1)
    program = kivy.kivy_program()
    kivy.setup_projection(program)
    kivy.texture(1, 1, [255, 0, 0, 255])
    kivy.rectangle(program, 0, 0, 32, 64)
    gl.glTexSubImage2D(
        gl.GL_TEXTURE_2D, 0, 0, 0, 1, 1, gl.GL_RGBA, gl.GL_UNSIGNED_BYTE,
        bytes([0, 0, 255, 255]))
    kivy.rectangle(program, 32, 0, 32, 64)
    pixel = kivy.read()
    assert kivy.error == gl.GL_NO_ERROR
    assert pixel(10, 10) == RED
    assert pixel(50, 10) == BLUE


def test_a_target_drawn_into_again_after_a_draw_is_drawn_as_it_was(
        kivy: KivyLikeClient) -> None:
    program = kivy.kivy_program()
    kivy.clear(0, 0, 0, 1)
    framebuffer, texture = fbo_of(kivy, 16)
    gl.glViewport(0, 0, 16, 16)
    kivy.clear(0, 1, 0, 1)
    gl.glBindFramebuffer(gl.GL_FRAMEBUFFER, 0)
    gl.glViewport(0, 0, 64, 64)
    kivy.setup_projection(program)
    kivy.rectangle(program, 0, 0, 32, 64)

    gl.glBindFramebuffer(gl.GL_FRAMEBUFFER, framebuffer)
    gl.glViewport(0, 0, 16, 16)
    kivy.clear(0, 0, 1, 1)
    gl.glBindFramebuffer(gl.GL_FRAMEBUFFER, 0)
    gl.glViewport(0, 0, 64, 64)
    kivy.rectangle(program, 32, 0, 32, 64)

    pixel = kivy.read()
    assert kivy.error == gl.GL_NO_ERROR
    assert pixel(10, 10) == GREEN
    assert pixel(50, 10) == BLUE


def test_a_pass_that_a_clear_opens_keeps_what_is_not_cleared(
        kivy: KivyLikeClient) -> None:
    kivy.clear(0, 0, 0, 1)
    program = kivy.kivy_program()
    kivy.setup_projection(program, color=(1, 0, 0, 1))
    kivy.texture(1, 1, [255, 255, 255, 255])
    # 1 in the stencil of the left half, red everywhere.
    gl.glEnable(gl.GL_STENCIL_TEST)
    gl.glStencilFunc(gl.GL_ALWAYS, 1, 0xFF)
    gl.glStencilOp(gl.GL_KEEP, gl.GL_KEEP, gl.GL_REPLACE)
    kivy.rectangle(program, 0, 0, 32, 64)
    gl.glDisable(gl.GL_STENCIL_TEST)
    kivy.rectangle(program, 32, 0, 32, 64)
    # Reading ends the pass: each clear from here on opens one.
    assert kivy.read()(50, 10) == RED

    # The stencil alone: the colour is what it was.
    gl.glClearStencil(1)
    gl.glClear(gl.GL_STENCIL_BUFFER_BIT)
    gl.glClearStencil(0)
    assert kivy.read()(50, 10) == RED

    # The colour alone: the stencil is what it was, 1 everywhere.
    gl.glClearColor(0, 0, 1, 1)
    gl.glClear(gl.GL_COLOR_BUFFER_BIT)
    gl.glEnable(gl.GL_STENCIL_TEST)
    gl.glStencilFunc(gl.GL_EQUAL, 1, 0xFF)
    gl.glStencilOp(gl.GL_KEEP, gl.GL_KEEP, gl.GL_KEEP)
    kivy.setup_projection(program, color=(0, 1, 0, 1))
    kivy.rectangle(program, 0, 0, 64, 32)
    gl.glDisable(gl.GL_STENCIL_TEST)
    pixel = kivy.read()
    assert kivy.error == gl.GL_NO_ERROR
    assert pixel(10, 10) == GREEN
    assert pixel(50, 10) == GREEN
    assert pixel(50, 50) == BLUE


def test_a_frame_stores_its_colour_and_nothing_else(
        kivy: KivyLikeClient) -> None:
    # What a GPU that works in tiles is given to do for a frame besides
    # drawing it: nothing is loaded, and of colour, depth and stencil only
    # the colour is stored. Depth and stencil are gone after present, as
    # they are after a swap in GL.
    program = kivy.kivy_program()
    kivy.texture(1, 1, [255, 255, 255, 255])
    for _ in range(2):
        opened = kivy.surface.passes_opened()
        loaded, stored = kivy.surface.planes()
        gl.glClearColor(0, 0, 0, 1)
        gl.glClear(
            gl.GL_COLOR_BUFFER_BIT | gl.GL_DEPTH_BUFFER_BIT |
            gl.GL_STENCIL_BUFFER_BIT)
        kivy.setup_projection(program, color=(1, 0, 0, 1))
        kivy.rectangle(program, 0, 0, 32, 32)
        assert kivy.surface.present() is True
        assert kivy.surface.passes_opened() - opened == 1
        assert kivy.surface.planes() == (loaded, stored + 1)

    # And what the frame after does not clear, it does not load either:
    # there is nothing to.
    loaded, stored = kivy.surface.planes()
    gl.glClear(gl.GL_COLOR_BUFFER_BIT)
    kivy.rectangle(program, 0, 0, 32, 32)
    assert kivy.surface.present() is True
    assert kivy.surface.planes() == (loaded, stored + 1)
    assert kivy.error == gl.GL_NO_ERROR


def test_a_pass_that_ends_before_its_frame_keeps_depth_and_stencil(
        kivy: KivyLikeClient) -> None:
    # The stencil written before the window's pass is ended in the middle
    # of a frame (here by a texture that changes after it was drawn) clips
    # what is drawn after: that pass stores everything, and the one after
    # loads it.
    program = kivy.kivy_program()
    kivy.clear(0, 0, 0, 1)
    assert kivy.surface.present() is True
    opened = kivy.surface.passes_opened()
    loaded, stored = kivy.surface.planes()

    gl.glClearColor(0, 0, 0, 1)
    gl.glClear(
        gl.GL_COLOR_BUFFER_BIT | gl.GL_DEPTH_BUFFER_BIT |
        gl.GL_STENCIL_BUFFER_BIT)
    kivy.setup_projection(program)
    kivy.texture(1, 1, [255, 255, 255, 255])
    gl.glEnable(gl.GL_STENCIL_TEST)
    gl.glStencilFunc(gl.GL_ALWAYS, 1, 0xFF)
    gl.glStencilOp(gl.GL_KEEP, gl.GL_KEEP, gl.GL_REPLACE)
    gl.glColorMask(0, 0, 0, 0)
    kivy.rectangle(program, 0, 0, 32, 64)
    gl.glColorMask(1, 1, 1, 1)
    gl.glStencilFunc(gl.GL_EQUAL, 1, 0xFF)
    gl.glStencilOp(gl.GL_KEEP, gl.GL_KEEP, gl.GL_KEEP)

    gl.glTexSubImage2D(
        gl.GL_TEXTURE_2D, 0, 0, 0, 1, 1, gl.GL_RGBA, gl.GL_UNSIGNED_BYTE,
        bytes([0, 0, 255, 255]))
    kivy.rectangle(program, 0, 0, 64, 64)
    gl.glDisable(gl.GL_STENCIL_TEST)

    pixel = kivy.read()
    assert kivy.error == gl.GL_NO_ERROR
    assert pixel(10, 32) == BLUE
    assert pixel(50, 32) == BLACK
    # Two passes: the first stored all three planes, the second loaded
    # them and, ended by the read, stored them again.
    assert kivy.surface.passes_opened() - opened == 2
    assert kivy.surface.planes() == (loaded + 3, stored + 6)


def test_a_shader_counts_rows_from_the_bottom(kivy: KivyLikeClient) -> None:
    # gl_FragCoord.y is 0.5 in the bottom row, and dFdy is what one row up
    # adds. Red in the 16 rows at the bottom, green where a row up is one
    # more.
    kivy.clear(0, 0, 0, 1)
    program = kivy.kivy_program(fragment=ROWS_FRAGMENT)
    kivy.setup_projection(program)
    kivy.rectangle(program, 0, 0, 64, 64)
    pixel = kivy.read()
    assert kivy.error == gl.GL_NO_ERROR
    assert pixel(10, 4) == (255, 255, 0, 255)
    assert pixel(10, 15) == (255, 255, 0, 255)
    assert pixel(10, 16) == GREEN
    assert pixel(10, 60) == GREEN


def test_stencil_push_use_like_kivy_clips_drawing(
        kivy: KivyLikeClient) -> None:
    kivy.clear(0, 0, 0, 1)
    program = kivy.kivy_program()
    kivy.setup_projection(program, color=(1, 1, 1, 1))
    kivy.texture(1, 1, [255, 255, 255, 255])

    # StencilPush: write 1 where the mask shape is, no color.
    gl.glEnable(gl.GL_STENCIL_TEST)
    gl.glStencilMask(0xFF)
    gl.glStencilFunc(gl.GL_ALWAYS, 1, 0xFF)
    gl.glStencilOp(gl.GL_KEEP, gl.GL_KEEP, gl.GL_REPLACE)
    gl.glColorMask(0, 0, 0, 0)
    kivy.rectangle(program, 0, 0, 32, 64)
    # StencilUse: draw only where it is 1.
    gl.glColorMask(1, 1, 1, 1)
    gl.glStencilFunc(gl.GL_EQUAL, 1, 0xFF)
    gl.glStencilOp(gl.GL_KEEP, gl.GL_KEEP, gl.GL_KEEP)
    kivy.setup_projection(program, color=(0, 0, 1, 1))
    kivy.rectangle(program, 0, 0, 64, 64)
    gl.glDisable(gl.GL_STENCIL_TEST)

    pixel = kivy.read()
    assert kivy.error == gl.GL_NO_ERROR
    assert pixel(10, 32) == BLUE
    assert pixel(50, 32) == BLACK


def test_compile_errors_reach_the_info_log(kivy: KivyLikeClient) -> None:
    shader = kivy.compile(
        gl.GL_FRAGMENT_SHADER,
        b'void main() { gl_FragColor = undefined_thing; }', expect=False)
    assert gl.glGetShaderiv(shader, gl.GL_COMPILE_STATUS) == 0
    assert b'undefined_thing' in gl.glGetShaderInfoLog(shader, 4096)


def test_get_string_answers_as_gles2(kivy: KivyLikeClient) -> None:
    assert gl.glGetString(gl.GL_VERSION).startswith(b'OpenGL ES 2.0')
    extensions = gl.glGetString(gl.GL_EXTENSIONS)
    assert b'GL_EXT_bgra' in extensions
    assert b'GL_OES_standard_derivatives' in extensions


def test_standard_derivatives_compile_and_measure_pixels(
        kivy: KivyLikeClient) -> None:
    # GLSL ES 1.00 asks for derivatives with an extension; Vulkan GLSL has
    # them built in. The fill below is opaque red only where the screen-space
    # slope of x is one pixel per pixel, which it is for a 1:1 rectangle.
    kivy.clear(0, 0, 0, 1)
    fragment = b'''
#extension GL_OES_standard_derivatives : enable
#ifdef GL_ES
    precision highp float;
#endif
varying vec4 frag_color;
varying vec2 tex_coord0;
uniform sampler2D texture0;
void main (void){
    float slope = dFdx(gl_FragCoord.x) + fwidth(gl_FragCoord.y) - 1.0;
    gl_FragColor = vec4(1.0 - abs(slope - 1.0), 0.0, 0.0, 1.0);
}
'''
    program = kivy.kivy_program(fragment=fragment)
    kivy.setup_projection(program)
    kivy.rectangle(program, 0, 0, 32, 32)
    assert kivy.read()(16, 16) == RED
    assert kivy.error == gl.GL_NO_ERROR


def test_mipmaps_are_generated_and_sampled(kivy: KivyLikeClient) -> None:
    # glGenerateMipmap builds the chain; a mipmapped min filter then reads
    # the small levels, where a 1-texel checker has averaged to grey.
    program = kivy.kivy_program()
    kivy.setup_projection(program)
    checker = []
    for y in range(64):
        for x in range(64):
            checker += [255, 255, 255, 255] if (x + y) % 2 else [0, 0, 0, 255]
    kivy.texture(64, 64, checker, filter=gl.GL_LINEAR)
    gl.glGenerateMipmap(gl.GL_TEXTURE_2D)
    gl.glTexParameteri(
        gl.GL_TEXTURE_2D, gl.GL_TEXTURE_MIN_FILTER,
        gl.GL_LINEAR_MIPMAP_LINEAR)
    kivy.rectangle(program, 0, 0, 8, 8)
    r, g, b, a = kivy.read()(4, 4)
    assert kivy.error == gl.GL_NO_ERROR
    assert 100 <= r <= 155 and r == g == b and a == 255


def test_each_surface_keeps_its_own_framebuffer_zero(
        kivy: KivyLikeClient) -> None:
    other = vulkan_context.VulkanSurface(32, 16)
    try:
        kivy.clear(1, 0, 0, 1)
        other.make_current()
        gl.glClearColor(0, 0, 1, 1)
        gl.glClear(gl.GL_COLOR_BUFFER_BIT)
        data = gl.glReadPixels(0, 0, 32, 16, gl.GL_RGBA, gl.GL_UNSIGNED_BYTE)
        assert tuple(data[:4]) == BLUE
        kivy.surface.make_current()
        assert kivy.read()(10, 10) == RED
    finally:
        kivy.surface.make_current()
        other.destroy()


def test_each_surface_keeps_the_viewport_its_app_set(
        kivy: KivyLikeClient) -> None:
    other = vulkan_context.VulkanSurface(32, 16)
    try:
        gl.glViewport(0, 0, 64, 64)
        other.make_current()
        assert gl.glGetIntegerv(gl.GL_VIEWPORT) == [0, 0, 32, 16]
        gl.glViewport(1, 2, 3, 4)
        kivy.surface.make_current()
        assert gl.glGetIntegerv(gl.GL_VIEWPORT) == [0, 0, 64, 64]
        other.make_current()
        assert gl.glGetIntegerv(gl.GL_VIEWPORT) == [1, 2, 3, 4]
    finally:
        kivy.surface.make_current()
        other.destroy()


def test_resizing_a_surface_gives_a_new_framebuffer_zero(
        kivy: KivyLikeClient) -> None:
    kivy.surface.resize(20, 10)
    assert kivy.surface.size == (20, 10)
    gl.glViewport(0, 0, 20, 10)
    gl.glClearColor(0, 1, 0, 1)
    gl.glClear(gl.GL_COLOR_BUFFER_BIT)
    data = gl.glReadPixels(0, 0, 20, 10, gl.GL_RGBA, gl.GL_UNSIGNED_BYTE)
    assert len(data) == 20 * 10 * 4
    assert tuple(data[-4:]) == GREEN
    assert kivy.surface.present() is True
    assert kivy.error == gl.GL_NO_ERROR
