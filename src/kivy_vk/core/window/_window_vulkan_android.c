/*
 * _window_vulkan_android.c - Android implementation of
 * _window_vulkan_implem.h.
 *
 * The NDK only: nothing of Java is in here. What Android gives an app in
 * Java (the Activity's place to draw in, its touches and keys, what happens
 * to the app) the app's host tells, through _window_vulkan_android.h, from
 * the Activity's thread; it waits in an inbox until the thread that runs
 * Python pumps. The frames are the Choreographer's, on that thread's looper.
 *
 * The app has one place to draw in. The window made first is shown in it;
 * one made while that exists has none until the first is destroyed. The
 * place comes and goes with the app being in front: the window stays, and
 * says so with KVW_EVENT_WINDOW_SURFACE_CHANGED.
 *
 * A window is the size of that place, in pixels: a point is a pixel here,
 * as it is for Kivy on Android. Until the place is known it is the size
 * asked for. The commands of a desktop's window do nothing.
 */

/* pthread_setname_np. */
#define _GNU_SOURCE

#include <android/choreographer.h>
#include <android/input.h>
#include <android/keycodes.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <media/NdkImageReader.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "_window_vulkan_android.h"
#include "_window_vulkan_implem.h"
#include "_window_vulkan_queue.h"

/* The Choreographer's frame time is a long: all of it where a long is 64
   bits, which is every Android this is built for. */
_Static_assert(sizeof(long) == 8, "a 64-bit Android");

struct kvw_window {
    kvw_queue queue;
    struct kvw_window *next;
    /* What a Vulkan surface is made on now, referenced; NULL while the
       window has no place to draw in. */
    ANativeWindow *native;
    /* The one before, kept until the next: whoever drew in it hears of the
       change by an event, and lets go of it then. */
    ANativeWindow *retired;
    int width, height;
    /* The size when the app was put in the background. */
    int paused_width, paused_height;
    /* A test's place to draw in, and the one before (as `retired`). */
    AImageReader *reader, *retired_reader;
    int hidden;
    int fullscreen;
    int blocks_screensaver;
    int frame_sync, test_ticks;
    /* The system's keyboard is asked for, and has been up since. */
    int text_input, keyboard_was_up;
    double keyboard_height;
    /* Where a finger was last. */
    double pointer_x, pointer_y;
};

/* The windows that exist, oldest first. The first is the one shown in the
   app's place to draw in, and the one its touches and keys are for. */
static kvw_window *g_windows = NULL;

static double kvw_now(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec * 1e-9;
}

/* MARK: - What the host said */

enum {
    KVW_HOST_SURFACE,
    KVW_HOST_ACTIVITY,
    KVW_HOST_TOUCH,
    KVW_HOST_KEY,
    KVW_HOST_TEXT,
    KVW_HOST_KEYBOARD
};

typedef struct kvw_host_event {
    int kind;
    int a, b, c, d;
    double x, y, pressure;
    char *text;             /* owned */
    ANativeWindow *native;  /* referenced */
} kvw_host_event;

/* Guards everything below it, up to the looper. */
static pthread_mutex_t g_host_lock = PTHREAD_MUTEX_INITIALIZER;
/* What was said and not yet given to a window, in the order it was said. */
static kvw_host_event *g_inbox = NULL;
static size_t g_inbox_count = 0, g_inbox_capacity = 0;
/* The app's place to draw in as it is now, referenced: what a window made
   later starts from. */
static ANativeWindow *g_host_native = NULL;
static int g_host_width = 0, g_host_height = 0;
static kvw_android_requests g_requests;
/* The host is another one, or the window it is for is: what is wanted is
   asked again. */
static int g_requests_changed = 0;
/* The looper of the thread that runs Python, which waits in it. */
static ALooper *g_looper = NULL;

static void kvw_host_event_release(kvw_host_event *event) {
    free(event->text);
    if (event->native) ANativeWindow_release(event->native);
}

/* From any thread. Takes over what `event` owns. */
static void kvw_host_say(kvw_host_event event) {
    pthread_mutex_lock(&g_host_lock);
    if (g_inbox_count == g_inbox_capacity) {
        size_t capacity = g_inbox_capacity ? g_inbox_capacity * 2 : 64;
        kvw_host_event *grown = (kvw_host_event *)realloc(g_inbox, capacity * sizeof(kvw_host_event));
        if (!grown) {
            pthread_mutex_unlock(&g_host_lock);
            kvw_host_event_release(&event);
            return;
        }
        g_inbox = grown;
        g_inbox_capacity = capacity;
    }
    g_inbox[g_inbox_count++] = event;
    if (event.kind == KVW_HOST_SURFACE) {
        if (event.native) ANativeWindow_acquire(event.native);
        if (g_host_native) ANativeWindow_release(g_host_native);
        g_host_native = event.native;
        if (event.native) {
            g_host_width = event.a;
            g_host_height = event.b;
        }
    }
    if (g_looper) ALooper_wake(g_looper);
    pthread_mutex_unlock(&g_host_lock);
}

static void kvw_host_surface(struct ANativeWindow *window, int width, int height) {
    kvw_host_event event;
    memset(&event, 0, sizeof event);
    event.kind = KVW_HOST_SURFACE;
    event.native = window;
    if (window) {
        ANativeWindow_acquire(window);
        if (width <= 0 || height <= 0) {
            width = ANativeWindow_getWidth(window);
            height = ANativeWindow_getHeight(window);
        }
        event.a = width;
        event.b = height;
    }
    kvw_host_say(event);
}

static void kvw_host_activity(int state) {
    kvw_host_event event;
    memset(&event, 0, sizeof event);
    event.kind = KVW_HOST_ACTIVITY;
    event.a = state;
    kvw_host_say(event);
}

static void kvw_host_touch(int action, int pointer_id, double x, double y, double pressure) {
    kvw_host_event event;
    memset(&event, 0, sizeof event);
    event.kind = KVW_HOST_TOUCH;
    event.a = action;
    event.b = pointer_id;
    event.x = x;
    event.y = y;
    event.pressure = pressure;
    kvw_host_say(event);
}

static void kvw_host_key(int action, int key_code, int meta_state, int repeat_count) {
    kvw_host_event event;
    memset(&event, 0, sizeof event);
    event.kind = KVW_HOST_KEY;
    event.a = action;
    event.b = key_code;
    event.c = meta_state;
    event.d = repeat_count;
    kvw_host_say(event);
}

static void kvw_host_text(const char *utf8) {
    kvw_host_event event;
    if (!utf8 || !*utf8) return;
    memset(&event, 0, sizeof event);
    event.kind = KVW_HOST_TEXT;
    event.text = strdup(utf8);
    kvw_host_say(event);
}

static void kvw_host_keyboard(double height) {
    kvw_host_event event;
    memset(&event, 0, sizeof event);
    event.kind = KVW_HOST_KEYBOARD;
    event.x = height;
    kvw_host_say(event);
}

static void kvw_host_requests(const kvw_android_requests *requests) {
    pthread_mutex_lock(&g_host_lock);
    if (requests) {
        g_requests = *requests;
    } else {
        memset(&g_requests, 0, sizeof g_requests);
    }
    g_requests_changed = 1;
    if (g_looper) ALooper_wake(g_looper);
    pthread_mutex_unlock(&g_host_lock);
}

static const kvw_android_host g_host = {
    sizeof(kvw_android_host),
    kvw_host_surface,
    kvw_host_activity,
    kvw_host_touch,
    kvw_host_key,
    kvw_host_text,
    kvw_host_keyboard,
    kvw_host_requests,
};

const void *kvw_host_api(void) {
    return &g_host;
}

/* MARK: - What is asked of the host */

static kvw_android_requests kvw_requests(void) {
    kvw_android_requests requests;
    pthread_mutex_lock(&g_host_lock);
    requests = g_requests;
    pthread_mutex_unlock(&g_host_lock);
    return requests;
}

static void kvw_ask_text_input(void) {
    kvw_android_requests requests = kvw_requests();
    if (requests.text_input) requests.text_input(requests.userdata, g_windows && g_windows->text_input);
}

/* The display stays on for as long as one window asks for it. */
static void kvw_ask_keep_screen_on(void) {
    kvw_android_requests requests = kvw_requests();
    int on = 0;
    for (kvw_window *window = g_windows; window; window = window->next) on = on || window->blocks_screensaver;
    if (requests.keep_screen_on) requests.keep_screen_on(requests.userdata, on);
}

static void kvw_ask_fullscreen(void) {
    kvw_android_requests requests = kvw_requests();
    if (requests.fullscreen) requests.fullscreen(requests.userdata, g_windows && g_windows->fullscreen);
}

/* MARK: - Keys */

/* SDL's scan code (a USB HID usage) of an Android key code; 0 for a key
   SDL has none for. */
static int kvw_android_scancode(int key_code) {
    static const uint16_t codes[] = {
        [AKEYCODE_A] = 4,  [AKEYCODE_B] = 5,  [AKEYCODE_C] = 6,  [AKEYCODE_D] = 7,  [AKEYCODE_E] = 8,
        [AKEYCODE_F] = 9,  [AKEYCODE_G] = 10, [AKEYCODE_H] = 11, [AKEYCODE_I] = 12, [AKEYCODE_J] = 13,
        [AKEYCODE_K] = 14, [AKEYCODE_L] = 15, [AKEYCODE_M] = 16, [AKEYCODE_N] = 17, [AKEYCODE_O] = 18,
        [AKEYCODE_P] = 19, [AKEYCODE_Q] = 20, [AKEYCODE_R] = 21, [AKEYCODE_S] = 22, [AKEYCODE_T] = 23,
        [AKEYCODE_U] = 24, [AKEYCODE_V] = 25, [AKEYCODE_W] = 26, [AKEYCODE_X] = 27, [AKEYCODE_Y] = 28,
        [AKEYCODE_Z] = 29,
        [AKEYCODE_1] = 30, [AKEYCODE_2] = 31, [AKEYCODE_3] = 32, [AKEYCODE_4] = 33, [AKEYCODE_5] = 34,
        [AKEYCODE_6] = 35, [AKEYCODE_7] = 36, [AKEYCODE_8] = 37, [AKEYCODE_9] = 38, [AKEYCODE_0] = 39,
        [AKEYCODE_ENTER] = 40, [AKEYCODE_ESCAPE] = 41, [AKEYCODE_DEL] = 42, [AKEYCODE_TAB] = 43,
        [AKEYCODE_SPACE] = 44, [AKEYCODE_MINUS] = 45, [AKEYCODE_EQUALS] = 46,
        [AKEYCODE_LEFT_BRACKET] = 47, [AKEYCODE_RIGHT_BRACKET] = 48, [AKEYCODE_BACKSLASH] = 49,
        [AKEYCODE_SEMICOLON] = 51, [AKEYCODE_APOSTROPHE] = 52, [AKEYCODE_GRAVE] = 53,
        [AKEYCODE_COMMA] = 54, [AKEYCODE_PERIOD] = 55, [AKEYCODE_SLASH] = 56, [AKEYCODE_CAPS_LOCK] = 57,
        [AKEYCODE_F1] = 58, [AKEYCODE_F2] = 59, [AKEYCODE_F3] = 60, [AKEYCODE_F4] = 61,
        [AKEYCODE_F5] = 62, [AKEYCODE_F6] = 63, [AKEYCODE_F7] = 64, [AKEYCODE_F8] = 65,
        [AKEYCODE_F9] = 66, [AKEYCODE_F10] = 67, [AKEYCODE_F11] = 68, [AKEYCODE_F12] = 69,
        [AKEYCODE_SYSRQ] = 70, [AKEYCODE_SCROLL_LOCK] = 71, [AKEYCODE_BREAK] = 72,
        [AKEYCODE_INSERT] = 73, [AKEYCODE_MOVE_HOME] = 74, [AKEYCODE_PAGE_UP] = 75,
        [AKEYCODE_FORWARD_DEL] = 76, [AKEYCODE_MOVE_END] = 77, [AKEYCODE_PAGE_DOWN] = 78,
        [AKEYCODE_DPAD_RIGHT] = 79, [AKEYCODE_DPAD_LEFT] = 80, [AKEYCODE_DPAD_DOWN] = 81,
        [AKEYCODE_DPAD_UP] = 82, [AKEYCODE_NUM_LOCK] = 83,
        [AKEYCODE_NUMPAD_DIVIDE] = 84, [AKEYCODE_NUMPAD_MULTIPLY] = 85, [AKEYCODE_NUMPAD_SUBTRACT] = 86,
        [AKEYCODE_NUMPAD_ADD] = 87, [AKEYCODE_NUMPAD_ENTER] = 88,
        [AKEYCODE_NUMPAD_1] = 89, [AKEYCODE_NUMPAD_2] = 90, [AKEYCODE_NUMPAD_3] = 91,
        [AKEYCODE_NUMPAD_4] = 92, [AKEYCODE_NUMPAD_5] = 93, [AKEYCODE_NUMPAD_6] = 94,
        [AKEYCODE_NUMPAD_7] = 95, [AKEYCODE_NUMPAD_8] = 96, [AKEYCODE_NUMPAD_9] = 97,
        [AKEYCODE_NUMPAD_0] = 98, [AKEYCODE_NUMPAD_DOT] = 99,
        [AKEYCODE_MENU] = 118, [AKEYCODE_DPAD_CENTER] = 119,
        [AKEYCODE_VOLUME_MUTE] = 127, [AKEYCODE_VOLUME_UP] = 128, [AKEYCODE_VOLUME_DOWN] = 129,
        [AKEYCODE_CTRL_LEFT] = 224, [AKEYCODE_SHIFT_LEFT] = 225, [AKEYCODE_ALT_LEFT] = 226,
        [AKEYCODE_META_LEFT] = 227, [AKEYCODE_CTRL_RIGHT] = 228, [AKEYCODE_SHIFT_RIGHT] = 229,
        [AKEYCODE_ALT_RIGHT] = 230, [AKEYCODE_META_RIGHT] = 231,
        [AKEYCODE_SEARCH] = 280,
        /* The back button, which Kivy takes for escape. */
        [AKEYCODE_BACK] = 282,
    };
    if (key_code < 0 || (size_t)key_code >= sizeof codes / sizeof codes[0]) return 0;
    return codes[key_code];
}

/* SDL's key code: a fixed code for the keys that edit, the character of an
   American keyboard for the keys that type one (which keyboard it is,
   Android does not say with the key), else the scan code marked as one. */
static int kvw_android_keycode(int scancode) {
    static const char typed[] = "1234567890\0\0\0\0\0-=[]\\\0;'`,./";
    int editing = kvw_editing_keycode(scancode);
    if (editing) return editing;
    if (scancode >= 4 && scancode <= 29) return 'a' + (scancode - 4);
    if (scancode >= 30 && scancode <= 56 && typed[scancode - 30]) return typed[scancode - 30];
    return KVW_SCANCODE_TO_KEY(scancode);
}

/* A KeyEvent's meta state as KVW_MOD_*. */
static int kvw_android_mods(int meta) {
    int mods = 0;
    if (meta & AMETA_SHIFT_LEFT_ON) mods |= KVW_MOD_LSHIFT;
    if (meta & AMETA_SHIFT_RIGHT_ON) mods |= KVW_MOD_RSHIFT;
    if ((meta & AMETA_SHIFT_ON) && !(mods & (KVW_MOD_LSHIFT | KVW_MOD_RSHIFT))) mods |= KVW_MOD_LSHIFT;
    if (meta & AMETA_CTRL_LEFT_ON) mods |= KVW_MOD_LCTRL;
    if (meta & AMETA_CTRL_RIGHT_ON) mods |= KVW_MOD_RCTRL;
    if ((meta & AMETA_CTRL_ON) && !(mods & (KVW_MOD_LCTRL | KVW_MOD_RCTRL))) mods |= KVW_MOD_LCTRL;
    if (meta & AMETA_ALT_LEFT_ON) mods |= KVW_MOD_LALT;
    if (meta & AMETA_ALT_RIGHT_ON) mods |= KVW_MOD_RALT;
    if ((meta & AMETA_ALT_ON) && !(mods & (KVW_MOD_LALT | KVW_MOD_RALT))) mods |= KVW_MOD_LALT;
    if (meta & AMETA_META_LEFT_ON) mods |= KVW_MOD_LGUI;
    if (meta & AMETA_META_RIGHT_ON) mods |= KVW_MOD_RGUI;
    if ((meta & AMETA_META_ON) && !(mods & (KVW_MOD_LGUI | KVW_MOD_RGUI))) mods |= KVW_MOD_LGUI;
    if (meta & AMETA_CAPS_LOCK_ON) mods |= KVW_MOD_CAPS;
    if (meta & AMETA_NUM_LOCK_ON) mods |= KVW_MOD_NUM;
    return mods;
}

/* The other way, for a test's made-up key. */
static int kvw_android_meta(int mods) {
    int meta = 0;
    if (mods & KVW_MOD_LSHIFT) meta |= AMETA_SHIFT_ON | AMETA_SHIFT_LEFT_ON;
    if (mods & KVW_MOD_RSHIFT) meta |= AMETA_SHIFT_ON | AMETA_SHIFT_RIGHT_ON;
    if (mods & KVW_MOD_LCTRL) meta |= AMETA_CTRL_ON | AMETA_CTRL_LEFT_ON;
    if (mods & KVW_MOD_RCTRL) meta |= AMETA_CTRL_ON | AMETA_CTRL_RIGHT_ON;
    if (mods & KVW_MOD_LALT) meta |= AMETA_ALT_ON | AMETA_ALT_LEFT_ON;
    if (mods & KVW_MOD_RALT) meta |= AMETA_ALT_ON | AMETA_ALT_RIGHT_ON;
    if (mods & KVW_MOD_LGUI) meta |= AMETA_META_ON | AMETA_META_LEFT_ON;
    if (mods & KVW_MOD_RGUI) meta |= AMETA_META_ON | AMETA_META_RIGHT_ON;
    if (mods & KVW_MOD_CAPS) meta |= AMETA_CAPS_LOCK_ON;
    if (mods & KVW_MOD_NUM) meta |= AMETA_NUM_LOCK_ON;
    return meta;
}

/* The modifiers held, as the last key said. */
static int g_mods = 0;

/* MARK: - Frames */

/* The Choreographer of the thread that runs Python: a callback asked of it
   comes once, at the display's next refresh, when that thread's looper is
   waited in. */
static AChoreographer *g_choreographer = NULL;
static int g_frame_posted = 0;
/* The app is in the background: nothing is drawn, and no refresh asked. */
static int g_app_paused = 0;

/* The last refresh of the display, until kvw_wait_frame() has given it. */
static kvw_frame g_frame;
static int g_frame_ticked = 0;
/* The refresh a frame was last made for. */
static double g_frame_taken = 0;
/* Until when the frame kvw_wait_frame() gave last was being made: the
   time the looper was polled again. 0 while it was not polled since. */
static double g_made_until = 0;

/* kvw_pump() is polling the looper: what it is told now was waiting for
   it. */
static int g_taking_waiting = 0;

/* A refresh that came while the frame before was still being made. The
   looper was not polled then, so it is told late, some way into its time: a
   frame started from it would start there, and not at a refresh. That frame
   is also handed over between the same two refreshes as the one before,
   which the display keeps waiting for a refresh longer, and so every frame
   after it. The next frame starts from the next refresh. */
static int kvw_missed(kvw_frame frame) { return frame.timestamp - frame.period < g_made_until; }
/* kvw_interrupt_frame_wait() was called. */
static atomic_bool g_wait_interrupted = false;
static int g_pumping = 0;

/* From one refresh to the next, in nanoseconds, as the system says it where
   it does (Android 11); 0 when it does not. */
static _Atomic int64_t g_vsync_nanos = 0;

/* The same, measured: the least of what lay between the last refreshes
   told (one that was missed makes it twice as long). */
typedef struct kvw_cadence {
    double last;
    double between[8];
    int count, next;
} kvw_cadence;

static kvw_cadence g_cadence;

static double kvw_cadence_period(kvw_cadence *cadence, double time) {
    double between = time - cadence->last;
    double least = 0;
    cadence->last = time;
    if (between > 1.0 / 500 && between < 0.25) {
        cadence->between[cadence->next] = between;
        cadence->next = (cadence->next + 1) % 8;
        if (cadence->count < 8) cadence->count++;
    }
    int64_t told = atomic_load(&g_vsync_nanos);
    if (told > 0) return (double)told * 1e-9;
    for (int index = 0; index < cadence->count; index++) {
        if (least == 0 || cadence->between[index] < least) least = cadence->between[index];
    }
    return least > 0 ? least : 1.0 / 60;
}

/* Whether the display's own refreshes are frames: a window follows them,
   and no test makes them up instead. */
static int kvw_refreshes_wanted(void) {
    if (g_app_paused) return 0;
    for (kvw_window *window = g_windows; window; window = window->next) {
        if (window->frame_sync && !window->test_ticks) return 1;
    }
    return 0;
}

/* MARK: Refreshes told without waiting */

/* For a loop that cannot stay in kvw_wait_frame() (see kvw_frame_fd()): a
   thread of its own, the teller's, with a looper and a Choreographer of its
   own, says each refresh through a pipe. */
static int g_teller_started = 0;
static ALooper *g_teller_looper = NULL;
static atomic_bool g_told_wanted = false;
static int g_told_fds[2] = {-1, -1};
/* Guards the three below and what is in the pipe. */
static pthread_mutex_t g_told_lock = PTHREAD_MUTEX_INITIALIZER;
/* The last refresh told, until kvw_take_frame() has given it. */
static kvw_frame g_told_frame;
static int g_told_new = 0;
/* The refresh a frame was last made for (see g_frame_taken). */
static double g_told_taken = 0;
/* Until when the frame kvw_take_frame() gave last was being made: the time
   it was called again. 0 while it was not called since. */
static double g_told_made_until = 0;

static void kvw_told_signal(void) {
    char byte = 1;
    if (g_told_fds[1] >= 0) (void)!write(g_told_fds[1], &byte, 1);
}

static void kvw_tell(kvw_frame frame) {
    if (g_told_fds[1] < 0) return;
    pthread_mutex_lock(&g_told_lock);
    /* Told already, by the other thread. */
    double told = g_told_new ? g_told_frame.timestamp : g_told_taken;
    if (frame.timestamp > told + frame.period / 4) {
        g_told_frame = frame;
        g_told_new = 1;
        kvw_told_signal();
    }
    pthread_mutex_unlock(&g_told_lock);
}

/* The teller's thread only. */
static int g_teller_posted = 0;
static kvw_cadence g_teller_cadence;

static void kvw_teller_frame(long nanos, void *data) {
    AChoreographer *choreographer = (AChoreographer *)data;
    g_teller_posted = 0;
    if (!atomic_load(&g_told_wanted)) return;
    g_teller_posted = 1;
    AChoreographer_postFrameCallback(choreographer, kvw_teller_frame, choreographer);
    double time = (double)nanos * 1e-9;
    kvw_frame frame;
    frame.period = kvw_cadence_period(&g_teller_cadence, time);
    frame.timestamp = time + frame.period;
    kvw_tell(frame);
}

static void *kvw_teller_main(void *started) {
    ALooper *looper = ALooper_prepare(0);
    AChoreographer *choreographer = AChoreographer_getInstance();
    ALooper_acquire(looper);
    g_teller_looper = looper;
    sem_post((sem_t *)started);
    while (1) {
        if (choreographer && atomic_load(&g_told_wanted) && !g_teller_posted) {
            g_teller_posted = 1;
            AChoreographer_postFrameCallback(choreographer, kvw_teller_frame, choreographer);
        }
        /* Until a refresh, or until it is woken to look again. */
        ALooper_pollOnce(-1, NULL, NULL, NULL);
    }
    return NULL;
}

/* A refresh of the display, real or a test's. */
static void kvw_refreshed(kvw_frame frame) {
    if (kvw_missed(frame)) return;
    kvw_tell(frame);
    g_frame = frame;
    g_frame_ticked = 1;
}

static void kvw_post_frame(void);

static void kvw_on_frame(long nanos, void *data) {
    (void)data;
    g_frame_posted = 0;
    if (!kvw_refreshes_wanted()) return;
    kvw_post_frame();
    double time = (double)nanos * 1e-9;
    kvw_frame frame;
    frame.period = kvw_cadence_period(&g_cadence, time);
    /* When what is drawn now reaches the display: the refresh after. */
    frame.timestamp = time + frame.period;
    /* Told already. */
    double told = g_frame_ticked ? g_frame.timestamp : g_frame_taken;
    if (frame.timestamp <= told + frame.period / 4) return;
    /* It was waiting for the looper (see kvw_missed()), whatever its time
       says. */
    if (g_taking_waiting) return;
    kvw_refreshed(frame);
}

static void kvw_post_frame(void) {
    if (g_frame_posted || !g_choreographer || !kvw_refreshes_wanted()) return;
    g_frame_posted = 1;
    AChoreographer_postFrameCallback(g_choreographer, kvw_on_frame, NULL);
}

/* Who follows the display is another set of windows now. */
static void kvw_refreshes_changed(void) {
    int wanted = kvw_refreshes_wanted();
    kvw_post_frame();
    if (atomic_exchange(&g_told_wanted, wanted) != wanted && wanted && g_teller_looper) {
        ALooper_wake(g_teller_looper);
    }
}

static void kvw_on_refresh_rate(int64_t nanos, void *data) {
    (void)data;
    atomic_store(&g_vsync_nanos, nanos);
}

/* A test's made-up refreshes that are still to come. */
typedef struct kvw_test_frame {
    int waiting;
    double due, period;
} kvw_test_frame;

static kvw_test_frame g_test_frames[8];

/* Seconds until the next of them; negative when there is none. */
static double kvw_test_frames_due(void) {
    double least = -1, now = kvw_now();
    for (size_t index = 0; index < sizeof g_test_frames / sizeof g_test_frames[0]; index++) {
        if (!g_test_frames[index].waiting) continue;
        double left = g_test_frames[index].due - now;
        if (left < 0) left = 0;
        if (least < 0 || left < least) least = left;
    }
    return least;
}

static void kvw_test_frames_fire(void) {
    double now = kvw_now();
    for (size_t index = 0; index < sizeof g_test_frames / sizeof g_test_frames[0]; index++) {
        if (!g_test_frames[index].waiting || g_test_frames[index].due > now) continue;
        g_test_frames[index].waiting = 0;
        kvw_frame frame = {now + g_test_frames[index].period, g_test_frames[index].period};
        kvw_refreshed(frame);
    }
}

/* MARK: - What the host said, given to a window */

/* The window's place to draw in is another one, or none. Takes over the
   reference to `native`. */
static void kvw_window_place(kvw_window *window, ANativeWindow *native, int width, int height, int quiet) {
    int resized = 0;
    if (native == window->native) {
        /* The same place, at another size. */
        if (native) ANativeWindow_release(native);
        native = NULL;
    } else {
        if (window->retired) ANativeWindow_release(window->retired);
        window->retired = window->native;
        window->native = native;
        if (!quiet) kvw_push_type(&window->queue, KVW_EVENT_WINDOW_SURFACE_CHANGED);
    }
    if (window->native && width > 0 && height > 0 && (width != window->width || height != window->height)) {
        window->width = width;
        window->height = height;
        resized = 1;
    }
    if (quiet) return;
    if (resized) kvw_push_size(&window->queue, KVW_EVENT_WINDOW_RESIZED, width, height);
    /* Something to draw in again, or another size of it: a frame is due. */
    if (native || resized) kvw_push_type(&window->queue, KVW_EVENT_WINDOW_EXPOSED);
}

static void kvw_push_every(kvw_event_type type) {
    for (kvw_window *window = g_windows; window; window = window->next) kvw_push_type(&window->queue, type);
}

/* For every window: in front or not is its focus, in the background is
   minimized. */
static void kvw_give_activity(int state) {
    switch (state) {
    case KVW_ANDROID_RESUMED:
        g_app_paused = 0;
        for (kvw_window *window = g_windows; window; window = window->next) {
            kvw_push_type(&window->queue, KVW_EVENT_WINDOW_RESTORED);
            /* What Kivy lets go by while it is paused. */
            if (window->width != window->paused_width || window->height != window->paused_height) {
                kvw_push_size(&window->queue, KVW_EVENT_WINDOW_RESIZED, window->width, window->height);
            }
            kvw_push_type(&window->queue, KVW_EVENT_WINDOW_EXPOSED);
        }
        kvw_refreshes_changed();
        break;
    case KVW_ANDROID_PAUSED:
        g_app_paused = 1;
        for (kvw_window *window = g_windows; window; window = window->next) {
            window->paused_width = window->width;
            window->paused_height = window->height;
            kvw_push_type(&window->queue, KVW_EVENT_WINDOW_MINIMIZED);
        }
        kvw_refreshes_changed();
        break;
    case KVW_ANDROID_FOCUS_GAINED:
        kvw_push_every(KVW_EVENT_WINDOW_FOCUS_GAINED);
        break;
    case KVW_ANDROID_FOCUS_LOST:
        kvw_push_every(KVW_EVENT_WINDOW_FOCUS_LOST);
        break;
    case KVW_ANDROID_DESTROYED:
        kvw_push_every(KVW_EVENT_QUIT);
        break;
    default:
        break;
    }
}

static void kvw_give_touch(kvw_window *window, int action, int pointer_id, double x, double y, double pressure) {
    kvw_event event;
    memset(&event, 0, sizeof event);
    switch (action) {
    case AMOTION_EVENT_ACTION_DOWN:
    case AMOTION_EVENT_ACTION_POINTER_DOWN:
        event.type = KVW_EVENT_FINGER_DOWN;
        break;
    case AMOTION_EVENT_ACTION_MOVE:
        event.type = KVW_EVENT_FINGER_MOTION;
        break;
    case AMOTION_EVENT_ACTION_UP:
    case AMOTION_EVENT_ACTION_POINTER_UP:
    /* Taken away by the system (a gesture of its own). */
    case AMOTION_EVENT_ACTION_CANCEL:
        event.type = KVW_EVENT_FINGER_UP;
        break;
    default:
        return;
    }
    event.id = pointer_id;
    event.x = window->width > 0 ? x / window->width : 0;
    event.y = window->height > 0 ? y / window->height : 0;
    event.pressure = event.type == KVW_EVENT_FINGER_UP ? 0.0 : pressure;
    window->pointer_x = x;
    window->pointer_y = y;
    kvw_push(&window->queue, event);
}

static void kvw_give_key(kvw_window *window, int action, int key_code, int meta_state, int repeat_count) {
    int scancode = kvw_android_scancode(key_code);
    if (action != AKEY_EVENT_ACTION_DOWN && action != AKEY_EVENT_ACTION_UP) return;
    g_mods = kvw_android_mods(meta_state);
    if (!scancode) return;
    kvw_push_key(
        &window->queue, action == AKEY_EVENT_ACTION_DOWN ? KVW_EVENT_KEY_DOWN : KVW_EVENT_KEY_UP,
        kvw_android_keycode(scancode), scancode, g_mods, repeat_count > 0);
}

/* What the system's keyboard committed. It has no key events of its own:
   a new line is the return key. Control characters are no text. */
static void kvw_give_text(kvw_window *window, const char *utf8) {
    if (!window->text_input || !utf8) return;
    size_t length = strlen(utf8);
    char *printable = (char *)malloc(length + 1);
    size_t count = 0;
    if (!printable) return;
    for (size_t index = 0; index <= length; index++) {
        unsigned char byte = (unsigned char)utf8[index];
        if (byte >= 0x20 && byte != 0x7F) {
            printable[count++] = (char)byte;
            continue;
        }
        if (count) {
            printable[count] = 0;
            kvw_push_utf8(&window->queue, KVW_EVENT_TEXT_INPUT, printable, 0, 0);
            count = 0;
        }
        if (byte == '\n') {
            kvw_push_key(&window->queue, KVW_EVENT_KEY_DOWN, 13, 40, g_mods, 0);
            kvw_push_key(&window->queue, KVW_EVENT_KEY_UP, 13, 40, g_mods, 0);
        }
    }
    free(printable);
}

static void kvw_give_keyboard(kvw_window *window, double height) {
    if (height < 0) height = 0;
    if (height > 0) {
        window->keyboard_was_up = 1;
    } else if (window->keyboard_was_up) {
        /* Put away, by the user if it is still asked for. */
        window->keyboard_was_up = 0;
        window->text_input = 0;
    }
    if (height == window->keyboard_height) return;
    window->keyboard_height = height;
    kvw_push_type(&window->queue, KVW_EVENT_KEYBOARD_CHANGED);
}

/* Moves what the host said into the windows' event queues. */
static void kvw_take_inbox(void) {
    kvw_host_event *events;
    size_t count;
    int asked_again;

    pthread_mutex_lock(&g_host_lock);
    events = g_inbox;
    count = g_inbox_count;
    g_inbox = NULL;
    g_inbox_count = g_inbox_capacity = 0;
    asked_again = g_requests_changed;
    g_requests_changed = 0;
    pthread_mutex_unlock(&g_host_lock);

    for (size_t index = 0; index < count; index++) {
        kvw_host_event *event = &events[index];
        kvw_window *window = g_windows;
        if (event->kind == KVW_HOST_ACTIVITY) {
            kvw_give_activity(event->a);
        } else if (!window) {
            /* Nobody it is for. */
        } else if (event->kind == KVW_HOST_SURFACE) {
            kvw_window_place(window, event->native, event->a, event->b, 0);
            event->native = NULL;
        } else if (event->kind == KVW_HOST_TOUCH) {
            kvw_give_touch(window, event->a, event->b, event->x, event->y, event->pressure);
        } else if (event->kind == KVW_HOST_KEY) {
            kvw_give_key(window, event->a, event->b, event->c, event->d);
        } else if (event->kind == KVW_HOST_TEXT) {
            kvw_give_text(window, event->text);
        } else if (event->kind == KVW_HOST_KEYBOARD) {
            kvw_give_keyboard(window, event->x);
        }
        kvw_host_event_release(event);
    }
    free(events);

    if (asked_again) {
        kvw_ask_text_input();
        kvw_ask_keep_screen_on();
        kvw_ask_fullscreen();
    }
}

/* MARK: - Application */

int kvw_init(void) {
    if (g_looper) return 1;
    ALooper *looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    if (!looper) return 0;
    ALooper_acquire(looper);
    g_choreographer = AChoreographer_getInstance();
    if (g_choreographer) {
        /* Android 11 on; built for older ones too, so asked by name. */
        typedef void (*refresh_rate_callback)(int64_t nanos, void *data);
        void (*follow)(AChoreographer *, refresh_rate_callback, void *) =
            (void (*)(AChoreographer *, refresh_rate_callback, void *))dlsym(
                RTLD_DEFAULT, "AChoreographer_registerRefreshRateCallback");
        if (follow) follow(g_choreographer, kvw_on_refresh_rate, NULL);
    }
    pthread_mutex_lock(&g_host_lock);
    g_looper = looper;
    pthread_mutex_unlock(&g_host_lock);
    return 1;
}

/* Runs what is due on the looper (a refresh's callback), and waits up to
   `seconds` for it when nothing is; negative: until there is something. */
static void kvw_poll(double seconds) {
    int milliseconds = seconds < 0 ? -1 : (int)ceil(seconds * 1000.0);
    int result = ALooper_pollOnce(milliseconds, NULL, NULL, NULL);
    /* Whatever else is due by now, without waiting for more. */
    for (int more = 0; more < 16 && (result == ALOOPER_POLL_CALLBACK || result == ALOOPER_POLL_WAKE); more++) {
        result = ALooper_pollOnce(0, NULL, NULL, NULL);
    }
}

void kvw_pump(void) {
    if (g_pumping || !g_looper) return;
    g_pumping = 1;
    g_made_until = kvw_now();
    kvw_post_frame();
    g_taking_waiting = 1;
    kvw_poll(0);
    g_taking_waiting = 0;
    kvw_take_inbox();
    kvw_test_frames_fire();
    g_pumping = 0;
}

int kvw_frame_sync_active(void) {
    for (kvw_window *window = g_windows; window; window = window->next) {
        if (window->frame_sync || window->test_ticks) return 1;
    }
    return 0;
}

int kvw_wait_frame(double timeout, kvw_frame *frame) {
    if (g_pumping || !g_looper) return 0;
    /* The looper is polled here first: what was waiting for it is taken as
       by kvw_pump(), a refresh among it too. */
    if (g_made_until == 0) kvw_pump();
    double now = kvw_now();
    /* A refresh from before, whose frame is already on the display: too
       late to draw for. So is one that was in time when it came, with more
       done since (kvw_pump() was called again later). */
    if (g_frame_ticked && (g_frame.timestamp < now || kvw_missed(g_frame))) g_frame_ticked = 0;
    if (!g_frame_ticked) {
        if (!kvw_frame_sync_active()) return 0;
        g_pumping = 1;
        double until = kvw_now() + (timeout < 0 ? 0 : timeout);
        while (!g_frame_ticked && !atomic_load(&g_wait_interrupted)) {
            double left = until - kvw_now();
            double due = kvw_test_frames_due();
            if (left <= 0) break;
            kvw_post_frame();
            kvw_poll(due >= 0 && due < left ? due : left);
            kvw_take_inbox();
            kvw_test_frames_fire();
            /* The window may just have been closed. */
            if (!kvw_frame_sync_active()) break;
        }
        g_pumping = 0;
    }
    atomic_store(&g_wait_interrupted, false);
    if (!g_frame_ticked) return 0;
    g_frame_ticked = 0;
    g_frame_taken = g_frame.timestamp;
    /* From here on its frame is being made. */
    g_made_until = 0;
    if (frame) *frame = g_frame;
    return 1;
}

void kvw_interrupt_frame_wait(void) {
    atomic_store(&g_wait_interrupted, true);
    kvw_told_signal();
    pthread_mutex_lock(&g_host_lock);
    if (g_looper) ALooper_wake(g_looper);
    pthread_mutex_unlock(&g_host_lock);
}

int kvw_frame_fd(void) {
    if (!g_teller_started) {
        pthread_t thread;
        pthread_attr_t attributes;
        sem_t started;
        if (pipe(g_told_fds) != 0) {
            g_told_fds[0] = g_told_fds[1] = -1;
            return -1;
        }
        for (int end = 0; end < 2; end++) {
            fcntl(g_told_fds[end], F_SETFL, fcntl(g_told_fds[end], F_GETFL) | O_NONBLOCK);
            fcntl(g_told_fds[end], F_SETFD, FD_CLOEXEC);
        }
        sem_init(&started, 0, 0);
        pthread_attr_init(&attributes);
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&thread, &attributes, kvw_teller_main, &started) != 0) {
            pthread_attr_destroy(&attributes);
            sem_destroy(&started);
            close(g_told_fds[0]);
            close(g_told_fds[1]);
            g_told_fds[0] = g_told_fds[1] = -1;
            return -1;
        }
        pthread_attr_destroy(&attributes);
        pthread_setname_np(thread, "Kivy refreshes");
        sem_wait(&started);
        sem_destroy(&started);
        g_teller_started = 1;
        atomic_store(&g_told_wanted, kvw_refreshes_wanted());
        ALooper_wake(g_teller_looper);
    }
    return g_told_fds[0];
}

int kvw_take_frame(kvw_frame *frame) {
    int got = 0;
    atomic_store(&g_wait_interrupted, false);
    if (g_told_fds[0] < 0) return 0;
    pthread_mutex_lock(&g_told_lock);
    char bytes[64];
    while (read(g_told_fds[0], bytes, sizeof bytes) > 0) {
    }
    double now = kvw_now();
    if (g_told_made_until == 0) g_told_made_until = now;
    if (g_told_new) {
        g_told_new = 0;
        g_told_taken = g_told_frame.timestamp;
        /* One whose frame is on the display already is too late to draw
           for. So is one that came while the frame before was still being
           made (see kvw_missed()). */
        if (g_told_frame.timestamp >= now && g_told_frame.timestamp - g_told_frame.period >= g_told_made_until) {
            if (frame) *frame = g_told_frame;
            got = 1;
            g_told_made_until = 0;
        }
    }
    pthread_mutex_unlock(&g_told_lock);
    return got;
}

/* The inbox is no queue to look into without taking from it: what arrives
   while waiting goes to the windows' queues, as from kvw_pump(). */
void kvw_wait(double timeout) {
    if (g_pumping || !g_looper) return;
    g_pumping = 1;
    double due = kvw_test_frames_due();
    if (due >= 0 && (timeout < 0 || due < timeout)) timeout = due;
    kvw_post_frame();
    kvw_poll(timeout);
    kvw_take_inbox();
    kvw_test_frames_fire();
    g_pumping = 0;
}

int kvw_window_poll_event(kvw_window *window, kvw_event *event) {
    if (!window) return 0;
    return kvw_pop(&window->queue, event);
}

void kvw_event_release(kvw_event *event) {
    free(event->text);
    event->text = NULL;
}

int kvw_key_modifiers(void) {
    return g_mods;
}

/* Java's to say (the Activity's Configuration). */
const char *kvw_system_theme(void) {
    return "unknown";
}

void kvw_window_set_allow_screensaver(kvw_window *window, int allow) {
    window->blocks_screensaver = !allow;
    kvw_ask_keep_screen_on();
}

/* MARK: - Window */

kvw_window *kvw_window_create(const kvw_window_config *config) {
    if (!kvw_init()) return NULL;
    kvw_window *window = (kvw_window *)calloc(1, sizeof(kvw_window));
    if (!window) return NULL;
    window->width = config->width > 0 ? config->width : 1;
    window->height = config->height > 0 ? config->height : 1;
    window->fullscreen = config->fullscreen != KVW_FULLSCREEN_OFF;
    window->hidden = config->state == KVW_STATE_HIDDEN;

    /* What the host said so far is for the windows there were. */
    kvw_take_inbox();
    kvw_window **last = &g_windows;
    while (*last) last = &(*last)->next;
    *last = window;
    if (window == g_windows) {
        /* The first: it is shown in the app's place to draw in, as that
           is by now. */
        ANativeWindow *native;
        int width, height;
        pthread_mutex_lock(&g_host_lock);
        native = g_host_native;
        width = g_host_width;
        height = g_host_height;
        if (native) ANativeWindow_acquire(native);
        pthread_mutex_unlock(&g_host_lock);
        kvw_window_place(window, native, width, height, 1);
        kvw_ask_fullscreen();
    }
    window->paused_width = window->width;
    window->paused_height = window->height;
    if (!window->hidden) kvw_push_type(&window->queue, KVW_EVENT_WINDOW_SHOWN);
    return window;
}

/* A test's reader, and with it the place to draw in that it made. */
static void kvw_reader_close(AImageReader *reader) {
    if (!reader) return;
    AImageReader_setImageListener(reader, NULL);
    AImageReader_delete(reader);
}

void kvw_window_destroy(kvw_window *window) {
    if (!window) return;
    int first = window == g_windows;
    kvw_window **link = &g_windows;
    while (*link && *link != window) link = &(*link)->next;
    if (*link) *link = window->next;

    kvw_queue_close(&window->queue);
    if (window->native) ANativeWindow_release(window->native);
    if (window->retired) ANativeWindow_release(window->retired);
    kvw_reader_close(window->reader);
    kvw_reader_close(window->retired_reader);
    free(window);

    kvw_refreshes_changed();
    kvw_ask_keep_screen_on();
    if (first && g_windows) {
        /* The next one is shown in the app's place to draw in now. */
        ANativeWindow *native;
        int width, height;
        pthread_mutex_lock(&g_host_lock);
        native = g_host_native;
        width = g_host_width;
        height = g_host_height;
        if (native) ANativeWindow_acquire(native);
        pthread_mutex_unlock(&g_host_lock);
        if (native) kvw_window_place(g_windows, native, width, height, 0);
        kvw_ask_text_input();
        kvw_ask_fullscreen();
    }
}

/* Nothing of the system's holds the loop here: neither is ever called. */
void kvw_window_set_resize_callback(kvw_window *window, kvw_resize_callback callback, void *userdata) {
    (void)window;
    (void)callback;
    (void)userdata;
}

void kvw_window_set_frame_callback(kvw_window *window, kvw_frame_callback callback, void *userdata) {
    (void)window;
    (void)callback;
    (void)userdata;
}

int kvw_window_set_frame_sync(kvw_window *window, int enabled) {
    if (!g_choreographer) return 0;
    window->frame_sync = enabled != 0;
    kvw_refreshes_changed();
    return 1;
}

/* The Choreographer tells every refresh, whatever is wanted. */
void kvw_set_frame_rate(double fps) {
    (void)fps;
}

double kvw_window_refresh_rate(kvw_window *window) {
    (void)window;
    int64_t told = atomic_load(&g_vsync_nanos);
    if (told > 0) return 1e9 / (double)told;
    if (g_cadence.count == 0) return 0;
    return 1.0 / kvw_cadence_period(&g_cadence, g_cadence.last);
}

void *kvw_window_surface_handle(kvw_window *window) {
    return window->native;
}

void *kvw_window_native(kvw_window *window) {
    return window->native;
}

void kvw_window_metrics(kvw_window *window, kvw_metrics *metrics) {
    metrics->width = metrics->pixel_width = window->width;
    metrics->height = metrics->pixel_height = window->height;
    metrics->density = 1.0;
    metrics->display_scale = 1.0;
    metrics->x = 0;
    metrics->y = 0;
}

void kvw_window_mouse_position(kvw_window *window, double *x, double *y) {
    *x = window->pointer_x;
    *y = window->pointer_y;
}

/* MARK: - Commands */

/* A window here has no title, border, place or size of its own. */
void kvw_window_set_title(kvw_window *window, const char *title) {
    (void)window;
    (void)title;
}

void kvw_window_set_size(kvw_window *window, int width, int height) {
    (void)window;
    (void)width;
    (void)height;
}

void kvw_window_set_position(kvw_window *window, int x, int y) {
    (void)window;
    (void)x;
    (void)y;
}

void kvw_window_set_minimum_size(kvw_window *window, int width, int height) {
    (void)window;
    (void)width;
    (void)height;
}

void kvw_window_set_borderless(kvw_window *window, int borderless) {
    (void)window;
    (void)borderless;
}

void kvw_window_set_always_on_top(kvw_window *window, int on_top) {
    (void)window;
    (void)on_top;
}

void kvw_window_minimize(kvw_window *window) {
    (void)window;
}

void kvw_window_maximize(kvw_window *window) {
    (void)window;
}

void kvw_window_restore(kvw_window *window) {
    (void)window;
}

void kvw_window_raise(kvw_window *window) {
    (void)window;
}

/* Full screen is without the system's bars over the window. */
void kvw_window_set_fullscreen(kvw_window *window, kvw_fullscreen_mode mode) {
    int fullscreen = mode != KVW_FULLSCREEN_OFF;
    if (fullscreen == window->fullscreen) return;
    window->fullscreen = fullscreen;
    if (window == g_windows) kvw_ask_fullscreen();
}

/* What is in the place to draw in is all the system shows of the app. */
int kvw_window_set_opacity(kvw_window *window, double opacity) {
    (void)window;
    (void)opacity;
    return 0;
}

double kvw_window_get_opacity(kvw_window *window) {
    (void)window;
    return 1.0;
}

/* Shown or not is the Activity's: these only say what was asked. */
void kvw_window_show(kvw_window *window) {
    if (!window->hidden) return;
    window->hidden = 0;
    kvw_push_type(&window->queue, KVW_EVENT_WINDOW_SHOWN);
}

void kvw_window_hide(kvw_window *window) {
    if (window->hidden) return;
    window->hidden = 1;
    kvw_push_type(&window->queue, KVW_EVENT_WINDOW_HIDDEN);
}

/* The app's icon is the one of its package. */
int kvw_window_set_icon(kvw_window *window, const char *path) {
    (void)window;
    (void)path;
    return 0;
}

/* No cursor of the app's own. */
void kvw_window_set_cursor_visible(kvw_window *window, int visible) {
    (void)window;
    (void)visible;
}

int kvw_window_set_cursor(kvw_window *window, const char *name) {
    (void)window;
    (void)name;
    return 0;
}

void kvw_window_grab_mouse(kvw_window *window, int grab) {
    (void)window;
    (void)grab;
}

/* On: the host shows the system's keyboard, and hands on what it commits. */
void kvw_window_set_text_input(kvw_window *window, int active) {
    active = active != 0;
    if (window->text_input == active) return;
    window->text_input = active;
    window->keyboard_was_up = 0;
    if (window == g_windows) kvw_ask_text_input();
}

/* Not once the user has put the keyboard away. */
int kvw_window_text_input_active(kvw_window *window) {
    return window->text_input;
}

double kvw_window_keyboard_height(kvw_window *window) {
    return window->keyboard_height;
}

/* MARK: - Clipboard */

/* The system's clipboard is Java's (ClipboardManager), which Kivy's own
   clipboard for Android asks. Here only the one a test keeps for itself. */
static int g_private_clipboard = 0;
static char *g_private_text = NULL;

void kvw_clipboard_use_private(int private_clipboard) {
    g_private_clipboard = private_clipboard != 0;
    if (!g_private_clipboard) {
        free(g_private_text);
        g_private_text = NULL;
    }
}

int kvw_clipboard_has_text(void) {
    return g_private_clipboard && g_private_text && *g_private_text;
}

char *kvw_clipboard_get_text(void) {
    return g_private_clipboard && g_private_text ? strdup(g_private_text) : NULL;
}

void kvw_clipboard_free(char *text) {
    free(text);
}

int kvw_clipboard_set_text(const char *text) {
    if (!g_private_clipboard || !text) return 0;
    char *copy = strdup(text);
    if (!copy) return 0;
    free(g_private_text);
    g_private_text = copy;
    return 1;
}

/* MARK: - Tests */

/* Takes what the swapchain hands over, so that it is given the next: nobody
   else reads from a test's place to draw in. On a thread of the reader's. */
static void kvw_reader_image(void *context, AImageReader *reader) {
    AImage *image = NULL;
    (void)context;
    if (AImageReader_acquireLatestImage(reader, &image) == AMEDIA_OK && image) AImage_delete(image);
}

/* A place to draw in that no Activity gave: an image reader's, shown
   nowhere. Another one each time, and none for a size of nothing. */
static int kvw_test_place(kvw_window *window, int width, int height) {
    AImageReader *reader = NULL;
    ANativeWindow *native = NULL;
    if (width > 0 && height > 0) {
        AImageReader_ImageListener listener = {NULL, kvw_reader_image};
        if (AImageReader_new(width, height, AIMAGE_FORMAT_RGBA_8888, 3, &reader) != AMEDIA_OK || !reader) return 0;
        if (AImageReader_getWindow(reader, &native) != AMEDIA_OK || !native) {
            AImageReader_delete(reader);
            return 0;
        }
        AImageReader_setImageListener(reader, &listener);
        ANativeWindow_acquire(native);
    }
    /* The one before is drawn in until the event below is read. */
    kvw_reader_close(window->retired_reader);
    window->retired_reader = window->reader;
    window->reader = reader;
    kvw_window_place(window, native, width, height, 0);
    return 1;
}

int kvw_window_test_event(kvw_window *window, const char *kind, double x, double y, int a, int b, const char *text) {
    if (!strcmp(kind, "surface")) return kvw_test_place(window, (int)x, (int)y);

    if (!strcmp(kind, "activity")) {
        kvw_give_activity(a);
        return 1;
    }

    if (!strcmp(kind, "framesync")) {
        /* The display's own refreshes stop: the test's are the only ones. */
        window->test_ticks = a != 0;
        kvw_refreshes_changed();
        g_frame_ticked = 0;
        g_frame_taken = 0;
        pthread_mutex_lock(&g_told_lock);
        g_told_new = 0;
        g_told_taken = 0;
        pthread_mutex_unlock(&g_told_lock);
        return 1;
    }

    if (!strcmp(kind, "frame")) {
        double period = x > 0 ? x : 1.0 / 60;
        if (y <= 0) {
            kvw_frame frame = {kvw_now() + period, period};
            kvw_refreshed(frame);
            return 1;
        }
        /* It comes while kvw_wait_frame() waits. */
        for (size_t index = 0; index < sizeof g_test_frames / sizeof g_test_frames[0]; index++) {
            if (g_test_frames[index].waiting) continue;
            g_test_frames[index].waiting = 1;
            g_test_frames[index].due = kvw_now() + y;
            g_test_frames[index].period = period;
            return 1;
        }
        return 0;
    }

    if (!strncmp(kind, "finger", 6)) {
        int action;
        if (!strcmp(kind, "fingerdown")) {
            action = AMOTION_EVENT_ACTION_DOWN;
        } else if (!strcmp(kind, "fingermove")) {
            action = AMOTION_EVENT_ACTION_MOVE;
        } else if (!strcmp(kind, "fingerup")) {
            action = AMOTION_EVENT_ACTION_UP;
        } else {
            return 0;
        }
        kvw_give_touch(window, action, a, x, y, 1.0);
        return 1;
    }

    if (!strcmp(kind, "keyboard")) {
        kvw_give_keyboard(window, y);
        return 1;
    }

    if (!strcmp(kind, "keydown") || !strcmp(kind, "keyup")) {
        int down = !strcmp(kind, "keydown");
        kvw_give_key(window, down ? AKEY_EVENT_ACTION_DOWN : AKEY_EVENT_ACTION_UP, a, kvw_android_meta(b), 0);
        /* What the key types, as the system's keyboard would commit it. */
        if (down && text && *text) kvw_give_text(window, text);
        return 1;
    }
    return 0;
}
