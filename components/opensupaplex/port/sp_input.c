// SPDX-FileCopyrightText: 2026 Anne Jan Brouwer
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Keyboard, pointer and game controller for OpenSupaplex, made from the
// badge's keys and a USB mouse. This takes the place of upstream's
// src/sdl2/keyboard.c, controller.c and touchscreen.c.
//
// The game reads its keys as a state: a flag for each key it knows
// (keyboard.h), which updateKeyboardState() sets once a frame. The BSP sends
// PC set 1 scancodes, so this file keeps one "down" place for each code, 0x80
// more for the keys that have an E0 in front, and sets the flags from that.
//
// The game's menus want a mouse. Out of a level the arrow keys move the
// pointer, the left space bar is the left button and the right space bar
// the right one. The middle space bar is the space bar. In a level all three
// space bars are the space bar. A USB mouse moves the pointer too.
//
// The badge has six function keys and the game uses F1 to F10 and F12.
// With Fn held: F1 to F4 are F7 to F10, F6 is F12, minus and equals are
// keypad minus and plus (game speed), slash is keypad slash, Backspace is
// Delete, Tab is Insert, and the arrows are Page Up, Page Down, Home and End.
// Fn with F shows the frame rate. The volume keys change the speaker volume.
// The power button leaves the game.

#include "sp_input.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "audio_out.h"
#include "bsp/input.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sp_tanmatsu.h"
#include "usb_mouse.h"

// Upstream's headers
#include "controller.h"
#include "globals.h"
#include "keyboard.h"
#include "system.h"
#include "touchscreen.h"
#include "video.h"

static const char TAG[] = "input";

// Key codes: PC set 1, and 0x80 more for an E0 key.
enum {
    K_ESC       = 0x01,
    K_1         = 0x02,
    K_0         = 0x0b,
    K_MINUS     = 0x0c,
    K_EQUALS    = 0x0d,
    K_BACKSPACE = 0x0e,
    K_TAB       = 0x0f,
    K_Q         = 0x10,
    K_W         = 0x11,
    K_R         = 0x13,
    K_P         = 0x19,
    K_ENTER     = 0x1c,
    K_LCTRL     = 0x1d,
    K_S         = 0x1f,
    K_D         = 0x20,
    K_F         = 0x21,
    K_H         = 0x23,
    K_J         = 0x24,
    K_L         = 0x26,
    K_LSHIFT    = 0x2a,
    K_Z         = 0x2c,
    K_X         = 0x2d,
    K_C         = 0x2e,
    K_B         = 0x30,
    K_M         = 0x32,
    K_SLASH     = 0x35,
    K_RSHIFT    = 0x36,
    K_KPSTAR    = 0x37,
    K_LALT      = 0x38,
    K_SPACE     = 0x39,
    K_F1        = 0x3b,
    K_F5        = 0x3f,
    K_F6        = 0x40,
    K_F7        = 0x41,
    K_F10       = 0x44,
    K_NUMLOCK   = 0x45,
    K_SCROLL    = 0x46,
    K_KP7       = 0x47,
    K_KP8       = 0x48,
    K_KP9       = 0x49,
    K_KPMINUS   = 0x4a,
    K_KP4       = 0x4b,
    K_KP5       = 0x4c,
    K_KP6       = 0x4d,
    K_KPPLUS    = 0x4e,
    K_KP1       = 0x4f,
    K_KP2       = 0x50,
    K_KP3       = 0x51,
    K_KP0       = 0x52,
    K_KPDOT     = 0x53,
    K_F11       = 0x57,
    K_F12       = 0x58,
    K_KPENTER   = 0x9c,
    K_KPSLASH   = 0xb5,
    K_HOME      = 0xc7,
    K_UP        = 0xc8,
    K_PGUP      = 0xc9,
    K_LEFT      = 0xcb,
    K_RIGHT     = 0xcd,
    K_END       = 0xcf,
    K_DOWN      = 0xd0,
    K_PGDN      = 0xd1,
    K_INSERT    = 0xd2,
    K_DELETE    = 0xd3,
};

// With Fn held, a key is another key.
static const struct {
    uint8_t key;
    uint8_t with_fn;
} fn_keys[] = {
    {K_F1, K_F7},           {K_F1 + 1, K_F7 + 1},  {K_F1 + 2, K_F7 + 2}, {K_F1 + 3, K_F10},
    {K_F5, K_F11},          {K_F6, K_F12},         {K_MINUS, K_KPMINUS}, {K_EQUALS, K_KPPLUS},
    {K_SLASH, K_KPSLASH},   {K_BACKSPACE, K_DELETE}, {K_TAB, K_INSERT},  {K_UP, K_PGUP},
    {K_DOWN, K_PGDN},       {K_LEFT, K_HOME},      {K_RIGHT, K_END},
};

// The state the game sees. Only the game task touches these.
static uint8_t down[256];   // the key is down
static uint8_t fresh[256];  // went down since the game last looked
static uint8_t owed[256];   // went up before the game saw it down: up at its next look
static uint8_t sent[256];   // what each physical key sent when it went down (Fn may change)
static uint8_t last_key;    // the key that went down last and is still down, or 0

static bool    fn_held;
static uint8_t badge_spaces;   // bit 0 left, bit 1 middle, bit 2 right
static bool    usb_space_down;  // the space bar of a USB keyboard

// The pointer, in game pixels (the "window" is 320x200, see sp_video.c)
static float   pointer_x = kScreenWidth / 2, pointer_y = kScreenHeight / 2;
static uint8_t mouse_buttons;  // from a USB mouse: bit 0 left, bit 1 right
static uint8_t mouse_clicks;   // buttons that went down and up before the game looked
static int64_t arrows_since;   // when an arrow key went down to move the pointer, or 0
static int64_t last_move_us;

uint8_t gIsEscapeKeyPressed, gIs1KeyPressed, gIs2KeyPressed, gIs3KeyPressed, gIs4KeyPressed, gIs5KeyPressed,
    gIs6KeyPressed, gIs7KeyPressed, gIs8KeyPressed, gIs9KeyPressed, gIs0KeyPressed, gIsMinusKeyPressed,
    gIsEqualsKeyPressed, gIsQKeyPressed, gIsWKeyPressed, gIsRKeyPressed, gIsPKeyPressed, gIsEnterPressed,
    gIsLeftControlPressed, gIsSKeyPressed, gIsDKeyPressed, gIsHKeyPressed, gIsJKeyPressed, gIsLKeyPressed,
    gIsLeftShiftPressed, gIsZKeyPressed, gIsXKeyPressed, gIsCKeyPressed, gIsBKeyPressed, gIsMKeyPressed,
    gIsRightShiftPressed, gIsNumpadMultiplyPressed, gIsLeftAltPressed, gIsSpaceKeyPressed, gIsF1KeyPressed,
    gIsF2KeyPressed, gIsF3KeyPressed, gIsF4KeyPressed, gIsF5KeyPressed, gIsF6KeyPressed, gIsF7KeyPressed,
    gIsF8KeyPressed, gIsF9KeyPressed, gIsF10KeyPressed, gIsNumLockPressed, gIsScrollLockPressed,
    gIsHomeKeyPressed, gIsUpKeyPressed, gIsRePagKeyPressed, gIsNumpadMinusPressed, gIsLeftKeyPressed,
    gIsNumpad5Pressed, gIsRightKeyPressed, gIsNumpadPlusPressed, gIsEndKeyPressed, gIsDownKeyPressed,
    gIsAvPagKeyPressed, gIsInsertKeyPressed, gIsDelKeyPressed, gIsNumpadDividePressed, gIsF12KeyPressed;

static void key_event(uint8_t key, bool is_down) {
    if (key == 0) {
        return;
    }
    if (is_down) {
        if (!down[key]) {
            fresh[key] = 1;
        }
        down[key] = 1;
        owed[key] = 0;
        last_key  = key;
#ifndef SUPAPLEX_RELEASE
        ESP_LOGI(TAG, "key 0x%02x down%s", key, fn_held ? " (Fn)" : "");
#endif
    } else if (fresh[key]) {
        // The game has not seen it down yet: let it, once.
        owed[key] = 1;
    } else {
        down[key] = 0;
        if (last_key == key) {
            last_key = 0;
        }
    }
}

static uint8_t key_of(uint32_t scancode) {
    if ((scancode & 0xff00) == 0xe000) {
        return (uint8_t)(0x80 | (scancode & 0x7f));
    }
    return (scancode < 0x80) ? (uint8_t)scancode : 0;
}

static void handle_scancode(uint32_t code) {
    const bool release = (code & BSP_INPUT_SCANCODE_RELEASE_MODIFIER) != 0;
    code &= ~(uint32_t)BSP_INPUT_SCANCODE_RELEASE_MODIFIER;
    if (code == BSP_INPUT_SCANCODE_FN) {
        fn_held = !release;
        return;
    }
    if (code == BSP_INPUT_SCANCODE_SPACE) {
        // The badge's three space bars come as navigation events, which are
        // in the queue before this scancode. A USB keyboard sends only the
        // scancode.
        if (!release && badge_spaces == 0 && !usb_space_down) {
            usb_space_down = true;
            key_event(K_SPACE, true);
        } else if (release && usb_space_down && badge_spaces == 0) {
            usb_space_down = false;
            key_event(K_SPACE, false);
        }
        return;
    }
    const uint8_t key = key_of(code);
    if (key == 0) {
        return;
    }
    if (release) {
        // A key that went down before the game started has sent nothing.
        const uint8_t out = sent[key];
        sent[key]         = 0;
        key_event(out, false);
        return;
    }
    uint8_t out = key;
    if (fn_held) {
        if (key == K_F) {
            gShouldShowFPS = !gShouldShowFPS;
            out            = 0;
        } else {
            for (size_t i = 0; i < sizeof(fn_keys) / sizeof(fn_keys[0]); i++) {
                if (fn_keys[i].key == key) {
                    out = fn_keys[i].with_fn;
                    break;
                }
            }
        }
    }
    sent[key] = out;
    key_event(out, true);
}

static void badge_space(int bit, bool is_down) {
    const bool was = badge_spaces != 0;
    badge_spaces   = (uint8_t)(is_down ? (badge_spaces | bit) : (badge_spaces & ~bit));
    (void)was;
}

static void handle_navigation(const bsp_input_event_args_navigation_t* nav) {
    switch (nav->key) {
        case BSP_INPUT_NAVIGATION_KEY_SPACE_L:
            badge_space(1, nav->state);
            break;
        case BSP_INPUT_NAVIGATION_KEY_SPACE_M:
            badge_space(2, nav->state);
#if defined(CONFIG_BSP_TARGET_WHY2025)
            // A quick tap can go down and up between two looks of the menu: keep it as a click.
            if (nav->state && !gIsGameRunning) {
                mouse_clicks |= 1;
            }
#endif
            key_event(K_SPACE, nav->state);
            break;
        case BSP_INPUT_NAVIGATION_KEY_SPACE_R:
            badge_space(4, nav->state);
            break;
        case BSP_INPUT_NAVIGATION_KEY_VOLUME_UP:
        case BSP_INPUT_NAVIGATION_KEY_VOLUME_DOWN:
            if (nav->state) {
                audio_set_volume(audio_get_volume() + (nav->key == BSP_INPUT_NAVIGATION_KEY_VOLUME_UP ? 5 : -5));
            }
            break;
        default:
            break;  // everything else also arrives as a scancode
    }
}

// Lets go of every key. For when events were lost: the release of a key may
// be one of them.
static void release_all(void) {
    memset(down, 0, sizeof(down));
    memset(fresh, 0, sizeof(fresh));
    memset(owed, 0, sizeof(owed));
    memset(sent, 0, sizeof(sent));
    last_key       = 0;
    fn_held        = false;
    badge_spaces   = 0;
    usb_space_down = false;
}

// The BSP's input queue has 32 places, and what does not fit is lost. The
// game does not look for input while it loads or fades. So a task takes the
// events from the BSP at once, and keeps the ones the game wants in a queue
// with more room (tanmatsu-shadowwarrior: port/sw_input.c).
static QueueHandle_t bsp_queue, game_queue;
static TaskHandle_t  drain_handle;
static volatile bool stopped;
static volatile bool events_lost;

static bool power_button(const bsp_input_event_t* event) {
    return event->type == INPUT_EVENT_TYPE_ACTION && event->args_action.type == BSP_INPUT_ACTION_TYPE_POWER_BUTTON &&
           event->args_action.state;
}

static void drain_task(void* arg) {
    (void)arg;
    bsp_input_event_t event;
    for (;;) {
        if (xQueueReceive(bsp_queue, &event, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        bool wanted = false;
        switch (event.type) {
            case INPUT_EVENT_TYPE_SCANCODE:
                wanted = true;
                break;
            case INPUT_EVENT_TYPE_ACTION:
                // From here, and not from the game task: the second press
                // must also work for a game that no longer reads input.
                if (power_button(&event)) {
                    sp_tanmatsu_leave();
                }
                break;
            case INPUT_EVENT_TYPE_NAVIGATION:
                switch (event.args_navigation.key) {
                    case BSP_INPUT_NAVIGATION_KEY_SPACE_L:
                    case BSP_INPUT_NAVIGATION_KEY_SPACE_M:
                    case BSP_INPUT_NAVIGATION_KEY_SPACE_R:
                    case BSP_INPUT_NAVIGATION_KEY_VOLUME_UP:
                    case BSP_INPUT_NAVIGATION_KEY_VOLUME_DOWN:
                        wanted = true;
                        break;
                    default:
                        break;  // also arrives as a scancode
                }
                break;
            default:
                break;  // text: the game makes its own from the keys
        }
        if (wanted && xQueueSend(game_queue, &event, 0) != pdTRUE) {
            events_lost = true;
        }
    }
}

static void start_drain(void) {
    if (game_queue != NULL || stopped) {
        return;
    }
    if (bsp_input_get_queue(&bsp_queue) != ESP_OK || bsp_queue == NULL) {
        return;
    }
    // What was pressed before the game looked for input is not for the game.
    xQueueReset(bsp_queue);
    game_queue = xQueueCreate(256, sizeof(bsp_input_event_t));
    if (game_queue == NULL) {
        game_queue = bsp_queue;  // no memory: read the BSP's queue
        return;
    }
    // Above the USB host's tasks, below the picture and the sound
    if (xTaskCreatePinnedToCore(drain_task, "sp-input", 4096, NULL, 6, &drain_handle, 1) != pdPASS) {
        drain_handle = NULL;
        vQueueDelete(game_queue);
        game_queue = bsp_queue;
    }
}

void sp_input_stop(void) {
    stopped = true;
    // The power button can bring the drain task itself here. A task that
    // deletes itself does not return, and the caller has more to do.
    if (drain_handle != NULL && drain_handle != xTaskGetCurrentTaskHandle()) {
        vTaskDelete(drain_handle);
    }
    drain_handle = NULL;
}

// The pointer

// Out of a level the arrows move the pointer: slowly at first, so that a
// tap moves it a little, and faster after a second held. Time based, so the
// speed does not follow the frame rate (tanmatsu-redalert).
#define POINTER_SLOW 60.0f   // game pixels a second
#define POINTER_FAST 240.0f  // after POINTER_RAMP_US held
#define POINTER_RAMP_US 1000000

static void move_pointer(void) {
    const int64_t now = esp_timer_get_time();
    const float   dt  = last_move_us ? (float)(now - last_move_us) / 1e6f : 0.0f;
    last_move_us      = now;

    const int dx = (down[K_RIGHT] ? 1 : 0) - (down[K_LEFT] ? 1 : 0);
    const int dy = (down[K_DOWN] ? 1 : 0) - (down[K_UP] ? 1 : 0);
    if (gIsGameRunning || (dx == 0 && dy == 0)) {
        arrows_since = 0;
    } else {
        if (arrows_since == 0) {
            arrows_since = now;
        }
        const float held  = (float)(now - arrows_since) / POINTER_RAMP_US;
        const float speed = held >= 1.0f ? POINTER_FAST : POINTER_SLOW + (POINTER_FAST - POINTER_SLOW) * held * held;
        pointer_x += dx * speed * dt;
        pointer_y += dy * speed * dt;
    }

    int     mdx = 0, mdy = 0, wheel = 0;
    uint8_t buttons = 0, changed = 0;
    if (usb_mouse_poll(&mdx, &mdy, &wheel, &buttons, &changed)) {
        // A mouse counts in its own steps: about one game pixel for two.
        pointer_x += mdx * 0.5f;
        pointer_y += mdy * 0.5f;
        // A button that went down and up between two looks is still a click.
        mouse_clicks |= changed & ~buttons & ~mouse_buttons & 0x03;
        mouse_buttons = buttons & 0x03;
    }

    if (pointer_x < 0) pointer_x = 0;
    if (pointer_y < 0) pointer_y = 0;
    if (pointer_x > kScreenWidth - 1) pointer_x = kScreenWidth - 1;
    if (pointer_y > kScreenHeight - 1) pointer_y = kScreenHeight - 1;
}

void sp_input_pump(void) {
    if (stopped) {
        return;
    }
    start_drain();
    if (game_queue == NULL) {
        return;
    }
    bsp_input_event_t event;
    while (xQueueReceive(game_queue, &event, 0) == pdTRUE) {
        switch (event.type) {
            case INPUT_EVENT_TYPE_SCANCODE:
                handle_scancode(event.args_scancode.scancode);
                break;
            case INPUT_EVENT_TYPE_NAVIGATION:
                handle_navigation(&event.args_navigation);
                break;
            case INPUT_EVENT_TYPE_ACTION:
                // Only without the drain task, which keeps these.
                if (power_button(&event)) {
                    sp_tanmatsu_leave();
                }
                break;
            default:
                break;
        }
    }
    if (events_lost) {
        events_lost = false;
        ESP_LOGW(TAG, "Input events were lost: all keys up");
        release_all();
    }
    move_pointer();
}

// keyboard.h

// The game looks: keys that went up before it saw them go up now.
static void finish_taps(void) {
    for (int key = 0; key < 256; key++) {
        if (owed[key]) {
            owed[key] = 0;
            down[key] = 0;
            if (last_key == key) {
                last_key = 0;
            }
        }
        fresh[key] = 0;
    }
}

void updateKeyboardState(void) {
    handleSystemEvents();

    // In a level the left and right space bars are the space bar too.
    const bool space = down[K_SPACE] || (gIsGameRunning && (badge_spaces & 5));

    gIsEscapeKeyPressed      = down[K_ESC];
    gIsSpaceKeyPressed       = space;
    gIsUpKeyPressed          = down[K_UP] || down[K_KP8];
    gIsDownKeyPressed        = down[K_DOWN] || down[K_KP2];
    gIsLeftKeyPressed        = down[K_LEFT] || down[K_KP4];
    gIsRightKeyPressed       = down[K_RIGHT] || down[K_KP6];
    gIsInsertKeyPressed      = down[K_INSERT] || down[K_KP0];
    gIsEndKeyPressed         = down[K_END] || down[K_KP1];
    gIsAvPagKeyPressed       = down[K_PGDN] || down[K_KP3];
    gIsNumpad5Pressed        = down[K_KP5];
    gIsHomeKeyPressed        = down[K_HOME] || down[K_KP7];
    gIsRePagKeyPressed       = down[K_PGUP] || down[K_KP9];
    gIsDelKeyPressed         = down[K_DELETE] || down[K_KPDOT];
    gIsNumpadDividePressed   = down[K_KPSLASH];
    gIsNumpadMultiplyPressed = down[K_KPSTAR];
    gIsNumpadPlusPressed     = down[K_KPPLUS];
    gIsNumpadMinusPressed    = down[K_KPMINUS];
    gIsNumLockPressed        = down[K_NUMLOCK];
    gIsScrollLockPressed     = down[K_SCROLL];
    gIsLeftAltPressed        = down[K_LALT];
    gIsLeftShiftPressed      = down[K_LSHIFT];
    gIsRightShiftPressed     = down[K_RSHIFT];
    gIsEnterPressed          = down[K_ENTER] || down[K_KPENTER];
    gIsLeftControlPressed    = down[K_LCTRL];
    gIs1KeyPressed           = down[K_1];
    gIs2KeyPressed           = down[K_1 + 1];
    gIs3KeyPressed           = down[K_1 + 2];
    gIs4KeyPressed           = down[K_1 + 3];
    gIs5KeyPressed           = down[K_1 + 4];
    gIs6KeyPressed           = down[K_1 + 5];
    gIs7KeyPressed           = down[K_1 + 6];
    gIs8KeyPressed           = down[K_1 + 7];
    gIs9KeyPressed           = down[K_1 + 8];
    gIs0KeyPressed           = down[K_0];
    gIsMinusKeyPressed       = down[K_MINUS];
    gIsEqualsKeyPressed      = down[K_EQUALS];
    gIsQKeyPressed           = down[K_Q];
    gIsWKeyPressed           = down[K_W];
    gIsRKeyPressed           = down[K_R];
    gIsPKeyPressed           = down[K_P];
    gIsSKeyPressed           = down[K_S];
    gIsDKeyPressed           = down[K_D];
    gIsHKeyPressed           = down[K_H];
    gIsJKeyPressed           = down[K_J];
    gIsLKeyPressed           = down[K_L];
    gIsZKeyPressed           = down[K_Z];
    gIsXKeyPressed           = down[K_X];
    gIsCKeyPressed           = down[K_C];
    gIsBKeyPressed           = down[K_B];
    gIsMKeyPressed           = down[K_M];
    gIsF1KeyPressed          = down[K_F1];
    gIsF2KeyPressed          = down[K_F1 + 1];
    gIsF3KeyPressed          = down[K_F1 + 2];
    gIsF4KeyPressed          = down[K_F1 + 3];
    gIsF5KeyPressed          = down[K_F5];
    gIsF6KeyPressed          = down[K_F6];
    gIsF7KeyPressed          = down[K_F7];
    gIsF8KeyPressed          = down[K_F7 + 1];
    gIsF9KeyPressed          = down[K_F7 + 2];
    gIsF10KeyPressed         = down[K_F10];
    gIsF12KeyPressed         = down[K_F12];

    finish_taps();
}

uint8_t isAnyKeyPressed(void) {
    for (int key = 1; key < 256; key++) {
        if (down[key]) {
            return 1;
        }
    }
    return badge_spaces != 0;
}

// The characters of the keys 0x00 to 0x39 on a US keyboard, as the game's
// name entry takes them: capitals, digits, space and minus.
static const char key_chars[] = "\0\0"
                                "1234567890-\0"
                                "\b\0"
                                "QWERTYUIOP\0\0"
                                "\n\0"
                                "ASDFGHJKL\0\0\0"
                                "\0\0"
                                "ZXCVBNM\0\0\0"
                                "\0\0\0"
                                " ";
_Static_assert(sizeof(key_chars) == K_SPACE + 2, "key_chars does not match the key codes");

char characterForLastKeyPressed(void) {
    if (last_key <= K_SPACE) {
        return key_chars[last_key];
    }
    if (last_key == K_KPENTER) {
        return '\n';
    }
    if (last_key == K_KPMINUS) {
        return '-';
    }
    return '\0';
}

uint8_t areAnyF1ToF10KeysPressed(void) {
    return last_key >= K_F1 && last_key <= K_F10;
}

// The pointer, for video.h's getMouseState() and moveMouse()

void sp_input_pointer(int* x, int* y, uint8_t* left, uint8_t* right) {
    *x = (int)lroundf(pointer_x);
    *y = (int)lroundf(pointer_y);
    // Out of a level the left and right space bars are the mouse buttons.
    uint8_t spaces = gIsGameRunning ? 0 : badge_spaces;
#if defined(CONFIG_BSP_TARGET_WHY2025)
    // The WHY2025 has one space bar (sent as the middle one) and no left/right
    // bars: out of a level it is the left button, and Right Alt the right one.
    if (!gIsGameRunning) {
        spaces = (uint8_t)(((badge_spaces & 2) ? 1 : 0) | (down[0x80 | 0x38] ? 4 : 0));
    }
#endif
    *left                = (spaces & 1) || (mouse_buttons & 1) || (mouse_clicks & 1);
    *right               = (spaces & 4) || (mouse_buttons & 2) || (mouse_clicks & 2);
    mouse_clicks         = 0;
}

void sp_input_move_pointer(int x, int y) {
    pointer_x = (float)x;
    pointer_y = (float)y;
}

// controller.h: no game controller yet. A USB gamepad is a later step.

void initializeControllers(void) {
}

int8_t getGameControllerX(void) {
    return 0;
}

int8_t getGameControllerY(void) {
    return 0;
}

uint8_t getGameControllerButtonA(void) {
    return 0;
}

uint8_t getGameControllerButtonB(void) {
    return 0;
}

uint8_t getGameControllerButtonX(void) {
    return 0;
}

uint8_t getGameControllerButtonY(void) {
    return 0;
}

uint8_t getGameControllerButtonBack(void) {
    return 0;
}

uint8_t getGameControllerButtonStart(void) {
    return 0;
}

uint8_t getGameControllerButtonLeftShoulder(void) {
    return 0;
}

uint8_t getGameControllerButtonRightShoulder(void) {
    return 0;
}

uint8_t isAnyGameControllerButtonPressed(void) {
    return 0;
}

uint8_t getGameControllerConfirmButton(void) {
    return 0;
}

uint8_t getGameControllerCancelButton(void) {
    return 0;
}

void gameControllerEmulateMouse(float* x, float* y, uint8_t* leftButton, uint8_t* rightButton) {
    (void)x;
    (void)y;
    (void)leftButton;
    (void)rightButton;
}

// touchscreen.h: the badge has none.

uint8_t readTouchScreen(float* x, float* y) {
    (void)x;
    (void)y;
    return 0;
}
