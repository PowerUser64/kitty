//========================================================================
// GLFW 3.4 Wayland - www.glfw.org
//------------------------------------------------------------------------
// Copyright (c) 2014 Jonas Ådahl <jadahl@gmail.com>
//
// This software is provided 'as-is', without any express or implied
// warranty. In no event will the authors be held liable for any damages
// arising from the use of this software.
//
// Permission is granted to anyone to use this software for any purpose,
// including commercial applications, and to alter it and redistribute it
// freely, subject to the following restrictions:
//
// 1. The origin of this software must not be misrepresented; you must not
//    claim that you wrote the original software. If you use this software
//    in a product, an acknowledgment in the product documentation would
//    be appreciated but is not required.
//
// 2. Altered source versions must be plainly marked as such, and must not
//    be misrepresented as being the original software.
//
// 3. This notice may not be removed or altered from any source
//    distribution.
//
//========================================================================
// It is fine to use C99 in this file because it will not be built with VS
//========================================================================

#define _GNU_SOURCE
#include "internal.h"
#include "backend_utils.h"
#include "wl_client_side_decorations.h"
#include "linux_desktop_settings.h"
#include "../kitty/monotonic.h"
#include "wl_text_input.h"
#include "wayland-text-input-unstable-v3-client-protocol.h"
#include "wayland-pointer-gestures-unstable-v1-client-protocol.h"
#include "wayland-input-timestamps-unstable-v1-client-protocol.h"

#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <wayland-client.h>
#include <stdio.h>
// errno.h needed for BSD code paths
#include <errno.h>
// Needed for the BTN_* defines
#ifdef __has_include
#if __has_include(<linux/input.h>)
#include <linux/input.h>
#elif __has_include(<dev/evdev/input.h>)
#include <dev/evdev/input.h>
#endif
#else
#include <linux/input.h>
#endif

#define debug debug_rendering

#define x window->wl.allCursorPosX
#define y window->wl.allCursorPosY

static _GLFWwindow *
get_window_from_surface(struct wl_surface *surface) {
    if (!surface) return NULL;
    _GLFWwindow *ans = wl_surface_get_user_data(surface);
    if (ans) {
        const _GLFWwindow *w = _glfw.windowListHead;
        while (w) {
            if (w == ans) return ans;
            w = w->next;
        }
    }
    return NULL;
}

static void
pointerHandleEnter(void *data UNUSED, struct wl_pointer *pointer UNUSED, uint32_t serial, struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy) {
    _GLFWwindow *window = get_window_from_surface(surface);
    if (!window) return;
    _glfw.wl.serial = serial;
    _glfw.wl.input_serial = serial;
    _glfw.wl.pointer_serial = serial;
    _glfw.wl.pointer_enter_serial = serial;
    _glfw.wl.pointerFocus = window;
    window->wl.allCursorPosX = wl_fixed_to_double(sx);
    window->wl.allCursorPosY = wl_fixed_to_double(sy);
    if (surface != window->wl.surface) {
        csd_handle_pointer_event(window, -2, -2, surface);
    } else {
        window->wl.decorations.focus = CENTRAL_WINDOW;
        window->wl.hovered = true;
        window->wl.cursorPosX = x;
        window->wl.cursorPosY = y;
        _glfwPlatformSetCursor(window, window->wl.currentCursor);
        _glfwInputCursorEnter(window, true);
    }
}

static void
pointerHandleLeave(void *data UNUSED, struct wl_pointer *pointer UNUSED, uint32_t serial, struct wl_surface *surface) {
    // The pointer never leaves the surface during an implicit grab, so a
    // leave event means any implicit grab is over (e.g. the compositor took
    // over the pointer for drag-and-drop). The matching button releases will
    // never be delivered to us.
    _glfw.wl.pointer_button_count = 0;
    // A DND grab taking over the pointer sends a leave, making this the
    // earliest proof that a just requested start_drag was accepted.
    _glfwWaylandConfirmDragSession();
    _GLFWwindow *window = _glfw.wl.pointerFocus;
    if (!window) return;
    _glfw.wl.serial = serial;
    _glfw.wl.pointerFocus = NULL;
    if (window->wl.scroll_gesture_in_progress) {
        // The end of the gesture will not be delivered to this window
        window->wl.scroll_gesture_in_progress = false;
        _glfwInputScroll(
            window,
            &(GLFWScrollEvent){
                .phase = GLFW_SCROLL_PHASE_CANCELLED,
                .source = window->wl.prev_frame_scroll_source,
                .offset_type = window->wl.prev_frame_offset_type,
                .direction_inverted = window->wl.prev_frame_direction_inverted,
                .keyboard_modifiers = _glfw.wl.xkb.states.modifiers});
    }
    if (window->wl.surface == surface) {
        window->wl.hovered = false;
        _glfwInputReleaseHeldMouseButtons(window);
        _glfwInputCursorEnter(window, false);
        _glfw.wl.cursorPreviousShape = GLFW_INVALID_CURSOR;
    } else csd_handle_pointer_event(window, -3, -3, surface);
}

// Converts the time of a wl_pointer event to monotonic() time, using the high
// resolution time from the input timestamps protocol, if it was sent for this
// event. Must be called for every wl_pointer event that carries a time, as the
// high resolution time belongs to the next such event.
static monotonic_t
pointer_event_time(uint32_t time_ms) {
    if (_glfw.wl.pointer_hires_time.pending) {
        _glfw.wl.pointer_hires_time.pending = false;
        // Check that it is for this event, the millisecond time may be rounded
        // rather than truncated
        const uint32_t hires_ms = (uint32_t)(_glfw.wl.pointer_hires_time.time_ns / 1000000u);
        if (hires_ms - time_ms <= 1u || time_ms - hires_ms <= 1u) return event_time_ns_to_monotonic(_glfw.wl.pointer_hires_time.time_ns);
    }
    return event_time_ms_to_monotonic(time_ms);
}

static void
pointerTimestampsHandleTimestamp(
    void *data UNUSED, struct zwp_input_timestamps_v1 *timestamps UNUSED, uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec) {
    if (tv_nsec > 999999999u) return;
    const uint64_t secs = ((uint64_t)tv_sec_hi << 32) | tv_sec_lo;
    if (secs > UINT64_MAX / 1000000000u - 1) return;
    _glfw.wl.pointer_hires_time.time_ns = secs * 1000000000u + tv_nsec;
    _glfw.wl.pointer_hires_time.pending = true;
}

static const struct zwp_input_timestamps_v1_listener pointerTimestampsListener = {
    .timestamp = pointerTimestampsHandleTimestamp,
};

static void
pointerHandleMotion(void *data UNUSED, struct wl_pointer *pointer UNUSED, uint32_t time, wl_fixed_t sx, wl_fixed_t sy) {
    const monotonic_t t = pointer_event_time(time);
    _GLFWwindow *window = _glfw.wl.pointerFocus;
    if (!window || window->cursorMode == GLFW_CURSOR_DISABLED) return;
    window->wl.allCursorPosX = wl_fixed_to_double(sx);
    window->wl.allCursorPosY = wl_fixed_to_double(sy);
    if (window->wl.decorations.focus != CENTRAL_WINDOW) {
        csd_handle_pointer_event(window, -1, -1, NULL);
    } else {
        window->wl.cursorPosX = x;
        window->wl.cursorPosY = y;
        _glfwInputCursorPos(window, x, y, t);
        _glfw.wl.cursorPreviousShape = GLFW_INVALID_CURSOR;
    }
}

static void
pointerHandleButton(void *data UNUSED, struct wl_pointer *pointer UNUSED, uint32_t serial, uint32_t time, uint32_t button, uint32_t state) {
    const monotonic_t t = pointer_event_time(time);
    glfw_cancel_momentum_scroll();
    _glfw.wl.serial = serial;
    _glfw.wl.input_serial = serial;
    _glfw.wl.pointer_serial = serial;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        if (_glfw.wl.pointer_button_count++ == 0) _glfw.wl.pointer_grab_serial = serial;
    } else if (_glfw.wl.pointer_button_count > 0) _glfw.wl.pointer_button_count--;

    _GLFWwindow *window = _glfw.wl.pointerFocus;
    if (!window) return;
    if (window->wl.decorations.focus != CENTRAL_WINDOW) {
        csd_handle_pointer_event(window, button, state, NULL);
        return;
    }
    /* Makes left, right and middle 0, 1 and 2. Overall order follows evdev
     * codes. */
    int glfwButton = button - BTN_LEFT;
    _glfwInputMouseClick(window, glfwButton, state == WL_POINTER_BUTTON_STATE_PRESSED ? GLFW_PRESS : GLFW_RELEASE, _glfw.wl.xkb.states.modifiers, t);
}
#undef x
#undef y

#define info (window->wl.pointer_curr_axis_info)

static void
pointer_handle_axis_common(enum _GLFWWaylandAxisEvent type, uint32_t axis, wl_fixed_t value) {
    _GLFWwindow *window = _glfw.wl.pointerFocus;
    if (!window || window->wl.decorations.focus != CENTRAL_WINDOW) return;
    float fval = (float)wl_fixed_to_double(value);

#define CASE(type, type_const, axis, fval)                      \
    case type_const:                                            \
        if (info.type.axis##_axis_type == AXIS_EVENT_UNKNOWN) { \
            info.type.axis##_axis_type = type_const;            \
            info.type.axis = 0.f;                               \
        }                                                       \
        info.type.axis += fval;                                 \
        break;

    if (window) {
        switch ((enum wl_pointer_axis)axis) {
            case WL_POINTER_AXIS_VERTICAL_SCROLL:
                switch (type) {
                    case AXIS_EVENT_UNKNOWN:
                        break;
                        CASE(discrete, AXIS_EVENT_DISCRETE, y, -fval);     // wheel event
                        CASE(discrete, AXIS_EVENT_VALUE120, y, -fval);     // wheel event higher res than plain discrete
                        CASE(continuous, AXIS_EVENT_CONTINUOUS, y, -fval); // touchpad, etc. high res
                }
                break;
            case WL_POINTER_AXIS_HORIZONTAL_SCROLL:
                switch (type) {
                    case AXIS_EVENT_UNKNOWN:
                        break;
                        CASE(discrete, AXIS_EVENT_DISCRETE, x, fval);     // wheel event
                        CASE(discrete, AXIS_EVENT_VALUE120, x, fval);     // wheel event higher res than plain discrete
                        CASE(continuous, AXIS_EVENT_CONTINUOUS, x, fval); // touchpad, etc. high res
                }
                break;
        }
    }
#undef CASE
}

static void
pointer_handle_axis(void *data UNUSED, struct wl_pointer *pointer UNUSED, uint32_t time, uint32_t axis, wl_fixed_t value) {
    const monotonic_t t = pointer_event_time(time);
    _GLFWwindow *window = _glfw.wl.pointerFocus;
    if (!window) return;
    info.time = t;
    pointer_handle_axis_common(AXIS_EVENT_CONTINUOUS, axis, value);
}

static void
pointer_handle_frame(void *data UNUSED, struct wl_pointer *pointer UNUSED) {
    _GLFWwindow *window = _glfw.wl.pointerFocus;
    if (!window) return;
    // A frame without a timed event, for example, with only axis_source, happens now
    GLFWScrollEvent ev = {.keyboard_modifiers = _glfw.wl.xkb.states.modifiers, .timestamp = info.time ? info.time : monotonic()};
    bool found = false;

    if (info.discrete.y_axis_type != AXIS_EVENT_UNKNOWN) {
        ev.unscaled.y = info.discrete.y;
        if (info.discrete.y_axis_type == AXIS_EVENT_VALUE120) ev.offset_type = GLFW_SCROLL_OFFEST_V120;
        found = true;
    } else if (info.continuous.y_axis_type != AXIS_EVENT_UNKNOWN) {
        ev.offset_type = GLFW_SCROLL_OFFEST_HIGHRES;
        ev.unscaled.y = info.continuous.y;
        found = true;
    }

    if (info.discrete.x_axis_type != AXIS_EVENT_UNKNOWN) {
        ev.unscaled.x = info.discrete.x;
        if (info.discrete.x_axis_type == AXIS_EVENT_VALUE120) ev.offset_type = GLFW_SCROLL_OFFEST_V120;
        found = true;
    } else if (info.continuous.x_axis_type != AXIS_EVENT_UNKNOWN) {
        ev.offset_type = GLFW_SCROLL_OFFEST_HIGHRES;
        ev.unscaled.x = info.continuous.x;
        found = true;
    }
    bool stopped = info.y_stop_received || info.x_stop_received;
    if (!found && stopped) ev.offset_type = window->wl.prev_frame_offset_type;
    if (info.source_received) {
        switch (info.source_type) {
            case WL_POINTER_AXIS_SOURCE_WHEEL: ev.source = GLFW_SCROLL_SOURCE_WHEEL; break;
            case WL_POINTER_AXIS_SOURCE_FINGER: ev.source = GLFW_SCROLL_SOURCE_FINGER; break;
            case WL_POINTER_AXIS_SOURCE_CONTINUOUS: ev.source = GLFW_SCROLL_SOURCE_CONTINUOUS; break;
            case WL_POINTER_AXIS_SOURCE_WHEEL_TILT: ev.source = GLFW_SCROLL_SOURCE_WHEEL_TILT; break;
            default: ev.source = GLFW_SCROLL_SOURCE_UNKNOWN; break;
        }
    } else if (!found) ev.source = window->wl.prev_frame_scroll_source;
    ev.direction_inverted = info.direction_inverted_received ? info.direction_inverted : window->wl.prev_frame_direction_inverted;
    // Only finger and continuous sources send axis_stop, so only they have gestures
    if (ev.source == GLFW_SCROLL_SOURCE_FINGER || ev.source == GLFW_SCROLL_SOURCE_CONTINUOUS) {
        if (stopped) {
            ev.phase = GLFW_SCROLL_PHASE_ENDED;
            window->wl.scroll_gesture_in_progress = false;
        } else if (found) {
            ev.phase = window->wl.scroll_gesture_in_progress ? GLFW_SCROLL_PHASE_CHANGED : GLFW_SCROLL_PHASE_BEGAN;
            window->wl.scroll_gesture_in_progress = true;
        }
    }
    ev.unscaled.x *= -1;
    const double scale = ev.offset_type == GLFW_SCROLL_OFFEST_HIGHRES ? _glfwWaylandWindowScale(window) : 1;
    ev.x_offset = scale * ev.unscaled.x;
    ev.y_offset = scale * ev.unscaled.y;
    glfw_handle_scroll_event_for_momentum(window, &ev, stopped, info.source_type == WL_POINTER_AXIS_SOURCE_FINGER);
    if (found || info.source_received) {
        if (found) window->wl.prev_frame_offset_type = ev.offset_type;
        window->wl.prev_frame_scroll_source = ev.source;
        window->wl.prev_frame_direction_inverted = ev.direction_inverted;
    }
    /* clear pointer_curr_axis_info for next frame */
    memset(&info, 0, sizeof(info));
}

static void
pointer_handle_axis_source(void *data UNUSED, struct wl_pointer *pointer UNUSED, uint32_t source) {
    _GLFWwindow *window = _glfw.wl.pointerFocus;
    if (!window) return;
    info.source_type = source;
    info.source_received = true;
}

static void
pointer_handle_axis_stop(void *data UNUSED, struct wl_pointer *wl_pointer UNUSED, uint32_t time, uint32_t axis) {
    const monotonic_t t = pointer_event_time(time);
    _GLFWwindow *window = _glfw.wl.pointerFocus;
    if (!window) return;
    info.time = t;
    switch (axis) {
        case WL_POINTER_AXIS_VERTICAL_SCROLL: info.y_stop_received = true; break;
        case WL_POINTER_AXIS_HORIZONTAL_SCROLL: info.x_stop_received = true; break;
    }
}


static void
pointer_handle_axis_discrete(void *data UNUSED, struct wl_pointer *pointer UNUSED, uint32_t axis, int32_t discrete) {
    pointer_handle_axis_common(AXIS_EVENT_DISCRETE, axis, wl_fixed_from_int(discrete));
}

static void
pointer_handle_axis_value120(void *data UNUSED, struct wl_pointer *pointer UNUSED, uint32_t axis, int32_t value120) {
    pointer_handle_axis_common(AXIS_EVENT_VALUE120, axis, wl_fixed_from_int(value120));
}

static void
pointer_handle_axis_relative_direction(void *data UNUSED, struct wl_pointer *pointer UNUSED, uint32_t axis UNUSED, uint32_t axis_relative_direction) {
    _GLFWwindow *window = _glfw.wl.pointerFocus;
    if (!window) return;
    info.direction_inverted_received = true;
    if (axis_relative_direction == WL_POINTER_AXIS_RELATIVE_DIRECTION_INVERTED) info.direction_inverted = true;
}

#undef info
static const struct wl_pointer_listener pointerListener = {
    .enter = pointerHandleEnter,
    .leave = pointerHandleLeave,
    .motion = pointerHandleMotion,
    .button = pointerHandleButton,

    .axis = pointer_handle_axis,
    .frame = pointer_handle_frame,
    .axis_source = pointer_handle_axis_source,
    .axis_stop = pointer_handle_axis_stop,
    .axis_discrete = pointer_handle_axis_discrete,
#ifdef WL_POINTER_AXIS_VALUE120_SINCE_VERSION
    .axis_value120 = pointer_handle_axis_value120,
#endif
#ifdef WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION
    .axis_relative_direction = pointer_handle_axis_relative_direction,
#endif
};

#define touch (_glfw.wl.touch_state)

static ssize_t
touch_point_index(int32_t id) {
    for (size_t i = 0; i < touch.count; i++)
        if (touch.points[i].id == id) return i;
    return -1;
}

static void
touch_record_time(uint32_t time) {
    touch.last_event_time = time;
    touch.has_event_time = true;
}

// Converts the time of the last wl_touch event to monotonic() time
static monotonic_t
touch_event_timestamp(void) {
    return touch.has_event_time ? event_time_ms_to_monotonic(touch.last_event_time) : monotonic();
}

static bool
touch_point_is_tap(const _GLFWWaylandTouchPoint *p) {
    return p->pressed_in_frame && p->state == GLFW_TOUCH_POINT_RELEASED;
}

typedef enum TouchReportMode {
    // Every point in its own state
    TOUCH_REPORT_OWN_STATE,
    // The points that were pressed and released in this frame as pressed, the
    // rest in their own state
    TOUCH_REPORT_TAPS_AS_PRESSED,
    // The points that were pressed and released in this frame as released, the
    // rest as stationary, as they were reported by TOUCH_REPORT_TAPS_AS_PRESSED
    TOUCH_REPORT_TAPS_AS_RELEASED,
    // Only the points the window has heard of, all as released
    TOUCH_REPORT_CANCELED,
} TouchReportMode;

// Sends one window the points it owns, in the given event type, with their
// states decided by mode
static void
touch_send_to_window(GLFWid window_id, GLFWTouchEventType type, TouchReportMode mode, monotonic_t timestamp) {
    _GLFWwindow *window = _glfwWindowForId(window_id);
    if (!window) return;
    GLFWTouchPoint points[arraysz(touch.points)];
    size_t n = 0;
    for (size_t i = 0; i < touch.count; i++) {
        const _GLFWWaylandTouchPoint *p = touch.points + i;
        if (p->window_id != window_id) continue;
        GLFWTouchPointState state = p->state;
        switch (mode) {
            case TOUCH_REPORT_OWN_STATE: break;
            case TOUCH_REPORT_TAPS_AS_PRESSED:
                if (touch_point_is_tap(p)) state = GLFW_TOUCH_POINT_PRESSED;
                break;
            case TOUCH_REPORT_TAPS_AS_RELEASED:
                if (!touch_point_is_tap(p)) state = GLFW_TOUCH_POINT_STATIONARY;
                break;
            case TOUCH_REPORT_CANCELED:
                if (p->pressed_in_frame) continue;
                state = GLFW_TOUCH_POINT_RELEASED;
                break;
        }
        points[n++] = (GLFWTouchPoint){.id = p->id, .state = state, .x = p->x, .y = p->y};
    }
    if (!n) return;
    GLFWTouchEvent ev = {.type = type, .keyboard_modifiers = _glfw.wl.xkb.states.modifiers, .timestamp = timestamp, .num_points = n, .points = points};
    _glfwInputTouch(window, &ev);
}

static void touchHandleFrame(void *data, struct wl_touch *wl_touch);

static void
touchHandleDown(
    void *data UNUSED, struct wl_touch *wl_touch UNUSED, uint32_t serial, uint32_t time, struct wl_surface *surface, int32_t id, wl_fixed_t sx, wl_fixed_t sy) {
    // The id of a point is released by its up event and may be reused by a
    // down in the same frame, so finish off the released point before
    // accepting the new one
    const ssize_t existing = touch_point_index(id);
    if (existing > -1 && touch.points[existing].state == GLFW_TOUCH_POINT_RELEASED) touchHandleFrame(data, wl_touch);
    // A finger landing stops any scroll that is coasting, as on every touch system
    glfw_cancel_momentum_scroll();
    csd_drop_stale_touch(id);
    _GLFWwindow *window = get_window_from_surface(surface);
    if (!window) return;
    if (surface != window->wl.surface) {
        if (csd_handle_touch_down(window, surface, id, serial, wl_fixed_to_double(sx), wl_fixed_to_double(sy))) {
            _glfw.wl.serial = serial;
            _glfw.wl.input_serial = serial;
            _glfw.wl.pointer_serial = serial;
        }
        return;
    }
    if (touch.count >= arraysz(touch.points) || touch_point_index(id) > -1) return;
    _glfw.wl.serial = serial;
    _glfw.wl.input_serial = serial;
    // Requests such as setting the primary selection need the serial of the
    // latest input event, which can come from touch as well as the pointer
    _glfw.wl.pointer_serial = serial;
    touch_record_time(time);
    touch.points[touch.count++] = (_GLFWWaylandTouchPoint){
        .id = id,
        .window_id = window->id,
        .state = GLFW_TOUCH_POINT_PRESSED,
        .pressed_in_frame = true,
        .x = wl_fixed_to_double(sx),
        .y = wl_fixed_to_double(sy),
    };
}

static void
touchHandleUp(void *data UNUSED, struct wl_touch *wl_touch UNUSED, uint32_t serial, uint32_t time, int32_t id) {
    if (csd_is_tracking_touch(id)) {
        _glfw.wl.serial = serial;
        _glfw.wl.input_serial = serial;
        _glfw.wl.pointer_serial = serial;
        csd_handle_touch_up(id);
        return;
    }
    const ssize_t i = touch_point_index(id);
    if (i < 0) return;
    _glfw.wl.serial = serial;
    _glfw.wl.input_serial = serial;
    _glfw.wl.pointer_serial = serial;
    touch_record_time(time);
    touch.points[i].state = GLFW_TOUCH_POINT_RELEASED;
}

static void
touchHandleMotion(void *data UNUSED, struct wl_touch *wl_touch UNUSED, uint32_t time, int32_t id, wl_fixed_t sx, wl_fixed_t sy) {
    csd_handle_touch_motion(id, wl_fixed_to_double(sx), wl_fixed_to_double(sy));
    const ssize_t i = touch_point_index(id);
    if (i < 0) return;
    touch_record_time(time);
    touch.points[i].x = wl_fixed_to_double(sx);
    touch.points[i].y = wl_fixed_to_double(sy);
    if (touch.points[i].state == GLFW_TOUCH_POINT_STATIONARY) touch.points[i].state = GLFW_TOUCH_POINT_MOVED;
}

// A frame ends a group of events that happened at the same time. Each window with a
// changed point gets one event holding all of its points. A point that was pressed
// and released within the frame is first reported as pressed in an event of its
// own, so that every point is reported pressed before it is reported released
static void
touchHandleFrame(void *data UNUSED, struct wl_touch *wl_touch UNUSED) {
    const monotonic_t timestamp = touch_event_timestamp();
    GLFWid done[arraysz(touch.points)];
    size_t num_done = 0;
    for (size_t i = 0; i < touch.count; i++) {
        const GLFWid window_id = touch.points[i].window_id;
        bool changed = false, seen = false, has_taps = false;
        for (size_t d = 0; d < num_done && !seen; d++) seen = done[d] == window_id;
        if (seen) continue;
        done[num_done++] = window_id;
        size_t down_before = 0, down_after = 0;
        for (size_t j = i; j < touch.count; j++) {
            const _GLFWWaylandTouchPoint *p = touch.points + j;
            if (p->window_id != window_id) continue;
            if (p->state != GLFW_TOUCH_POINT_STATIONARY) changed = true;
            if (touch_point_is_tap(p)) has_taps = true;
            if (!p->pressed_in_frame) down_before++;
            if (p->state != GLFW_TOUCH_POINT_RELEASED) down_after++;
        }
        if (!changed) continue;
        const GLFWTouchEventType opening = down_before ? GLFW_TOUCH_UPDATE : GLFW_TOUCH_BEGIN;
        const GLFWTouchEventType closing = down_after ? GLFW_TOUCH_UPDATE : GLFW_TOUCH_END;
        if (has_taps) {
            touch_send_to_window(window_id, opening, TOUCH_REPORT_TAPS_AS_PRESSED, timestamp);
            touch_send_to_window(window_id, closing, TOUCH_REPORT_TAPS_AS_RELEASED, timestamp);
        } else touch_send_to_window(window_id, !down_before ? GLFW_TOUCH_BEGIN : closing, TOUCH_REPORT_OWN_STATE, timestamp);
    }
    size_t kept = 0;
    for (size_t i = 0; i < touch.count; i++) {
        if (touch.points[i].state == GLFW_TOUCH_POINT_RELEASED) continue;
        touch.points[kept] = touch.points[i];
        touch.points[kept].state = GLFW_TOUCH_POINT_STATIONARY;
        touch.points[kept].pressed_in_frame = false;
        kept++;
    }
    touch.count = kept;
}

// The compositor took every active sequence over, for a gesture of its own. A
// window hears of it only if it was told the sequence began
static void
touchHandleCancel(void *data UNUSED, struct wl_touch *wl_touch UNUSED) {
    csd_handle_touch_cancel();
    const monotonic_t timestamp = monotonic();
    GLFWid done[arraysz(touch.points)];
    size_t num_done = 0;
    for (size_t i = 0; i < touch.count; i++) {
        const GLFWid window_id = touch.points[i].window_id;
        bool seen = false;
        for (size_t d = 0; d < num_done && !seen; d++) seen = done[d] == window_id;
        if (seen) continue;
        done[num_done++] = window_id;
        touch_send_to_window(window_id, GLFW_TOUCH_CANCEL, TOUCH_REPORT_CANCELED, timestamp);
    }
    touch.count = 0;
}

static void
touchHandleShape(void *data UNUSED, struct wl_touch *wl_touch UNUSED, int32_t id UNUSED, wl_fixed_t major UNUSED, wl_fixed_t minor UNUSED) {}

static void
touchHandleOrientation(void *data UNUSED, struct wl_touch *wl_touch UNUSED, int32_t id UNUSED, wl_fixed_t orientation UNUSED) {}

#undef touch

static const struct wl_touch_listener touchListener = {
    .down = touchHandleDown,
    .up = touchHandleUp,
    .motion = touchHandleMotion,
    .frame = touchHandleFrame,
    .cancel = touchHandleCancel,
    .shape = touchHandleShape,
    .orientation = touchHandleOrientation,
};

// Pens {{{
// The tools of graphics tablets, such as a stylus, from the tablet protocol. The
// events of a tool collect in its pending state and are reported at its frame
// event. A pen is reported entering a window only once its position there is
// known, as a compositor need not send a motion with proximity_in. Reporting
// can run application code that dispatches Wayland events, so a pen is never
// freed and a frame never processed while one of its events is being reported.

#define pens (_glfw.wl.pens)

static GLFWPenButton
pen_button_for_linux_button(uint32_t button, bool *ok) {
    *ok = true;
    switch (button) {
        case BTN_STYLUS: return GLFW_PEN_BUTTON_BARREL_1;
        case BTN_STYLUS2: return GLFW_PEN_BUTTON_BARREL_2;
#ifdef BTN_STYLUS3
        case BTN_STYLUS3: return GLFW_PEN_BUTTON_BARREL_3;
#endif
    }
    *ok = false;
    return GLFW_PEN_BUTTON_TIP;
}

static void
pen_send(_GLFWWaylandPen *pen, GLFWPenEventType type, GLFWPenButton button, monotonic_t timestamp) {
    _GLFWwindow *window = _glfwWindowForId(pen->window_id);
    if (!window) return;
    GLFWPenEvent ev = {
        .type = type,
        .button = button,
        .tool = pen->type,
        .x = pen->x,
        .y = pen->y,
        .pressure = pen->pressure,
        .buttons = pen->buttons,
        .keyboard_modifiers = _glfw.wl.xkb.states.modifiers,
        .timestamp = timestamp,
    };
    pen->dispatching++;
    _glfwInputPen(window, &ev);
    pen->dispatching--;
}

// Reports every tip or button still held as released, then the pen as gone
static void
pen_leave(_GLFWWaylandPen *pen, monotonic_t timestamp) {
    if (pen->entered) {
        for (unsigned b = GLFW_PEN_BUTTON_TIP; b <= GLFW_PEN_BUTTON_BARREL_3; b++) {
            if (!(pen->buttons & (1u << b))) continue;
            pen->buttons &= ~(1u << b);
            pen_send(pen, GLFW_PEN_RELEASE, (GLFWPenButton)b, timestamp);
        }
        pen_send(pen, GLFW_PEN_LEAVE, GLFW_PEN_BUTTON_TIP, timestamp);
    }
    pen->buttons = 0;
    pen->entered = false;
    pen->has_position = false;
    pen->window_id = 0;
    pen->proximity_serial = 0;
    pen->pressure = 0;
}

// Makes the cursor of the pen that of the window it is over
static void
pen_update_cursor(_GLFWWaylandPen *pen) {
    _GLFWwindow *window = _glfwWindowForId(pen->window_id);
    // Without cursor shapes there is no way to show the cursor again once hidden
    if (!window || !pen->proximity_serial || !pen->cursor_shape_device) return;
    if (window->cursorMode != GLFW_CURSOR_NORMAL) {
        zwp_tablet_tool_v2_set_cursor(pen->tool, pen->proximity_serial, NULL, 0, 0);
        return;
    }
    wayland_cursor_shape s = glfw_cursor_shape_to_wayland_cursor_shape(window->cursor ? window->cursor->wl.shape : GLFW_DEFAULT_CURSOR);
    if (s.which > -1) wp_cursor_shape_device_v1_set_shape(pen->cursor_shape_device, pen->proximity_serial, (uint32_t)s.which);
}

void
_glfwWaylandUpdatePenCursors(_GLFWwindow *window) {
    for (size_t i = 0; i < pens.count; i++) {
        if (pens.items[i]->window_id == window->id) pen_update_cursor(pens.items[i]);
    }
}

// Whether a pen tip is down, which, like a held pointer button, is an implicit
// grab that drag and drop can be started from. serial is set to that of the
// tip going down.
bool
_glfwWaylandPenTipIsDown(uint32_t *serial) {
    for (size_t i = 0; i < pens.count; i++) {
        if (pens.items[i]->buttons & (1u << GLFW_PEN_BUTTON_TIP)) {
            if (serial) *serial = pens.items[i]->tip_serial;
            return true;
        }
    }
    return false;
}

static void
penHandleType(void *data, struct zwp_tablet_tool_v2 *tool UNUSED, uint32_t tool_type) {
    _GLFWWaylandPen *pen = data;
    switch (tool_type) {
        case ZWP_TABLET_TOOL_V2_TYPE_PEN: pen->type = GLFW_PEN_TOOL_PEN; break;
        case ZWP_TABLET_TOOL_V2_TYPE_ERASER: pen->type = GLFW_PEN_TOOL_ERASER; break;
        default: pen->type = GLFW_PEN_TOOL_OTHER; break;
    }
}

static void
penHandleHardwareSerial(void *data UNUSED, struct zwp_tablet_tool_v2 *tool UNUSED, uint32_t hi UNUSED, uint32_t lo UNUSED) {}

static void
penHandleHardwareIdWacom(void *data UNUSED, struct zwp_tablet_tool_v2 *tool UNUSED, uint32_t hi UNUSED, uint32_t lo UNUSED) {}

static void
penHandleCapability(void *data UNUSED, struct zwp_tablet_tool_v2 *tool UNUSED, uint32_t capability UNUSED) {}

static void
penHandleDone(void *data UNUSED, struct zwp_tablet_tool_v2 *tool UNUSED) {}

static void
pen_destroy(_GLFWWaylandPen *pen) {
    for (size_t i = 0; i < pens.count; i++) {
        if (pens.items[i] != pen) continue;
        remove_i_from_array(pens.items, i, pens.count);
        break;
    }
    if (pen->cursor_shape_device) wp_cursor_shape_device_v1_destroy(pen->cursor_shape_device);
    zwp_tablet_tool_v2_destroy(pen->tool);
    free(pen);
}

static void
penHandleRemoved(void *data, struct zwp_tablet_tool_v2 *tool UNUSED) {
    _GLFWWaylandPen *pen = data;
    pen->removed = true;
    // Finished off by the frame being processed
    if (pen->dispatching) return;
    pen_leave(pen, monotonic());
    if (!pen->dispatching) pen_destroy(pen);
}

static void
penHandleProximityIn(void *data, struct zwp_tablet_tool_v2 *tool UNUSED, uint32_t serial, struct zwp_tablet_v2 *tablet UNUSED, struct wl_surface *surface) {
    _GLFWWaylandPen *pen = data;
    _GLFWwindow *window = get_window_from_surface(surface);
    // Anything held is released when the pen leaves where it was, so events
    // from before it moved onto this surface are dropped
    memset(&pen->pending, 0, sizeof(pen->pending));
    pen->pending.proximity_in = true;
    pen->pending.proximity_serial = serial;
    // A pen over client-side decorations is not reported
    pen->pending.window_id = window && surface == window->wl.surface ? window->id : 0;
}

static void
penHandleProximityOut(void *data, struct zwp_tablet_tool_v2 *tool UNUSED) {
    _GLFWWaylandPen *pen = data;
    pen->pending.proximity_out = true;
}

static void
pen_record_serial(uint32_t serial) {
    _glfw.wl.serial = serial;
    _glfw.wl.input_serial = serial;
    // Requests such as setting the primary selection need the serial of the
    // latest input event, which can come from a pen as well as the pointer
    _glfw.wl.pointer_serial = serial;
}

static void
penHandleDown(void *data, struct zwp_tablet_tool_v2 *tool UNUSED, uint32_t serial) {
    _GLFWWaylandPen *pen = data;
    pen_record_serial(serial);
    pen->pending.tip_serial = serial;
    pen->pending.pressed |= 1u << GLFW_PEN_BUTTON_TIP;
    pen->pending.down |= 1u << GLFW_PEN_BUTTON_TIP;
    glfw_cancel_momentum_scroll();
}

static void
penHandleUp(void *data, struct zwp_tablet_tool_v2 *tool UNUSED) {
    _GLFWWaylandPen *pen = data;
    pen->pending.released |= 1u << GLFW_PEN_BUTTON_TIP;
    pen->pending.down &= ~(1u << GLFW_PEN_BUTTON_TIP);
}

static void
penHandleMotion(void *data, struct zwp_tablet_tool_v2 *tool UNUSED, wl_fixed_t sx, wl_fixed_t sy) {
    _GLFWWaylandPen *pen = data;
    pen->pending.motion = true;
    pen->pending.x = wl_fixed_to_double(sx);
    pen->pending.y = wl_fixed_to_double(sy);
}

static void
penHandlePressure(void *data, struct zwp_tablet_tool_v2 *tool UNUSED, uint32_t pressure) {
    _GLFWWaylandPen *pen = data;
    pen->pending.has_pressure = true;
    pen->pending.pressure = pressure / 65535.0;
}

static void
penHandleDistance(void *data UNUSED, struct zwp_tablet_tool_v2 *tool UNUSED, uint32_t distance UNUSED) {}

static void
penHandleTilt(void *data UNUSED, struct zwp_tablet_tool_v2 *tool UNUSED, wl_fixed_t tx UNUSED, wl_fixed_t ty UNUSED) {}

static void
penHandleRotation(void *data UNUSED, struct zwp_tablet_tool_v2 *tool UNUSED, wl_fixed_t degrees UNUSED) {}

static void
penHandleSlider(void *data UNUSED, struct zwp_tablet_tool_v2 *tool UNUSED, int32_t position UNUSED) {}

static void
penHandleWheel(void *data UNUSED, struct zwp_tablet_tool_v2 *tool UNUSED, wl_fixed_t degrees UNUSED, int32_t clicks UNUSED) {}

static void
penHandleButton(void *data, struct zwp_tablet_tool_v2 *tool UNUSED, uint32_t serial, uint32_t button, uint32_t state) {
    _GLFWWaylandPen *pen = data;
    bool ok;
    const GLFWPenButton b = pen_button_for_linux_button(button, &ok);
    if (!ok) return;
    pen_record_serial(serial);
    if (state == ZWP_TABLET_TOOL_V2_BUTTON_STATE_PRESSED) {
        pen->pending.pressed |= 1u << b;
        pen->pending.down |= 1u << b;
        glfw_cancel_momentum_scroll();
    } else {
        pen->pending.released |= 1u << b;
        pen->pending.down &= ~(1u << b);
    }
}

static void
pen_process_frame(_GLFWWaylandPen *pen, monotonic_t timestamp) {
    const __typeof__(pen->pending) p = pen->pending;
    memset(&pen->pending, 0, sizeof(pen->pending));
    if (p.proximity_in) {
        // The pen moved straight onto another surface
        pen_leave(pen, timestamp);
        pen->window_id = p.window_id;
        pen->proximity_serial = p.proximity_serial;
        pen_update_cursor(pen);
    }
    if (p.motion) {
        pen->x = p.x;
        pen->y = p.y;
        pen->has_position = true;
    }
    if (p.has_pressure) pen->pressure = p.pressure;
    if (!pen->entered) {
        if (!pen->window_id || !pen->has_position) {
            // Presses wait for the position of the pen to be known, unless the
            // pen has since left or moved onto another surface
            if (p.proximity_out) pen_leave(pen, timestamp);
            else if (!pen->pending.proximity_in) {
                const unsigned changed_later = pen->pending.pressed | pen->pending.released;
                pen->pending.pressed |= p.pressed;
                pen->pending.released |= p.released;
                pen->pending.down = (pen->pending.down & changed_later) | (p.down & ~changed_later);
                if ((p.pressed & (1u << GLFW_PEN_BUTTON_TIP)) && !(changed_later & (1u << GLFW_PEN_BUTTON_TIP))) pen->pending.tip_serial = p.tip_serial;
            }
            return;
        }
        pen->entered = true;
        pen_send(pen, GLFW_PEN_ENTER, GLFW_PEN_BUTTON_TIP, timestamp);
    } else if (p.motion) pen_send(pen, GLFW_PEN_MOTION, GLFW_PEN_BUTTON_TIP, timestamp);
    // Releases of what was held come first, then presses, then releases of
    // what ended up up after being pressed in this frame, such as a quick tap
    for (unsigned b = GLFW_PEN_BUTTON_TIP; b <= GLFW_PEN_BUTTON_BARREL_3; b++) {
        const unsigned bit = 1u << b;
        if (!(p.released & bit) || !(pen->buttons & bit)) continue;
        pen->buttons &= ~bit;
        if (b == GLFW_PEN_BUTTON_TIP) pen->pressure = 0;
        pen_send(pen, GLFW_PEN_RELEASE, (GLFWPenButton)b, timestamp);
    }
    for (unsigned b = GLFW_PEN_BUTTON_TIP; b <= GLFW_PEN_BUTTON_BARREL_3; b++) {
        const unsigned bit = 1u << b;
        if (!(p.pressed & bit) || (pen->buttons & bit)) continue;
        pen->buttons |= bit;
        if (b == GLFW_PEN_BUTTON_TIP) pen->tip_serial = p.tip_serial;
        pen_send(pen, GLFW_PEN_PRESS, (GLFWPenButton)b, timestamp);
    }
    for (unsigned b = GLFW_PEN_BUTTON_TIP; b <= GLFW_PEN_BUTTON_BARREL_3; b++) {
        const unsigned bit = 1u << b;
        if (!(p.released & bit) || (p.down & bit) || !(pen->buttons & bit)) continue;
        pen->buttons &= ~bit;
        if (b == GLFW_PEN_BUTTON_TIP) pen->pressure = 0;
        pen_send(pen, GLFW_PEN_RELEASE, (GLFWPenButton)b, timestamp);
    }
    if (p.proximity_out) pen_leave(pen, timestamp);
}

static void
penHandleFrame(void *data, struct zwp_tablet_tool_v2 *tool UNUSED, uint32_t time) {
    _GLFWWaylandPen *pen = data;
    pen->frame_time = time;
    if (pen->dispatching) {
        // A frame dispatched while an earlier one is being reported is handled
        // after it, so that events stay in order
        pen->frame_pending = true;
        return;
    }
    do {
        pen->frame_pending = false;
        pen_process_frame(pen, event_time_ms_to_monotonic(pen->frame_time));
    } while (pen->frame_pending && !pen->removed);
    if (pen->removed) {
        pen_leave(pen, monotonic());
        if (!pen->dispatching) pen_destroy(pen);
    }
}

static const struct zwp_tablet_tool_v2_listener penListener = {
    .type = penHandleType,
    .hardware_serial = penHandleHardwareSerial,
    .hardware_id_wacom = penHandleHardwareIdWacom,
    .capability = penHandleCapability,
    .done = penHandleDone,
    .removed = penHandleRemoved,
    .proximity_in = penHandleProximityIn,
    .proximity_out = penHandleProximityOut,
    .down = penHandleDown,
    .up = penHandleUp,
    .motion = penHandleMotion,
    .pressure = penHandlePressure,
    .distance = penHandleDistance,
    .tilt = penHandleTilt,
    .rotation = penHandleRotation,
    .slider = penHandleSlider,
    .wheel = penHandleWheel,
    .button = penHandleButton,
    .frame = penHandleFrame,
};

static void
tabletHandleName(void *data UNUSED, struct zwp_tablet_v2 *tablet UNUSED, const char *name UNUSED) {}

static void
tabletHandleId(void *data UNUSED, struct zwp_tablet_v2 *tablet UNUSED, uint32_t vid UNUSED, uint32_t pid UNUSED) {}

static void
tabletHandlePath(void *data UNUSED, struct zwp_tablet_v2 *tablet UNUSED, const char *path UNUSED) {}

static void
tabletHandleDone(void *data UNUSED, struct zwp_tablet_v2 *tablet UNUSED) {}

static void
tabletHandleRemoved(void *data UNUSED, struct zwp_tablet_v2 *tablet) {
    for (size_t i = 0; i < _glfw.wl.tablets.count; i++) {
        if (_glfw.wl.tablets.items[i] != tablet) continue;
        remove_i_from_array(_glfw.wl.tablets.items, i, _glfw.wl.tablets.count);
        break;
    }
    zwp_tablet_v2_destroy(tablet);
}

static const struct zwp_tablet_v2_listener tabletListener = {
    .name = tabletHandleName,
    .id = tabletHandleId,
    .path = tabletHandlePath,
    .done = tabletHandleDone,
    .removed = tabletHandleRemoved,
};

static void
tabletSeatHandleTabletAdded(void *data UNUSED, struct zwp_tablet_seat_v2 *seat UNUSED, struct zwp_tablet_v2 *tablet) {
    if (_glfw.wl.tablets.count >= arraysz(_glfw.wl.tablets.items)) {
        zwp_tablet_v2_destroy(tablet);
        return;
    }
    _glfw.wl.tablets.items[_glfw.wl.tablets.count++] = tablet;
    zwp_tablet_v2_add_listener(tablet, &tabletListener, NULL);
}

static void
tabletSeatHandleToolAdded(void *data UNUSED, struct zwp_tablet_seat_v2 *seat UNUSED, struct zwp_tablet_tool_v2 *tool) {
    _GLFWWaylandPen *pen = pens.count < arraysz(pens.items) ? calloc(1, sizeof(_GLFWWaylandPen)) : NULL;
    if (!pen) {
        zwp_tablet_tool_v2_destroy(tool);
        return;
    }
    pen->tool = tool;
    if (_glfw.wl.wp_cursor_shape_manager_v1)
        pen->cursor_shape_device = wp_cursor_shape_manager_v1_get_tablet_tool_v2(_glfw.wl.wp_cursor_shape_manager_v1, tool);
    pens.items[pens.count++] = pen;
    zwp_tablet_tool_v2_add_listener(tool, &penListener, pen);
}

static void
tabletSeatHandlePadAdded(void *data UNUSED, struct zwp_tablet_seat_v2 *seat UNUSED, struct zwp_tablet_pad_v2 *pad) {
    // The buttons, rings and strips of a tablet are not used
    zwp_tablet_pad_v2_destroy(pad);
}

static const struct zwp_tablet_seat_v2_listener tabletSeatListener = {
    .tablet_added = tabletSeatHandleTabletAdded,
    .tool_added = tabletSeatHandleToolAdded,
    .pad_added = tabletSeatHandlePadAdded,
};

static void
setup_tablet_seat(void) {
    if (_glfw.wl.tablet_seat || !_glfw.wl.tablet_manager || !_glfw.wl.seat) return;
    _glfw.wl.tablet_seat = zwp_tablet_manager_v2_get_tablet_seat(_glfw.wl.tablet_manager, _glfw.wl.seat);
    zwp_tablet_seat_v2_add_listener(_glfw.wl.tablet_seat, &tabletSeatListener, NULL);
}

static void
destroy_tablet_seat(void) {
    while (pens.count) pen_destroy(pens.items[pens.count - 1]);
    for (size_t i = 0; i < _glfw.wl.tablets.count; i++) zwp_tablet_v2_destroy(_glfw.wl.tablets.items[i]);
    _glfw.wl.tablets.count = 0;
    if (_glfw.wl.tablet_seat) zwp_tablet_seat_v2_destroy(_glfw.wl.tablet_seat);
    _glfw.wl.tablet_seat = NULL;
}

#undef pens
// }}}

static void
keyboardHandleKeymap(void *data UNUSED, struct wl_keyboard *keyboard UNUSED, uint32_t format, int fd, uint32_t size) {
    char *mapStr;

    if (format == WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP) {
        close(fd);
        return;
    }
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        _glfwInputError(GLFW_PLATFORM_ERROR, "Unknown keymap format: %u", format);
        close(fd);
        return;
    }

    mapStr = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapStr == MAP_FAILED) {
        close(fd);
        _glfwInputError(GLFW_PLATFORM_ERROR, "Mapping of keymap file descriptor failed: %u", format);
        return;
    }
    glfw_xkb_compile_keymap(&_glfw.wl.xkb, mapStr);
    munmap(mapStr, size);
    close(fd);
}

static bool
needs_synthetic_key_repeat(void) {
    return _glfw.wl.keyboardRepeatRate > 0;
}

static void
start_key_repeat_timer(bool initial) {
#ifdef HAS_TIMER_FD
    (void)initial;
    struct itimerspec new_value = {
        .it_value = {.tv_nsec = _glfw.wl.keyboardRepeatDelay}, .it_interval = {.tv_nsec = (s_to_monotonic_t(1ll) / (monotonic_t)_glfw.wl.keyboardRepeatRate)}};
    if (_glfw.wl.eventLoopData.key_repeat_fd > -1) timerfd_settime(_glfw.wl.eventLoopData.key_repeat_fd, 0, &new_value, NULL);
#else
    monotonic_t interval = _glfw.wl.keyboardRepeatDelay;
    if (!initial) interval = (s_to_monotonic_t(1ll) / (monotonic_t)_glfw.wl.keyboardRepeatRate);
    changeTimerInterval(&_glfw.wl.eventLoopData, _glfw.wl.keyRepeatInfo.keyRepeatTimer, interval);
    toggleTimer(&_glfw.wl.eventLoopData, _glfw.wl.keyRepeatInfo.keyRepeatTimer, 1);
#endif
}

static void
stop_key_repeat_timer(void) {
#ifdef HAS_TIMER_FD
    struct itimerspec new_value = {0};
    if (_glfw.wl.eventLoopData.key_repeat_fd > -1) timerfd_settime(_glfw.wl.eventLoopData.key_repeat_fd, 0, &new_value, NULL);
#else
    toggleTimer(&_glfw.wl.eventLoopData, _glfw.wl.keyRepeatInfo.keyRepeatTimer, 0);
#endif
}

#ifndef HAS_TIMER_FD
static void
send_key_repeat_timer_event(id_type timer_id UNUSED, void *data UNUSED) {
    char b = 1;
    b += write(_glfw.wl.eventLoopData.key_repeat_fds[1], &b, 1);
    if (needs_synthetic_key_repeat()) start_key_repeat_timer(false);
}
#endif

static void
keyboardHandleEnter(void *data UNUSED, struct wl_keyboard *keyboard UNUSED, uint32_t serial, struct wl_surface *surface, struct wl_array *keys) {
    _GLFWwindow *window = get_window_from_surface(surface);
    if (!window) return;

    _glfw.wl.serial = serial;
    _glfw.wl.input_serial = serial;
    _glfw.wl.keyboard_enter_serial = serial;
    _glfw.wl.keyboardFocusId = window->id;
    _glfw.wl.lastKeyboardFocusId = window->id;
    const id_type window_id = window->id;
    _glfwInputWindowFocus(window, true);
    _glfwWaylandKeyboardFocusChanged(window_id);
    uint32_t *key;
    if (keys && _glfw.wl.keyRepeatInfo.key) {
        wl_array_for_each(key, keys) {
            if (*key == _glfw.wl.keyRepeatInfo.key) {
                if (needs_synthetic_key_repeat()) start_key_repeat_timer(true);
                break;
            }
        }
    }
}

// Removes keyboard focus from the window, if it has it
void
_glfwWaylandDropKeyboardFocus(_GLFWwindow *window) {
    if (!window || _glfw.wl.keyboardFocusId != window->id) return;
    _glfw.wl.keyboardFocusId = 0;
    const id_type window_id = window->id;
    _glfwInputWindowFocus(window, false);
    _glfwWaylandKeyboardFocusChanged(window_id);
    stop_key_repeat_timer();
}

static void
keyboardHandleLeave(void *data UNUSED, struct wl_keyboard *keyboard UNUSED, uint32_t serial, struct wl_surface *surface UNUSED) {
    _GLFWwindow *window = _glfwWindowForId(_glfw.wl.keyboardFocusId);

    if (!window) return;

    _glfw.wl.serial = serial;
    _glfwWaylandDropKeyboardFocus(window);
}

static void
keyboardHandleKey(void *data UNUSED, struct wl_keyboard *keyboard UNUSED, uint32_t serial, uint32_t time UNUSED, uint32_t key, uint32_t state) {
    glfw_cancel_momentum_scroll();
    _GLFWwindow *window = _glfwWindowForId(_glfw.wl.keyboardFocusId);
    if (!window) return;
    int action = GLFW_PRESS;
    switch (state) {
        case WL_KEYBOARD_KEY_STATE_PRESSED: action = GLFW_PRESS; break;
        case WL_KEYBOARD_KEY_STATE_RELEASED: action = GLFW_RELEASE; break;
#ifdef WL_KEYBOARD_KEY_STATE_REPEATED_SINCE_VERSION
        case WL_KEYBOARD_KEY_STATE_REPEATED:
            if (needs_synthetic_key_repeat()) return;
            action = GLFW_REPEAT;
            break;
#endif
    }

    _glfw.wl.serial = serial;
    _glfw.wl.input_serial = serial;
    glfw_xkb_handle_key_event(window, &_glfw.wl.xkb, key, action);
    if (action == GLFW_PRESS && needs_synthetic_key_repeat() && glfw_xkb_should_repeat(&_glfw.wl.xkb, key)) {
        _glfw.wl.keyRepeatInfo.key = key;
        _glfw.wl.keyRepeatInfo.keyboardFocusId = window->id;
        start_key_repeat_timer(true);
    } else if (action == GLFW_RELEASE && key == _glfw.wl.keyRepeatInfo.key) {
        _glfw.wl.keyRepeatInfo.key = 0;
        stop_key_repeat_timer();
    }
}

static void
keyboardHandleModifiers(
    void *data UNUSED,
    struct wl_keyboard *keyboard UNUSED,
    uint32_t serial,
    uint32_t modsDepressed,
    uint32_t modsLatched,
    uint32_t modsLocked,
    uint32_t group) {
    _glfw.wl.serial = serial;
    _glfw.wl.input_serial = serial;
    glfw_xkb_update_modifiers(&_glfw.wl.xkb, modsDepressed, modsLatched, modsLocked, 0, 0, group);
}

static void
keyboardHandleRepeatInfo(void *data UNUSED, struct wl_keyboard *keyboard, int32_t rate, int32_t delay) {
    if (keyboard != _glfw.wl.keyboard) return;
    _glfw.wl.keyboardRepeatRate = rate;
    _glfw.wl.keyboardRepeatDelay = ms_to_monotonic_t(delay);
}

static const struct wl_keyboard_listener keyboardListener = {
    keyboardHandleKeymap,
    keyboardHandleEnter,
    keyboardHandleLeave,
    keyboardHandleKey,
    keyboardHandleModifiers,
    keyboardHandleRepeatInfo,
};

static void
holdGestureHandleBegin(
    void *data UNUSED,
    struct zwp_pointer_gesture_hold_v1 *gesture UNUSED,
    uint32_t serial UNUSED,
    uint32_t time UNUSED,
    struct wl_surface *surface UNUSED,
    uint32_t fingers UNUSED) {
    glfw_cancel_momentum_scroll();
}

static void
holdGestureHandleEnd(
    void *data UNUSED, struct zwp_pointer_gesture_hold_v1 *gesture UNUSED, uint32_t serial UNUSED, uint32_t time UNUSED, int32_t cancelled UNUSED) {}

static const struct zwp_pointer_gesture_hold_v1_listener holdGestureListener = {
    .begin = holdGestureHandleBegin,
    .end = holdGestureHandleEnd,
};

static void
seatHandleCapabilities(void *data UNUSED, struct wl_seat *seat, enum wl_seat_capability caps) {
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !_glfw.wl.pointer) {
        _glfw.wl.pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(_glfw.wl.pointer, &pointerListener, NULL);
        if (_glfw.wl.wp_cursor_shape_manager_v1) {
            if (_glfw.wl.wp_cursor_shape_device_v1) wp_cursor_shape_device_v1_destroy(_glfw.wl.wp_cursor_shape_device_v1);
            _glfw.wl.wp_cursor_shape_device_v1 = NULL;
            _glfw.wl.wp_cursor_shape_device_v1 = wp_cursor_shape_manager_v1_get_pointer(_glfw.wl.wp_cursor_shape_manager_v1, _glfw.wl.pointer);
        }
        if (_glfw.wl.pointer_gestures) {
            _glfw.wl.pointer_gesture_hold = zwp_pointer_gestures_v1_get_hold_gesture(_glfw.wl.pointer_gestures, _glfw.wl.pointer);
            zwp_pointer_gesture_hold_v1_add_listener(_glfw.wl.pointer_gesture_hold, &holdGestureListener, NULL);
        }
        if (_glfw.wl.input_timestamps_manager) {
            _glfw.wl.pointer_timestamps = zwp_input_timestamps_manager_v1_get_pointer_timestamps(_glfw.wl.input_timestamps_manager, _glfw.wl.pointer);
            zwp_input_timestamps_v1_add_listener(_glfw.wl.pointer_timestamps, &pointerTimestampsListener, NULL);
        }
    } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && _glfw.wl.pointer) {
        if (_glfw.wl.wp_cursor_shape_device_v1) wp_cursor_shape_device_v1_destroy(_glfw.wl.wp_cursor_shape_device_v1);
        _glfw.wl.wp_cursor_shape_device_v1 = NULL;
        if (_glfw.wl.pointer_gesture_hold) {
            zwp_pointer_gesture_hold_v1_destroy(_glfw.wl.pointer_gesture_hold);
            _glfw.wl.pointer_gesture_hold = NULL;
        }
        if (_glfw.wl.pointer_timestamps) {
            zwp_input_timestamps_v1_destroy(_glfw.wl.pointer_timestamps);
            _glfw.wl.pointer_timestamps = NULL;
        }
        _glfw.wl.pointer_hires_time.pending = false;
        wl_pointer_destroy(_glfw.wl.pointer);
        _glfw.wl.pointer = NULL;
        if (_glfw.wl.cursorAnimationTimer) toggleTimer(&_glfw.wl.eventLoopData, _glfw.wl.cursorAnimationTimer, 0);
    }

    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !_glfw.wl.touch) {
        _glfw.wl.touch = wl_seat_get_touch(seat);
        wl_touch_add_listener(_glfw.wl.touch, &touchListener, NULL);
    } else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && _glfw.wl.touch) {
        touchHandleCancel(NULL, _glfw.wl.touch);
        wl_touch_destroy(_glfw.wl.touch);
        _glfw.wl.touch = NULL;
    }

    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !_glfw.wl.keyboard) {
        _glfw.wl.keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(_glfw.wl.keyboard, &keyboardListener, NULL);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && _glfw.wl.keyboard) {
        wl_keyboard_destroy(_glfw.wl.keyboard);
        _glfw.wl.keyboard = NULL;
        _glfw.wl.keyboardFocusId = 0;
        stop_key_repeat_timer();
    }
}

static void
seatHandleName(void *data UNUSED, struct wl_seat *seat UNUSED, const char *name UNUSED) {}

static const struct wl_seat_listener seatListener = {
    seatHandleCapabilities,
    seatHandleName,
};
static void
wmBaseHandlePing(void *data UNUSED, struct xdg_wm_base *wmBase, uint32_t serial) {
    xdg_wm_base_pong(wmBase, serial);
}

static const struct xdg_wm_base_listener wmBaseListener = {wmBaseHandlePing};

static void
extBackgroundEffectHandleCapabilities(void *data UNUSED, struct ext_background_effect_manager_v1 *manager UNUSED, uint32_t flags) {
    _glfw.wl.ext_background_effect_capabilities = flags;
}

static const struct ext_background_effect_manager_v1_listener extBackgroundEffectManagerListener = {extBackgroundEffectHandleCapabilities};

static void
registryHandleGlobal(void *data UNUSED, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
#define is(x) strcmp(interface, x##_interface.name) == 0
    if (is(wl_compositor)) {
#ifdef WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION
        _glfw.wl.compositorVersion = MIN(WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION, (int)version);
        _glfw.wl.has_preferred_buffer_scale = _glfw.wl.compositorVersion >= WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION;
#else
        _glfw.wl.compositorVersion = MIN(3, (int)version);
#endif
        _glfw.wl.compositor = wl_registry_bind(registry, name, &wl_compositor_interface, _glfw.wl.compositorVersion);
    } else if (is(wl_subcompositor)) {
        _glfw.wl.subcompositor = wl_registry_bind(registry, name, &wl_subcompositor_interface, 1);
    } else if (is(wl_shm)) {
        _glfw.wl.shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    } else if (is(wl_output)) {
        _glfwAddOutputWayland(name, version);
    } else if (is(wl_seat)) {
        if (!_glfw.wl.seat) {
            _glfw.wl.has_key_repeat_events = false;
#if defined(WL_KEYBOARD_KEY_STATE_REPEATED_SINCE_VERSION)
            _glfw.wl.seatVersion = MIN(WL_KEYBOARD_KEY_STATE_REPEATED_SINCE_VERSION, (int)version);
            _glfw.wl.has_key_repeat_events = _glfw.wl.seatVersion >= WL_KEYBOARD_KEY_STATE_REPEATED_SINCE_VERSION;
#elif defined(WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION)
            _glfw.wl.seatVersion = MIN(WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION, (int)version);
#elif defined(WL_POINTER_AXIS_VALUE120_SINCE_VERSION)
            _glfw.wl.seatVersion = MIN(WL_POINTER_AXIS_VALUE120_SINCE_VERSION, (int)version);
#else
            _glfw.wl.seatVersion = MIN(WL_POINTER_AXIS_DISCRETE_SINCE_VERSION, version);
#endif
            _glfw.wl.seat = wl_registry_bind(registry, name, &wl_seat_interface, _glfw.wl.seatVersion);
            wl_seat_add_listener(_glfw.wl.seat, &seatListener, NULL);
        }
        if (_glfw.wl.seat) {
            setup_tablet_seat();
            if (_glfw.wl.dataDeviceManager && !_glfw.wl.dataDevice) _glfwSetupWaylandDataDevice();
            if (_glfw.wl.primarySelectionDeviceManager && !_glfw.wl.primarySelectionDevice) { _glfwSetupWaylandPrimarySelectionDevice(); }
        }
    } else if (is(xdg_wm_base)) {
        _glfw.wl.xdg_wm_base_version = 1;
#ifdef XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION
        _glfw.wl.xdg_wm_base_version = MIN(XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION, (int)version);
#elif defined(XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION)
        _glfw.wl.xdg_wm_base_version = MIN(XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION, (int)version);
#endif
        _glfw.wl.wmBase = wl_registry_bind(registry, name, &xdg_wm_base_interface, _glfw.wl.xdg_wm_base_version);
        xdg_wm_base_add_listener(_glfw.wl.wmBase, &wmBaseListener, NULL);
    } else if (is(zxdg_decoration_manager_v1)) {
        _glfw.wl.decorationManager = wl_registry_bind(registry, name, &zxdg_decoration_manager_v1_interface, 1);
    } else if (is(zwp_relative_pointer_manager_v1)) {
        _glfw.wl.relativePointerManager = wl_registry_bind(registry, name, &zwp_relative_pointer_manager_v1_interface, 1);
    } else if (is(zwp_pointer_constraints_v1)) {
        _glfw.wl.pointerConstraints = wl_registry_bind(registry, name, &zwp_pointer_constraints_v1_interface, 1);
    } else if (is(zwp_text_input_manager_v3)) {
        _glfwWaylandBindTextInput(registry, name);
    } else if (is(wl_data_device_manager)) {
        _glfw.wl.dataDeviceManager = wl_registry_bind(registry, name, &wl_data_device_manager_interface, 3);
        if (_glfw.wl.seat && _glfw.wl.dataDeviceManager && !_glfw.wl.dataDevice) { _glfwSetupWaylandDataDevice(); }
    } else if (is(zwp_primary_selection_device_manager_v1)) {
        _glfw.wl.primarySelectionDeviceManager = wl_registry_bind(registry, name, &zwp_primary_selection_device_manager_v1_interface, 1);
        if (_glfw.wl.seat && _glfw.wl.primarySelectionDeviceManager && !_glfw.wl.primarySelectionDevice) { _glfwSetupWaylandPrimarySelectionDevice(); }
    } else if (is(wp_single_pixel_buffer_manager_v1)) {
        _glfw.wl.wp_single_pixel_buffer_manager_v1 = wl_registry_bind(registry, name, &wp_single_pixel_buffer_manager_v1_interface, 1);
    } else if (is(xdg_activation_v1)) {
        _glfw.wl.xdg_activation_v1 = wl_registry_bind(registry, name, &xdg_activation_v1_interface, 1);
    } else if (is(zwp_tablet_manager_v2)) {
        _glfw.wl.tablet_manager = wl_registry_bind(registry, name, &zwp_tablet_manager_v2_interface, 1);
        setup_tablet_seat();
    } else if (is(wp_cursor_shape_manager_v1)) {
        _glfw.wl.wp_cursor_shape_manager_v1 = wl_registry_bind(registry, name, &wp_cursor_shape_manager_v1_interface, 1);
    } else if (is(wp_fractional_scale_manager_v1)) {
        _glfw.wl.wp_fractional_scale_manager_v1 = wl_registry_bind(registry, name, &wp_fractional_scale_manager_v1_interface, 1);
    } else if (is(wp_viewporter)) {
        _glfw.wl.wp_viewporter = wl_registry_bind(registry, name, &wp_viewporter_interface, 1);
    } else if (is(org_kde_kwin_blur_manager)) {
        _glfw.wl.org_kde_kwin_blur_manager = wl_registry_bind(registry, name, &org_kde_kwin_blur_manager_interface, 1);
    } else if (is(ext_background_effect_manager_v1)) {
        _glfw.wl.ext_background_effect_manager_v1 = wl_registry_bind(registry, name, &ext_background_effect_manager_v1_interface, 1);
        ext_background_effect_manager_v1_add_listener(_glfw.wl.ext_background_effect_manager_v1, &extBackgroundEffectManagerListener, NULL);
    } else if (is(zwlr_layer_shell_v1)) {
        if (version >= 4) {
            _glfw.wl.zwlr_layer_shell_v1_version = version;
            _glfw.wl.zwlr_layer_shell_v1 = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface, version);
        }
    } else if (is(zwp_idle_inhibit_manager_v1)) {
        _glfw.wl.idle_inhibit_manager = wl_registry_bind(registry, name, &zwp_idle_inhibit_manager_v1_interface, 1);
    } else if (is(zwp_keyboard_shortcuts_inhibit_manager_v1)) {
        _glfw.wl.keyboard_shortcuts_inhibit_manager = wl_registry_bind(registry, name, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1);
    } else if (is(zwp_pointer_gestures_v1)) {
        if (version >= 3) _glfw.wl.pointer_gestures = wl_registry_bind(registry, name, &zwp_pointer_gestures_v1_interface, 3);
    } else if (is(zwp_input_timestamps_manager_v1)) {
        _glfw.wl.input_timestamps_manager = wl_registry_bind(registry, name, &zwp_input_timestamps_manager_v1_interface, 1);
    } else if (is(xdg_toplevel_icon_manager_v1)) {
        _glfw.wl.xdg_toplevel_icon_manager_v1 = wl_registry_bind(registry, name, &xdg_toplevel_icon_manager_v1_interface, 1);
    } else if (is(xdg_system_bell_v1)) {
        _glfw.wl.xdg_system_bell_v1 = wl_registry_bind(registry, name, &xdg_system_bell_v1_interface, 1);
    } else if (is(xdg_toplevel_tag_manager_v1)) {
        _glfw.wl.xdg_toplevel_tag_manager_v1 = wl_registry_bind(registry, name, &xdg_toplevel_tag_manager_v1_interface, 1);
    } else if (is(xdg_toplevel_drag_manager_v1)) {
        _glfw.wl.xdg_toplevel_drag_manager_v1 = wl_registry_bind(registry, name, &xdg_toplevel_drag_manager_v1_interface, 1);
    } else if (is(zxdg_output_manager_v1)) {
        _glfw.wl.xdg_output_manager = wl_registry_bind(registry, name, &zxdg_output_manager_v1_interface, MIN(version, 3u));
        _glfwCreateXdgOutputsWayland();
    } else if (is(zwlr_virtual_pointer_manager_v1)) {
        _glfw.wl.virtual_pointer_manager = wl_registry_bind(registry, name, &zwlr_virtual_pointer_manager_v1_interface, 1);
    } else if (is(zwp_virtual_keyboard_manager_v1)) {
        _glfw.wl.virtual_keyboard_manager = wl_registry_bind(registry, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
    }
#undef is
}

static void
registryHandleGlobalRemove(void *data UNUSED, struct wl_registry *registry UNUSED, uint32_t name) {
    _glfwRemoveOutputWayland(name);
}


static const struct wl_registry_listener registryListener = {registryHandleGlobal, registryHandleGlobalRemove};

GLFWAPI GLFWColorScheme
glfwGetCurrentSystemColorTheme(bool query_if_unintialized) {
    return glfw_current_system_color_theme(query_if_unintialized);
}

static pid_t
get_socket_peer_pid(int fd) {
    (void)fd;
#ifdef __linux__
    struct ucred ucred;
    socklen_t len = sizeof(struct ucred);
    return (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &ucred, &len) == -1) ? -1 : ucred.pid;
#elif defined(LOCAL_PEERCRED) && defined(XUCRED_VERSION)
    struct xucred peercred;
    socklen_t peercredlen = sizeof(peercred);
    return (getsockopt(c->fd, LOCAL_PEERCRED, 1, (void *)&peercred, &peercredlen) == 0 && peercred.cr_version == XUCRED_VERSION) ? peercred.cr_pid : -1;
#elif defined(LOCAL_PEERPID)
    pid_t pid;
    socklen_t pid_size = sizeof(pid);
    return getsockopt(client, SOL_LOCAL, LOCAL_PEERPID, &pid, &pid_size) == -1 ? -1 : pid;
#else
    errno = ENOSYS;
    return -1;
#endif
}

GLFWAPI pid_t
glfwWaylandCompositorPID(void) {
    if (!_glfw.wl.display) return -1;
    int fd = wl_display_get_fd(_glfw.wl.display);
    if (fd < 0) return -1;
    return get_socket_peer_pid(fd);
}

const char *
_glfwWaylandCompositorName(void) {
    static bool probed = false;
    if (!probed) {
        probed = true;
        static const size_t sz = 1024;
        _glfw.wl.compositor_name = malloc(sz);
        if (!_glfw.wl.compositor_name) return "";
        char *ans = _glfw.wl.compositor_name;
        ans[0] = 0;
        pid_t cpid = glfwWaylandCompositorPID();
        if (cpid < 0) return ans;
        snprintf(ans, sz, "/proc/%d/cmdline", cpid);
        int fd = open(ans, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            ans[0] = 0;
        } else {
            ssize_t n;
            while (true) {
                n = read(fd, ans, sz - 1);
                if (n < 0 && errno == EINTR) continue;
                close(fd);
                break;
            }
            ans[n < 0 ? 0 : n] = 0;
        }
    }
    return _glfw.wl.compositor_name ? _glfw.wl.compositor_name : "";
}


//////////////////////////////////////////////////////////////////////////
//////                       GLFW platform API                      //////
//////////////////////////////////////////////////////////////////////////

static const char *
get_compositor_missing_capabilities(void) {
#define C(title, x) \
    if (!_glfw.wl.x) p += snprintf(p, sizeof(buf) - (p - buf), "%s ", #title);
    static char buf[512];
    char *p = buf;
    *p = 0;
    C(viewporter, wp_viewporter);
    C(fractional_scale, wp_fractional_scale_manager_v1);
    if (!_glfw.wl.org_kde_kwin_blur_manager && !_glfw.wl.ext_background_effect_manager_v1) p += snprintf(p, sizeof(buf) - (p - buf), "%s ", "blur");
    C(server_side_decorations, decorationManager);
    C(cursor_shape, wp_cursor_shape_manager_v1);
    C(layer_shell, zwlr_layer_shell_v1);
    C(single_pixel_buffer, wp_single_pixel_buffer_manager_v1);
    C(preferred_scale, has_preferred_buffer_scale);
    C(idle_inhibit, idle_inhibit_manager);
    C(icon, xdg_toplevel_icon_manager_v1);
    C(bell, xdg_system_bell_v1);
    C(window - tag, xdg_toplevel_tag_manager_v1);
    C(keyboard_shortcuts_inhibit, keyboard_shortcuts_inhibit_manager);
    C(key - repeat, has_key_repeat_events);
    C(top_level_drag, xdg_toplevel_drag_manager_v1);
    C(output_manager, xdg_output_manager);
    C(pointer_gestures, pointer_gestures);
    C(input_timestamps, input_timestamps_manager);
#define P(x) p += snprintf(p, sizeof(buf) - (p - buf), "%s ", x);
    if (_glfw.wl.xdg_wm_base_version < 6) P("window-state-suspended");
    if (_glfw.wl.xdg_wm_base_version < 5) P("window-capabilities");
#undef P
#undef C
    while (p > buf && (p - 1)[0] == ' ') {
        p--;
        *p = 0;
    }
    return buf;
}

GLFWAPI const char *
glfwWaylandMissingCapabilities(void) {
    return get_compositor_missing_capabilities();
}

int
_glfwPlatformInit(bool *supports_window_occlusion) {
    int i;
    _GLFWmonitor *monitor;

    _glfw.wl.cursor.handle = _glfw_dlopen("libwayland-cursor.so.0");
    if (!_glfw.wl.cursor.handle) {
        _glfwInputError(GLFW_PLATFORM_ERROR, "Wayland: Failed to open libwayland-cursor");
        return false;
    }

    glfw_dlsym(_glfw.wl.cursor.theme_load, _glfw.wl.cursor.handle, "wl_cursor_theme_load");
    glfw_dlsym(_glfw.wl.cursor.theme_destroy, _glfw.wl.cursor.handle, "wl_cursor_theme_destroy");
    glfw_dlsym(_glfw.wl.cursor.theme_get_cursor, _glfw.wl.cursor.handle, "wl_cursor_theme_get_cursor");
    glfw_dlsym(_glfw.wl.cursor.image_get_buffer, _glfw.wl.cursor.handle, "wl_cursor_image_get_buffer");

    _glfw.wl.display = wl_display_connect(NULL);
    if (!_glfw.wl.display) {
        _glfwInputError(GLFW_PLATFORM_ERROR, "Wayland: Failed to connect to display");
        return false;
    }
    if (!initPollData(&_glfw.wl.eventLoopData, wl_display_get_fd(_glfw.wl.display))) {
        _glfwInputError(GLFW_PLATFORM_ERROR, "Wayland: Failed to initialize event loop data");
    }
    glfw_dbus_init(&_glfw.wl.dbus, &_glfw.wl.eventLoopData);
    glfw_initialize_desktop_settings();
#ifndef HAS_TIMER_FD
    _glfw.wl.keyRepeatInfo.keyRepeatTimer =
        addTimer(&_glfw.wl.eventLoopData, "wayland-key-repeat", ms_to_monotonic_t(500ll), 0, true, send_key_repeat_timer_event, NULL, NULL);
#endif
    _glfw.wl.cursorAnimationTimer =
        addTimer(&_glfw.wl.eventLoopData, "wayland-cursor-animation", ms_to_monotonic_t(500ll), 0, true, animateCursorImage, NULL, NULL);

    _glfw.wl.registry = wl_display_get_registry(_glfw.wl.display);
    wl_registry_add_listener(_glfw.wl.registry, &registryListener, NULL);

    if (!glfw_xkb_create_context(&_glfw.wl.xkb)) return false;

    // Sync so we got all registry objects
    wl_display_roundtrip(_glfw.wl.display);
    _glfwWaylandInitTextInput();

    // Sync so we got all initial output events
    wl_display_roundtrip(_glfw.wl.display);

    for (i = 0; i < _glfw.monitorCount; ++i) {
        monitor = _glfw.monitors[i];
        if (monitor->widthMM <= 0 || monitor->heightMM <= 0) {
            // If Wayland does not provide a physical size, assume the default 96 DPI
            monitor->widthMM = (int)(monitor->modes[monitor->wl.currentMode].width * 25.4f / 96.f);
            monitor->heightMM = (int)(monitor->modes[monitor->wl.currentMode].height * 25.4f / 96.f);
        }
    }

    if (!_glfw.wl.wmBase) {
        _glfwInputError(GLFW_PLATFORM_ERROR, "Wayland: Failed to find xdg-shell in your compositor");
        return false;
    }

    if (_glfw.wl.shm) {
        _glfw.wl.cursorSurface = wl_compositor_create_surface(_glfw.wl.compositor);
    } else {
        _glfwInputError(GLFW_PLATFORM_ERROR, "Wayland: Failed to find Wayland SHM");
        return false;
    }
    if (_glfw.hints.init.debugRendering) {
        const char *mc = get_compositor_missing_capabilities();
        if (mc && mc[0]) debug("Compositor missing capabilities: %s\n", mc);
    }
    *supports_window_occlusion = _glfw.wl.xdg_wm_base_version > 5;

    return true;
}

void
_glfwPlatformTerminate(void) {
    // Free timer callback data while the rest of the platform state is still alive
    removeAllTimers(&_glfw.wl.eventLoopData);
    if (_glfw.wl.activation_requests.array) {
        for (size_t i = 0; i < _glfw.wl.activation_requests.sz; i++) {
            glfw_wl_xdg_activation_request *r = _glfw.wl.activation_requests.array + i;
            if (r->callback) r->callback(NULL, NULL, r->callback_data);
            xdg_activation_token_v1_destroy(r->token);
        }
        free(_glfw.wl.activation_requests.array);
    }
    _glfwFreePendingOutputsWayland();
    glfw_xkb_release(&_glfw.wl.xkb);
    glfw_dbus_terminate(&_glfw.wl.dbus);

    glfw_wlc_destroy();
    if (_glfw.wl.cursor.handle) {
        _glfw_dlclose(_glfw.wl.cursor.handle);
        _glfw.wl.cursor.handle = NULL;
    }

    if (_glfw.wl.cursorSurface) wl_surface_destroy(_glfw.wl.cursorSurface);
    if (_glfw.wl.subcompositor) wl_subcompositor_destroy(_glfw.wl.subcompositor);
    if (_glfw.wl.compositor) wl_compositor_destroy(_glfw.wl.compositor);
    if (_glfw.wl.shm) wl_shm_destroy(_glfw.wl.shm);
    if (_glfw.wl.decorationManager) zxdg_decoration_manager_v1_destroy(_glfw.wl.decorationManager);
    if (_glfw.wl.wmBase) xdg_wm_base_destroy(_glfw.wl.wmBase);
    if (_glfw.wl.virtual_pointer) zwlr_virtual_pointer_v1_destroy(_glfw.wl.virtual_pointer);
    if (_glfw.wl.virtual_pointer_manager) zwlr_virtual_pointer_manager_v1_destroy(_glfw.wl.virtual_pointer_manager);
    if (_glfw.wl.virtual_keyboard) zwp_virtual_keyboard_v1_destroy(_glfw.wl.virtual_keyboard);
    if (_glfw.wl.virtual_keyboard_manager) zwp_virtual_keyboard_manager_v1_destroy(_glfw.wl.virtual_keyboard_manager);
    if (_glfw.wl.pointer) wl_pointer_destroy(_glfw.wl.pointer);
    if (_glfw.wl.keyboard) wl_keyboard_destroy(_glfw.wl.keyboard);
    if (_glfw.wl.touch) wl_touch_destroy(_glfw.wl.touch);
    destroy_tablet_seat();
    if (_glfw.wl.tablet_manager) zwp_tablet_manager_v2_destroy(_glfw.wl.tablet_manager);
    if (_glfw.wl.seat) wl_seat_destroy(_glfw.wl.seat);
    if (_glfw.wl.relativePointerManager) zwp_relative_pointer_manager_v1_destroy(_glfw.wl.relativePointerManager);
    if (_glfw.wl.pointerConstraints) zwp_pointer_constraints_v1_destroy(_glfw.wl.pointerConstraints);
    _glfwWaylandDestroyTextInput();
    if (_glfw.wl.dataSourceForClipboard) wl_data_source_destroy(_glfw.wl.dataSourceForClipboard);
    if (_glfw.wl.dataSourceForPrimarySelection) zwp_primary_selection_source_v1_destroy(_glfw.wl.dataSourceForPrimarySelection);
    for (size_t doi = 0; doi < arraysz(_glfw.wl.untyped_data_offers); doi++) {
        if (_glfw.wl.untyped_data_offers[doi].id) { destroy_data_offer(&_glfw.wl.untyped_data_offers[doi]); }
    }
    if (_glfw.wl.primary_data_offer.id) destroy_data_offer(&_glfw.wl.primary_data_offer);
    if (_glfw.wl.clipboard_data_offer.id) destroy_data_offer(&_glfw.wl.clipboard_data_offer);
    if (_glfw.wl.drop_data_offer.id) destroy_data_offer(&_glfw.wl.drop_data_offer);
    if (_glfw.wl.dataDevice) wl_data_device_destroy(_glfw.wl.dataDevice);
    if (_glfw.wl.dataDeviceManager) wl_data_device_manager_destroy(_glfw.wl.dataDeviceManager);
    if (_glfw.wl.primarySelectionDevice) zwp_primary_selection_device_v1_destroy(_glfw.wl.primarySelectionDevice);
    if (_glfw.wl.primarySelectionDeviceManager) zwp_primary_selection_device_manager_v1_destroy(_glfw.wl.primarySelectionDeviceManager);
    if (_glfw.wl.xdg_activation_v1) xdg_activation_v1_destroy(_glfw.wl.xdg_activation_v1);
    if (_glfw.wl.xdg_toplevel_icon_manager_v1) xdg_toplevel_icon_manager_v1_destroy(_glfw.wl.xdg_toplevel_icon_manager_v1);
    if (_glfw.wl.xdg_system_bell_v1) xdg_system_bell_v1_destroy(_glfw.wl.xdg_system_bell_v1);
    if (_glfw.wl.xdg_toplevel_tag_manager_v1) xdg_toplevel_tag_manager_v1_destroy(_glfw.wl.xdg_toplevel_tag_manager_v1);
    if (_glfw.wl.xdg_toplevel_drag_manager_v1) xdg_toplevel_drag_manager_v1_destroy(_glfw.wl.xdg_toplevel_drag_manager_v1);
    if (_glfw.wl.xdg_output_manager) zxdg_output_manager_v1_destroy(_glfw.wl.xdg_output_manager);
    if (_glfw.wl.wp_single_pixel_buffer_manager_v1) wp_single_pixel_buffer_manager_v1_destroy(_glfw.wl.wp_single_pixel_buffer_manager_v1);
    if (_glfw.wl.wp_cursor_shape_manager_v1) wp_cursor_shape_manager_v1_destroy(_glfw.wl.wp_cursor_shape_manager_v1);
    if (_glfw.wl.wp_viewporter) wp_viewporter_destroy(_glfw.wl.wp_viewporter);
    if (_glfw.wl.wp_fractional_scale_manager_v1) wp_fractional_scale_manager_v1_destroy(_glfw.wl.wp_fractional_scale_manager_v1);
    if (_glfw.wl.org_kde_kwin_blur_manager) org_kde_kwin_blur_manager_destroy(_glfw.wl.org_kde_kwin_blur_manager);
    if (_glfw.wl.ext_background_effect_manager_v1) ext_background_effect_manager_v1_destroy(_glfw.wl.ext_background_effect_manager_v1);
    if (_glfw.wl.zwlr_layer_shell_v1) zwlr_layer_shell_v1_destroy(_glfw.wl.zwlr_layer_shell_v1);
    if (_glfw.wl.idle_inhibit_manager) zwp_idle_inhibit_manager_v1_destroy(_glfw.wl.idle_inhibit_manager);
    if (_glfw.wl.keyboard_shortcuts_inhibit_manager) zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(_glfw.wl.keyboard_shortcuts_inhibit_manager);
    if (_glfw.wl.pointer_gesture_hold) zwp_pointer_gesture_hold_v1_destroy(_glfw.wl.pointer_gesture_hold);
    if (_glfw.wl.pointer_gestures) zwp_pointer_gestures_v1_release(_glfw.wl.pointer_gestures);
    if (_glfw.wl.pointer_timestamps) zwp_input_timestamps_v1_destroy(_glfw.wl.pointer_timestamps);
    if (_glfw.wl.input_timestamps_manager) zwp_input_timestamps_manager_v1_destroy(_glfw.wl.input_timestamps_manager);

    if (_glfw.wl.registry) wl_registry_destroy(_glfw.wl.registry);
    // The GPU driver must have released all its resources, such as EGL
    // displays, before this is called, since they can send Wayland protocol
    // requests that must be flushed and drained before disconnecting.
    if (_glfw.wl.display) {
        wl_display_flush(_glfw.wl.display);
        wl_display_disconnect(_glfw.wl.display);
        _glfw.wl.display = NULL;
    }
    finalizePollData(&_glfw.wl.eventLoopData);
    if (_glfw.wl.compositor_name) {
        free(_glfw.wl.compositor_name);
        _glfw.wl.compositor_name = NULL;
    }
}

#define GLFW_LOOP_BACKEND wl
#include "main_loop.h"

const char *
_glfwPlatformGetVersionString(void) {
    (void)keep_going;
    return _GLFW_VERSION_NUMBER " Wayland"
#if defined(_POSIX_TIMERS) && defined(_POSIX_MONOTONIC_CLOCK)
                                " clock_gettime"
#else
                                " gettimeofday"
#endif
                                " evdev"
#if defined(_GLFW_BUILD_DLL)
                                " shared"
#endif
        ;
}
