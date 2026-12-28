/*
 * _window_vulkan_queue.h - what the implementations of
 * _window_vulkan_implem.h share: a window's event queue, and SDL's key
 * numbers.
 *
 * Nothing of a platform is in here. Included by one file of a platform, so
 * everything is static.
 */

#ifndef KIVY_WINDOW_VULKAN_QUEUE_H
#define KIVY_WINDOW_VULKAN_QUEUE_H

#include <stdlib.h>
#include <string.h>

#include "_window_vulkan_implem.h"

#if defined(__GNUC__)
#define KVW_UNUSED __attribute__((unused))
#else
#define KVW_UNUSED
#endif

/* MARK: - Event queue */

/* One per window: an event belongs to the window it happened in, and each
   is read by its own Kivy window. Not for two threads at once. */
typedef struct kvw_queue {
    kvw_event *events;
    size_t count, capacity, head;
    int closed; /* the window is gone: what still arrives is dropped */
} kvw_queue;

KVW_UNUSED static void kvw_push(kvw_queue *queue, kvw_event event) {
    if (!queue || queue->closed) {
        free(event.text);
        return;
    }
    if (queue->head == queue->count) queue->head = queue->count = 0;
    if (queue->count == queue->capacity) {
        size_t capacity = queue->capacity ? queue->capacity * 2 : 64;
        kvw_event *grown = (kvw_event *)realloc(queue->events, capacity * sizeof(kvw_event));
        if (!grown) {
            free(event.text);
            return;
        }
        queue->events = grown;
        queue->capacity = capacity;
    }
    queue->events[queue->count++] = event;
}

KVW_UNUSED static int kvw_pop(kvw_queue *queue, kvw_event *event) {
    if (!queue || queue->head == queue->count) return 0;
    *event = queue->events[queue->head++];
    return 1;
}

KVW_UNUSED static void kvw_queue_close(kvw_queue *queue) {
    for (size_t index = queue->head; index < queue->count; index++) free(queue->events[index].text);
    free(queue->events);
    queue->events = NULL;
    queue->count = queue->capacity = queue->head = 0;
    queue->closed = 1;
}

KVW_UNUSED static void kvw_push_type(kvw_queue *queue, kvw_event_type type) {
    kvw_event event;
    memset(&event, 0, sizeof event);
    event.type = type;
    kvw_push(queue, event);
}

KVW_UNUSED static void kvw_push_size(kvw_queue *queue, kvw_event_type type, int a, int b) {
    kvw_event event;
    memset(&event, 0, sizeof event);
    event.type = type;
    event.a = a;
    event.b = b;
    kvw_push(queue, event);
}

/* `utf8` is copied. */
KVW_UNUSED static void kvw_push_utf8(kvw_queue *queue, kvw_event_type type, const char *utf8, int a, int b) {
    kvw_event event;
    memset(&event, 0, sizeof event);
    event.type = type;
    event.a = a;
    event.b = b;
    event.text = strdup(utf8 ? utf8 : "");
    kvw_push(queue, event);
}

KVW_UNUSED static void kvw_push_key(kvw_queue *queue, kvw_event_type type, int keycode, int scancode, int mod, int repeat) {
    kvw_event event;
    memset(&event, 0, sizeof event);
    event.type = type;
    event.a = keycode;
    event.b = scancode;
    event.c = mod;
    event.d = repeat ? 1 : 0;
    kvw_push(queue, event);
}

/* MARK: - Keys */

/* SDL's scan codes are USB HID usages. A scan code as SDL's key code when
   the key types no character. */
#define KVW_SCANCODE_TO_KEY(scancode) ((scancode) | (1 << 30))

/* Keys that type a character: letters, digits, punctuation. */
KVW_UNUSED static int kvw_scancode_types(int scancode) {
    return (scancode >= 4 && scancode <= 39) || (scancode >= 45 && scancode <= 56) || scancode == 100;
}

/* SDL's key code of the keys that edit, whatever the layout; 0 for any
   other key. */
KVW_UNUSED static int kvw_editing_keycode(int scancode) {
    switch (scancode) {
    case 40: return 13;   /* return */
    case 41: return 27;   /* escape */
    case 42: return 8;    /* backspace */
    case 43: return 9;    /* tab */
    case 44: return 32;   /* space */
    case 76: return 127;  /* forward delete */
    default: return 0;
    }
}

/* The modifier a scan code is (KVW_MOD_*); 0 for any other key. */
KVW_UNUSED static int kvw_scancode_modifier(int scancode) {
    switch (scancode) {
    case 224: return KVW_MOD_LCTRL;
    case 225: return KVW_MOD_LSHIFT;
    case 226: return KVW_MOD_LALT;
    case 227: return KVW_MOD_LGUI;
    case 228: return KVW_MOD_RCTRL;
    case 229: return KVW_MOD_RSHIFT;
    case 230: return KVW_MOD_RALT;
    case 231: return KVW_MOD_RGUI;
    default: return 0;
    }
}

#endif /* KIVY_WINDOW_VULKAN_QUEUE_H */
