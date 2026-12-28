/*
 * _window_vulkan_android.h - what the app's host tells the window on Android.
 *
 * Android gives an app its place to draw in, its touches, its keys and what
 * happens to it through the Activity, in Java. Nothing of Java is in the
 * window (_window_vulkan_android.c): whoever runs Python in the app, its
 * host, has the Activity and hands on what it is told, through these.
 *
 * The host gets them from Python, once it runs:
 *
 *   const kvw_android_host *host = (const kvw_android_host *)PyCapsule_Import(
 *       "kivy_vk.core.window._window_vulkan.host", 0);
 *
 * and may keep them for as long as the process lives. Each is called from
 * any thread, with or without the GIL, and before there is a window: what
 * was said last is what a window starts from.
 *
 * Python runs on a thread of its own, not the Activity's: the window waits
 * on that thread for the display's refreshes.
 *
 * The numbers are Android's (MotionEvent's actions, KeyEvent's key codes
 * and meta states), so that a callback of the Activity hands on what it was
 * given.
 */

#ifndef KIVY_WINDOW_VULKAN_ANDROID_H
#define KIVY_WINDOW_VULKAN_ANDROID_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ANativeWindow;

/* What happens to the Activity, for kvw_android_host.activity. */
enum {
    KVW_ANDROID_RESUMED = 1,    /* onResume */
    KVW_ANDROID_PAUSED,         /* onPause */
    KVW_ANDROID_FOCUS_GAINED,   /* onWindowFocusChanged(true) */
    KVW_ANDROID_FOCUS_LOST,     /* onWindowFocusChanged(false) */
    KVW_ANDROID_DESTROYED       /* onDestroy: the app ends */
};

/* What the window asks of the host. Each is called on the thread that runs
   Python, and may be NULL. */
typedef struct kvw_android_requests {
    void *userdata;
    /* The system's keyboard is wanted (1) or not (0). */
    void (*text_input)(void *userdata, int active);
    /* The display stays on (1) or may sleep (0). */
    void (*keep_screen_on)(void *userdata, int on);
    /* Without the system's bars over the window (1) or with them (0). */
    void (*fullscreen)(void *userdata, int fullscreen);
} kvw_android_requests;

typedef struct kvw_android_host {
    /* sizeof(kvw_android_host) as the window was built: later versions add
       at the end only. */
    size_t size;

    /* The place to draw in: each time there is one (surfaceCreated), each
       time it is another size (surfaceChanged), and NULL when it is gone
       (surfaceDestroyed). `window` is ANativeWindow_fromSurface()'s, which
       the host may release as soon as this returns. The size is in pixels;
       0 for the window's own. */
    void (*surface)(struct ANativeWindow *window, int width, int height);

    /* KVW_ANDROID_*. */
    void (*activity)(int state);

    /* A pointer of a MotionEvent: its masked action, its id, where it is in
       the place to draw in, in pixels, and its pressure. A move is told for
       each pointer of the event. */
    void (*touch)(int action, int pointer_id, double x, double y, double pressure);

    /* A KeyEvent: its action, key code, meta state and repeat count. */
    void (*key)(int action, int key_code, int meta_state, int repeat_count);

    /* What was typed, as the system's keyboard commits it; UTF-8. */
    void (*text)(const char *utf8);

    /* How much of the place to draw in the system's keyboard covers, from
       the bottom, in pixels; 0 when it is put away. */
    void (*keyboard)(double height);

    /* How the window asks things of the host; copied. NULL for nobody to
       ask. What is wanted by then is asked again. */
    void (*requests)(const kvw_android_requests *requests);
} kvw_android_host;

#ifdef __cplusplus
}
#endif

#endif /* KIVY_WINDOW_VULKAN_ANDROID_H */
