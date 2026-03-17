/*
 * stm32-mkb-gamepad bridge v3
 * Adds Caps Lock toggle between controller mode and mouse+keyboard passthrough.
 *
 * Controller mode: same aim pipeline as v1/v2 → gamepad HID (hidg0)
 * M&K mode: keyboard → USB keyboard HID (hidg1), mouse → USB mouse HID (hidg2)
 *
 * Infrastructure: CPU pinning, mlockall, USB autosuspend disable (from v2).
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <signal.h>
#include <dirent.h>
#include <glob.h>
#include <sched.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <linux/input.h>
#include <syslog.h>
#include <limits.h>

/* ─── Timing ─── */
#define TIMER_HZ             1000
#define TIMER_INTERVAL_NS    (1000000000L / TIMER_HZ)
#define RESCAN_INTERVAL_MS   2000
#define REPORT_REFRESH_MS    10
#define HID_RETRY_DELAY_MS   200
#define DEBUG_STATE_MS        100

/* ─── Look tuning (identical to v1) ─── */
#define LOOK_HISTORY_SIZE       4
#define LOOK_X_DEADZONE         0.75
#define LOOK_Y_DEADZONE         0.75
#define LOOK_X_PRECISION_INPUT  9.0
#define LOOK_Y_PRECISION_INPUT  9.0
#define LOOK_X_TURN_INPUT       46.0
#define LOOK_Y_TURN_INPUT       46.0
#define LOOK_X_PRECISION_MIN    8.0
#define LOOK_Y_PRECISION_MIN    8.0
#define LOOK_X_PRECISION_MAX    34.0
#define LOOK_Y_PRECISION_MAX    30.0
#define LOOK_X_TURN_MAX         94.0
#define LOOK_Y_TURN_MAX         90.0
#define LOOK_X_PRECISION_EXP    1.55
#define LOOK_Y_PRECISION_EXP    1.55
#define LOOK_X_TURN_EXP         1.13
#define LOOK_Y_TURN_EXP         1.13
#define LOOK_X_ACCEL_SMOOTH     0.50
#define LOOK_Y_ACCEL_SMOOTH     0.50
#define LOOK_X_DECEL_SMOOTH     0.34
#define LOOK_Y_DECEL_SMOOTH     0.34
#define LOOK_X_RECENTER         0.77
#define LOOK_Y_RECENTER         0.77
#define LOOK_X_SENSITIVITY      0.92
#define LOOK_Y_SENSITIVITY      0.88
#define LOOK_Y_INVERT           true
#define LOOK_FLICK_TRIGGER      22.0
#define LOOK_FLICK_SCALE        0.45
#define LOOK_FLICK_MAX          26.0
#define LOOK_FLICK_DECAY        0.76
#define LOOK_BURST_FRAME_GAP_MS 12
#define LOOK_STALE_INPUT_MS     60
#define LOOK_FRAME_DELTA_LIMIT  220.0

/* ─── Key codes ─── */
#define MY_KEY_ESC      1
#define MY_KEY_1        2
#define MY_KEY_2        3
#define MY_KEY_3        4
#define MY_KEY_4        5
#define MY_KEY_5        6
#define MY_KEY_6        7
#define MY_KEY_7        8
#define MY_KEY_8        9
#define MY_KEY_9       10
#define MY_KEY_0       11
#define MY_KEY_MINUS   12
#define MY_KEY_EQUAL   13
#define MY_KEY_BKSP    14
#define MY_KEY_TAB     15
#define MY_KEY_Q       16
#define MY_KEY_W       17
#define MY_KEY_E       18
#define MY_KEY_R       19
#define MY_KEY_T       20
#define MY_KEY_Y       21
#define MY_KEY_U       22
#define MY_KEY_I       23
#define MY_KEY_O       24
#define MY_KEY_P       25
#define MY_KEY_ENTER   28
#define MY_KEY_LCTRL   29
#define MY_KEY_A       30
#define MY_KEY_S       31
#define MY_KEY_D       32
#define MY_KEY_F       33
#define MY_KEY_G       34
#define MY_KEY_H       35
#define MY_KEY_J       36
#define MY_KEY_K       37
#define MY_KEY_L       38
#define MY_KEY_LSHIFT  42
#define MY_KEY_Z       44
#define MY_KEY_X       45
#define MY_KEY_C       46
#define MY_KEY_V       47
#define MY_KEY_B       48
#define MY_KEY_N       49
#define MY_KEY_M       50
#define MY_KEY_RSHIFT  54
#define MY_KEY_LALT    56
#define MY_KEY_SPACE   57
#define MY_KEY_CAPSLOCK 58
#define MY_KEY_F1      59
#define MY_KEY_F2      60
#define MY_KEY_F3      61
#define MY_KEY_F4      62
#define MY_KEY_F5      63
#define MY_KEY_RCTRL   97
#define MY_KEY_RALT   100
#define MY_KEY_UP     103
#define MY_KEY_LEFT   105
#define MY_KEY_RIGHT  106
#define MY_KEY_DOWN   108
#define MY_KEY_KP2     80
#define MY_KEY_KP4     75
#define MY_KEY_KP6     77
#define MY_KEY_KP8     72

#define BTN_LEFT_CODE   0x110
#define BTN_RIGHT_CODE  0x111
#define BTN_MIDDLE_CODE 0x112
#define BTN_SIDE_CODE   0x113
#define BTN_EXTRA_CODE  0x114

/* ─── Gamepad button bit indices (16 buttons total) ─── */
#define GP_SOUTH   0    /* A */
#define GP_EAST    1    /* B */
#define GP_WEST    2    /* X */
#define GP_NORTH   3    /* Y */
#define GP_LB      4
#define GP_RB      5
#define GP_BACK    6    /* Select/View */
#define GP_START   7    /* Start/Menu */
#define GP_LS      8    /* Left Stick click */
#define GP_RS      9    /* Right Stick click */
#define GP_LT     10    /* Left Trigger */
#define GP_RT     11    /* Right Trigger */
#define GP_GUIDE  12    /* Guide/Home */
#define GP_AUX1   13    /* Extra 1 */
#define GP_AUX2   14    /* Extra 2 */
#define GP_AUX3   15    /* Extra 3 */

/* ─── Limits ─── */
#define MAX_INPUT_FDS   16
#define DEBUG_STATE_PATH "/tmp/stm32-mkb-state-v3"

/* ─── Mode ─── */
#define MODE_CONTROLLER  0
#define MODE_MK          1

/* ═══════════════════════════════════════════════════
 *  Evdev → USB HID keycode mapping
 * ═══════════════════════════════════════════════════ */

/* Returns USB HID keycode for a Linux evdev keycode, or 0 if unmapped/modifier */
static uint8_t evdev_to_hid(int code) {
    static const uint8_t table[] = {
        [1]  = 0x29,  /* ESC */
        [2]  = 0x1E,  /* 1 */
        [3]  = 0x1F,  /* 2 */
        [4]  = 0x20,  /* 3 */
        [5]  = 0x21,  /* 4 */
        [6]  = 0x22,  /* 5 */
        [7]  = 0x23,  /* 6 */
        [8]  = 0x24,  /* 7 */
        [9]  = 0x25,  /* 8 */
        [10] = 0x26,  /* 9 */
        [11] = 0x27,  /* 0 */
        [12] = 0x2D,  /* MINUS */
        [13] = 0x2E,  /* EQUAL */
        [14] = 0x2A,  /* BACKSPACE */
        [15] = 0x2B,  /* TAB */
        [16] = 0x14,  /* Q */
        [17] = 0x1A,  /* W */
        [18] = 0x08,  /* E */
        [19] = 0x15,  /* R */
        [20] = 0x17,  /* T */
        [21] = 0x1C,  /* Y */
        [22] = 0x18,  /* U */
        [23] = 0x0C,  /* I */
        [24] = 0x12,  /* O */
        [25] = 0x13,  /* P */
        [26] = 0x2F,  /* LEFTBRACE */
        [27] = 0x30,  /* RIGHTBRACE */
        [28] = 0x28,  /* ENTER */
        /* 29 = LCTRL → modifier */
        [30] = 0x04,  /* A */
        [31] = 0x16,  /* S */
        [32] = 0x07,  /* D */
        [33] = 0x09,  /* F */
        [34] = 0x0A,  /* G */
        [35] = 0x0B,  /* H */
        [36] = 0x0D,  /* J */
        [37] = 0x0E,  /* K */
        [38] = 0x0F,  /* L */
        [39] = 0x33,  /* SEMICOLON */
        [40] = 0x34,  /* APOSTROPHE */
        [41] = 0x35,  /* GRAVE */
        /* 42 = LSHIFT → modifier */
        [43] = 0x31,  /* BACKSLASH */
        [44] = 0x1D,  /* Z */
        [45] = 0x1B,  /* X */
        [46] = 0x06,  /* C */
        [47] = 0x19,  /* V */
        [48] = 0x05,  /* B */
        [49] = 0x11,  /* N */
        [50] = 0x10,  /* M */
        [51] = 0x36,  /* COMMA */
        [52] = 0x37,  /* DOT */
        [53] = 0x38,  /* SLASH */
        /* 54 = RSHIFT → modifier */
        [55] = 0x55,  /* KPASTERISK */
        /* 56 = LALT → modifier */
        [57] = 0x2C,  /* SPACE */
        /* 58 = CAPSLOCK → toggle, not forwarded */
        [59] = 0x3A,  /* F1 */
        [60] = 0x3B,  /* F2 */
        [61] = 0x3C,  /* F3 */
        [62] = 0x3D,  /* F4 */
        [63] = 0x3E,  /* F5 */
        [64] = 0x3F,  /* F6 */
        [65] = 0x40,  /* F7 */
        [66] = 0x41,  /* F8 */
        [67] = 0x42,  /* F9 */
        [68] = 0x43,  /* F10 */
        [69] = 0x53,  /* NUMLOCK */
        [70] = 0x47,  /* SCROLLLOCK */
        [71] = 0x5F,  /* KP7 */
        [72] = 0x60,  /* KP8 */
        [73] = 0x61,  /* KP9 */
        [74] = 0x56,  /* KPMINUS */
        [75] = 0x5C,  /* KP4 */
        [76] = 0x5D,  /* KP5 */
        [77] = 0x5E,  /* KP6 */
        [78] = 0x57,  /* KPPLUS */
        [79] = 0x59,  /* KP1 */
        [80] = 0x5A,  /* KP2 */
        [81] = 0x5B,  /* KP3 */
        [82] = 0x62,  /* KP0 */
        [83] = 0x63,  /* KPDOT */
        [87] = 0x44,  /* F11 */
        [88] = 0x45,  /* F12 */
        [96] = 0x58,  /* KPENTER */
        /* 97 = RCTRL → modifier */
        [98] = 0x54,  /* KPSLASH */
        [99] = 0x46,  /* SYSRQ/PRINTSCREEN */
        /* 100 = RALT → modifier */
        [102] = 0x4A, /* HOME */
        [103] = 0x52, /* UP */
        [104] = 0x4B, /* PAGEUP */
        [105] = 0x50, /* LEFT */
        [106] = 0x4F, /* RIGHT */
        [107] = 0x4D, /* END */
        [108] = 0x51, /* DOWN */
        [109] = 0x4E, /* PAGEDOWN */
        [110] = 0x49, /* INSERT */
        [111] = 0x4C, /* DELETE */
    };
    if (code < 0 || code >= (int)(sizeof(table)/sizeof(table[0])))
        return 0;
    return table[code];
}

/* Returns modifier bit (0-7) for a Linux evdev modifier key, or -1 */
static int evdev_modifier_bit(int code) {
    switch (code) {
        case 29:  return 0;  /* LCTRL */
        case 42:  return 1;  /* LSHIFT */
        case 56:  return 2;  /* LALT */
        case 125: return 3;  /* LMETA/GUI */
        case 97:  return 4;  /* RCTRL */
        case 54:  return 5;  /* RSHIFT */
        case 100: return 6;  /* RALT */
        case 126: return 7;  /* RMETA/GUI */
        default:  return -1;
    }
}

/* ═══════════════════════════════════════════════════
 *  Utility
 * ═══════════════════════════════════════════════════ */
static volatile sig_atomic_t g_running = 1;

static void signal_handler(int sig) {
    (void)sig;
    g_running = 0;
}

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static double monotonic_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int clamp_i(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static double fclamp(double v, double lo, double hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* ═══════════════════════════════════════════════════
 *  Bridge state
 * ═══════════════════════════════════════════════════ */
typedef struct {
    /* input fds */
    int input_fds[MAX_INPUT_FDS];
    char input_paths[MAX_INPUT_FDS][PATH_MAX];
    bool input_is_mouse[MAX_INPUT_FDS];
    int input_count;

    /* epoll */
    int epoll_fd;
    int timer_fd;

    /* HID devices */
    int hid_gamepad_fd;     /* /dev/hidg0 */
    int hid_keyboard_fd;    /* /dev/hidg1 */
    int hid_mouse_fd;       /* /dev/hidg2 */
    uint64_t hid_retry_at;

    /* Mode toggle */
    int mode;               /* MODE_CONTROLLER or MODE_MK */

    /* pressed keys (bitset for codes up to 767) */
    uint8_t pressed[96];    /* 768 bits */

    /* mouse accumulators */
    double mouse_dx;
    double mouse_dy;
    int    mouse_wheel;

    /* Controller mode: look state */
    double history_x[LOOK_HISTORY_SIZE];
    double history_y[LOOK_HISTORY_SIZE];
    int    history_count_x;
    int    history_count_y;
    int    history_idx_x;
    int    history_idx_y;

    double look_x;
    double look_y;
    double filtered_x;
    double filtered_y;
    double flick_x;
    double flick_y;
    double last_look_time;
    double last_frame_gap;
    bool   clipped_x;
    bool   clipped_y;

    /* M&K mode: keyboard tracking */
    uint8_t modifier_bits;       /* USB HID modifier byte */
    uint8_t last_kb_report[8];
    uint8_t last_mouse_report[4];

    /* report */
    uint8_t last_gamepad_report[8];
    bool    has_last_gamepad_report;
    uint64_t last_report_at;
    uint64_t last_scan;
    uint64_t last_debug_dump;

    /* rate-limited logging */
    uint64_t last_hid_log;
    uint64_t last_block_log;
} Bridge;

/* ─── Key pressed helpers ─── */
static inline void press_set(Bridge *b, int code) {
    if (code >= 0 && code < 768)
        b->pressed[code / 8] |= (1 << (code % 8));
}
static inline void press_clear(Bridge *b, int code) {
    if (code >= 0 && code < 768)
        b->pressed[code / 8] &= ~(1 << (code % 8));
}
static inline bool is_pressed(const Bridge *b, int code) {
    if (code < 0 || code >= 768) return false;
    return (b->pressed[code / 8] & (1 << (code % 8))) != 0;
}

/* ═══════════════════════════════════════════════════
 *  Controller mode: button mapping
 * ═══════════════════════════════════════════════════ */
static int button_bit_for_code(int code) {
    switch (code) {
        /* South / A */
        case MY_KEY_SPACE:  return GP_SOUTH;
        case MY_KEY_J:      return GP_SOUTH;
        /* East / B */
        case MY_KEY_LCTRL:  return GP_EAST;
        case MY_KEY_RCTRL:  return GP_EAST;
        case MY_KEY_K:      return GP_EAST;
        /* West / X */
        case MY_KEY_Q:      return GP_WEST;
        case MY_KEY_H:      return GP_WEST;
        /* North / Y */
        case MY_KEY_E:      return GP_NORTH;
        case MY_KEY_U:      return GP_NORTH;
        /* LB */
        case MY_KEY_LSHIFT: return GP_LB;
        case MY_KEY_RSHIFT: return GP_LB;
        /* RB */
        case MY_KEY_R:      return GP_RB;
        case MY_KEY_I:      return GP_RB;
        /* Back/Select */
        case MY_KEY_TAB:    return GP_BACK;
        case MY_KEY_BKSP:   return GP_BACK;
        /* Start/Menu */
        case MY_KEY_ENTER:  return GP_START;
        case MY_KEY_ESC:    return GP_START;
        /* Left Stick click */
        case MY_KEY_C:      return GP_LS;
        case MY_KEY_X:      return GP_LS;
        /* Right Stick click */
        case MY_KEY_V:      return GP_RS;
        case MY_KEY_Z:      return GP_RS;
        /* Left Trigger */
        case BTN_LEFT_CODE: return GP_LT;
        case MY_KEY_LALT:   return GP_LT;
        /* Right Trigger */
        case BTN_RIGHT_CODE:return GP_RT;
        case MY_KEY_RALT:   return GP_RT;
        /* Guide/Home */
        case BTN_MIDDLE_CODE:return GP_GUIDE;
        case MY_KEY_G:      return GP_GUIDE;
        /* Aux buttons */
        case MY_KEY_F:      return GP_AUX1;
        case MY_KEY_T:      return GP_AUX1;
        case MY_KEY_B:      return GP_AUX2;
        case MY_KEY_N:      return GP_AUX2;
        case MY_KEY_M:      return GP_AUX3;
        case MY_KEY_L:      return GP_AUX3;
        /* Mouse side buttons */
        case BTN_SIDE_CODE: return GP_AUX1;
        case BTN_EXTRA_CODE:return GP_AUX2;
        default:            return -1;
    }
}

/* ─── D-pad ─── */
static uint8_t hat_value(const Bridge *b) {
    bool up    = is_pressed(b, MY_KEY_UP) || is_pressed(b, MY_KEY_8) || is_pressed(b, MY_KEY_KP8);
    bool down  = is_pressed(b, MY_KEY_DOWN) || is_pressed(b, MY_KEY_2) || is_pressed(b, MY_KEY_KP2);
    bool left  = is_pressed(b, MY_KEY_LEFT) || is_pressed(b, MY_KEY_4) || is_pressed(b, MY_KEY_KP4);
    bool right = is_pressed(b, MY_KEY_RIGHT) || is_pressed(b, MY_KEY_6) || is_pressed(b, MY_KEY_KP6);
    if (up && right) return 1;
    if (right && down) return 3;
    if (down && left) return 5;
    if (left && up) return 7;
    if (up) return 0;
    if (right) return 2;
    if (down) return 4;
    if (left) return 6;
    return 15;
}

/* ─── Left stick from WASD ─── */
static uint8_t axis_from_keys(const Bridge *b, int neg, int pos) {
    bool n = is_pressed(b, neg);
    bool p = is_pressed(b, pos);
    if (n && !p) return 0;
    if (p && !n) return 255;
    return 128;
}

/* ═══════════════════════════════════════════════════
 *  Controller mode: look math (identical to v1)
 * ═══════════════════════════════════════════════════ */
static double weighted_delta(double *history, int *count, int *idx, double delta) {
    int i_idx = *idx;
    history[i_idx] = delta;
    *idx = (i_idx + 1) % LOOK_HISTORY_SIZE;
    if (*count < LOOK_HISTORY_SIZE) (*count)++;

    double total = 0.0, weight_total = 0.0, weight = 1.0;
    int n = *count;
    for (int i = 0; i < n; i++) {
        int ri = (i_idx - i + LOOK_HISTORY_SIZE) % LOOK_HISTORY_SIZE;
        total += history[ri] * weight;
        weight_total += weight;
        weight += 1.0;
    }
    return (weight_total > 0.0) ? total / weight_total : 0.0;
}

static double axis_target(double delta, double deadzone, double prec_in, double turn_in,
                           double prec_min, double prec_max, double turn_max,
                           double prec_exp, double turn_exp) {
    double amount = fabs(delta);
    if (amount <= deadzone) return 0.0;

    double target;
    if (amount <= prec_in) {
        double span = fmax(prec_in - deadzone, 1.0);
        double norm = fmin(1.0, (amount - deadzone) / span);
        target = prec_min + (prec_max - prec_min) * pow(norm, prec_exp);
    } else {
        double span = fmax(turn_in - prec_in, 1.0);
        double norm = fmin(1.0, (amount - prec_in) / span);
        target = prec_max + (turn_max - prec_max) * pow(norm, turn_exp);
    }
    return (delta < 0) ? -target : target;
}

static double update_flick(double flick, double raw_delta) {
    flick *= LOOK_FLICK_DECAY;
    double amount = fabs(raw_delta);
    if (amount > LOOK_FLICK_TRIGGER) {
        double boost = fmin(LOOK_FLICK_MAX, (amount - LOOK_FLICK_TRIGGER) * LOOK_FLICK_SCALE);
        if (raw_delta < 0)
            flick = fmax(-LOOK_FLICK_MAX, flick - boost);
        else
            flick = fmin(LOOK_FLICK_MAX, flick + boost);
    }
    if (fabs(flick) < 0.5) return 0.0;
    return flick;
}

static double step_axis(double current, double filtered, double flick,
                         double deadzone, double prec_in, double turn_in,
                         double prec_min, double prec_max, double turn_max,
                         double prec_exp, double turn_exp,
                         double accel_smooth, double decel_smooth, double recenter) {
    double base = axis_target(filtered, deadzone, prec_in, turn_in,
                               prec_min, prec_max, turn_max, prec_exp, turn_exp);
    double target = fclamp(base + flick, -127.0, 127.0);

    if (target == 0.0) {
        current *= recenter;
        if (fabs(current) < 0.5) return 0.0;
        return current;
    }
    double smoothing = (fabs(target) >= fabs(current) || current * target < 0)
                       ? accel_smooth : decel_smooth;
    current += (target - current) * smoothing;
    if (fabs(current) < 0.5 && fabs(target) < 0.5) return 0.0;
    return current;
}

static void clear_look_state(Bridge *b) {
    b->mouse_dx = 0.0;
    b->mouse_dy = 0.0;
    b->mouse_wheel = 0;
    memset(b->history_x, 0, sizeof(b->history_x));
    memset(b->history_y, 0, sizeof(b->history_y));
    b->history_count_x = 0;
    b->history_count_y = 0;
    b->history_idx_x = 0;
    b->history_idx_y = 0;
    b->look_x = 0.0;
    b->look_y = 0.0;
    b->filtered_x = 0.0;
    b->filtered_y = 0.0;
    b->flick_x = 0.0;
    b->flick_y = 0.0;
    b->clipped_x = false;
    b->clipped_y = false;
}

static void update_look(Bridge *b) {
    double now = monotonic_sec();
    double frame_gap = (b->last_look_time == 0.0) ? 0.0 : now - b->last_look_time;
    b->last_look_time = now;
    b->last_frame_gap = frame_gap;

    double raw_dx = b->mouse_dx * LOOK_X_SENSITIVITY;
    double raw_dy = b->mouse_dy * LOOK_Y_SENSITIVITY;
    if (LOOK_Y_INVERT) raw_dy = -raw_dy;
    b->mouse_dx = 0.0;
    b->mouse_dy = 0.0;

    b->clipped_x = false;
    b->clipped_y = false;

    double stale_sec = LOOK_STALE_INPUT_MS / 1000.0;
    double burst_sec = LOOK_BURST_FRAME_GAP_MS / 1000.0;

    if (frame_gap > stale_sec) {
        if (raw_dx != 0.0 || raw_dy != 0.0)
            syslog(LOG_WARNING, "Dropping stale look burst after %.3fs gap", frame_gap);
        clear_look_state(b);
        raw_dx = 0.0;
        raw_dy = 0.0;
    } else if (frame_gap > burst_sec) {
        if (fabs(raw_dx) > LOOK_FRAME_DELTA_LIMIT) {
            raw_dx = (raw_dx > 0.0) ? LOOK_FRAME_DELTA_LIMIT : -LOOK_FRAME_DELTA_LIMIT;
            b->flick_x *= 0.5;
            b->clipped_x = true;
        }
        if (fabs(raw_dy) > LOOK_FRAME_DELTA_LIMIT) {
            raw_dy = (raw_dy > 0.0) ? LOOK_FRAME_DELTA_LIMIT : -LOOK_FRAME_DELTA_LIMIT;
            b->flick_y *= 0.5;
            b->clipped_y = true;
        }
    }

    b->filtered_x = weighted_delta(b->history_x, &b->history_count_x, &b->history_idx_x, raw_dx);
    b->filtered_y = weighted_delta(b->history_y, &b->history_count_y, &b->history_idx_y, raw_dy);
    b->flick_x = update_flick(b->flick_x, raw_dx);
    b->flick_y = update_flick(b->flick_y, raw_dy);

    b->look_x = step_axis(b->look_x, b->filtered_x, b->flick_x,
                            LOOK_X_DEADZONE, LOOK_X_PRECISION_INPUT, LOOK_X_TURN_INPUT,
                            LOOK_X_PRECISION_MIN, LOOK_X_PRECISION_MAX, LOOK_X_TURN_MAX,
                            LOOK_X_PRECISION_EXP, LOOK_X_TURN_EXP,
                            LOOK_X_ACCEL_SMOOTH, LOOK_X_DECEL_SMOOTH, LOOK_X_RECENTER);
    b->look_y = step_axis(b->look_y, b->filtered_y, b->flick_y,
                            LOOK_Y_DEADZONE, LOOK_Y_PRECISION_INPUT, LOOK_Y_TURN_INPUT,
                            LOOK_Y_PRECISION_MIN, LOOK_Y_PRECISION_MAX, LOOK_Y_TURN_MAX,
                            LOOK_Y_PRECISION_EXP, LOOK_Y_TURN_EXP,
                            LOOK_Y_ACCEL_SMOOTH, LOOK_Y_DECEL_SMOOTH, LOOK_Y_RECENTER);
}

static uint8_t clamp_axis(double v) {
    int r = (int)round(128.0 + v);
    return (uint8_t)clamp_i(r, 0, 255);
}

/* ═══════════════════════════════════════════════════
 *  HID device management
 * ═══════════════════════════════════════════════════ */
static int open_hid_dev(const char *path) {
    int fd = open(path, O_WRONLY | O_NONBLOCK);
    if (fd < 0)
        syslog(LOG_WARNING, "Cannot open %s: %s", path, strerror(errno));
    else
        syslog(LOG_INFO, "Opened %s (fd=%d)", path, fd);
    return fd;
}

static void open_all_hid(Bridge *b) {
    uint64_t now = monotonic_ms();
    if (now < b->hid_retry_at) return;

    if (b->hid_gamepad_fd < 0)
        b->hid_gamepad_fd = open_hid_dev("/dev/hidg0");
    if (b->hid_keyboard_fd < 0)
        b->hid_keyboard_fd = open_hid_dev("/dev/hidg1");
    if (b->hid_mouse_fd < 0)
        b->hid_mouse_fd = open_hid_dev("/dev/hidg2");

    /* If gamepad (primary) failed, retry later */
    if (b->hid_gamepad_fd < 0) {
        b->hid_retry_at = now + HID_RETRY_DELAY_MS;
        if (now - b->last_hid_log >= 1000) {
            syslog(LOG_WARNING, "HID devices not ready, retrying...");
            b->last_hid_log = now;
        }
    }
}

static void close_all_hid(Bridge *b, int retry_ms) {
    if (b->hid_gamepad_fd >= 0) { close(b->hid_gamepad_fd); b->hid_gamepad_fd = -1; }
    if (b->hid_keyboard_fd >= 0) { close(b->hid_keyboard_fd); b->hid_keyboard_fd = -1; }
    if (b->hid_mouse_fd >= 0) { close(b->hid_mouse_fd); b->hid_mouse_fd = -1; }
    b->has_last_gamepad_report = false;
    b->last_report_at = 0;
    if (retry_ms > 0)
        b->hid_retry_at = monotonic_ms() + (uint64_t)retry_ms;
}

static bool hid_write(int fd, const void *data, size_t len) {
    if (fd < 0) return false;
    ssize_t n = write(fd, data, len);
    if (n == (ssize_t)len) return true;
    if (n < 0 && (errno == EPIPE || errno == ESHUTDOWN || errno == ENODEV))
        return false;
    return false;  /* partial or would-block */
}

/* ═══════════════════════════════════════════════════
 *  Mode switching
 * ═══════════════════════════════════════════════════ */

/* Send neutral gamepad report (all centered, no buttons) */
static void send_neutral_gamepad(Bridge *b) {
    uint8_t report[8] = {0, 0, 0x0F, 128, 128, 128, 128, 0};
    hid_write(b->hid_gamepad_fd, report, 8);
    memcpy(b->last_gamepad_report, report, 8);
    b->has_last_gamepad_report = true;
}

/* Send release-all keyboard report */
static void send_release_keyboard(Bridge *b) {
    uint8_t report[8] = {0};
    hid_write(b->hid_keyboard_fd, report, 8);
    memcpy(b->last_kb_report, report, 8);
}

/* Send release-all mouse report */
static void send_release_mouse(Bridge *b) {
    uint8_t report[4] = {0};
    hid_write(b->hid_mouse_fd, report, 4);
    memcpy(b->last_mouse_report, report, 4);
}

static void switch_mode(Bridge *b, int new_mode) {
    if (b->mode == new_mode) return;

    if (new_mode == MODE_MK) {
        /* Switching to M&K: release gamepad, clear look state */
        clear_look_state(b);
        send_neutral_gamepad(b);
        b->modifier_bits = 0;
        syslog(LOG_INFO, "Mode: Mouse & Keyboard");
    } else {
        /* Switching to Controller: release keyboard+mouse, clear pressed state */
        send_release_keyboard(b);
        send_release_mouse(b);
        clear_look_state(b);
        memset(b->pressed, 0, sizeof(b->pressed));
        b->modifier_bits = 0;
        syslog(LOG_INFO, "Mode: Controller");
    }

    b->mode = new_mode;
}

/* ═══════════════════════════════════════════════════
 *  Input device discovery
 * ═══════════════════════════════════════════════════ */
static void close_inputs(Bridge *b) {
    for (int i = 0; i < b->input_count; i++) {
        if (b->input_fds[i] >= 0) {
            epoll_ctl(b->epoll_fd, EPOLL_CTL_DEL, b->input_fds[i], NULL);
            close(b->input_fds[i]);
        }
    }
    b->input_count = 0;
}

static bool register_input(Bridge *b, const char *path, bool is_mouse) {
    if (b->input_count >= MAX_INPUT_FDS) return false;

    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        syslog(LOG_WARNING, "Cannot open input %s: %s", path, strerror(errno));
        return false;
    }

    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = fd;
    if (epoll_ctl(b->epoll_fd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        syslog(LOG_WARNING, "epoll_ctl add %s failed: %s", path, strerror(errno));
        close(fd);
        return false;
    }

    int idx = b->input_count++;
    b->input_fds[idx] = fd;
    b->input_is_mouse[idx] = is_mouse;
    snprintf(b->input_paths[idx], PATH_MAX, "%s", path);
    syslog(LOG_INFO, "%s: %s (fd=%d)", is_mouse ? "Mouse" : "Keyboard", path, fd);
    return true;
}

static char *resolve_path(const char *path) {
    static char buf[PATH_MAX];
    char *r = realpath(path, buf);
    return r;
}

static void rescan_inputs(Bridge *b, bool force) {
    uint64_t now = monotonic_ms();
    if (!force && (now - b->last_scan < RESCAN_INTERVAL_MS)) return;
    b->last_scan = now;

    char kbd_paths[MAX_INPUT_FDS][PATH_MAX];
    int  kbd_count = 0;
    char mouse_path[PATH_MAX] = {0};

    glob_t g;
    const char *kbd_patterns[] = {
        "/dev/input/by-id/*-event-kbd",
        "/dev/input/by-path/*-event-kbd",
    };
    for (int p = 0; p < 2; p++) {
        if (glob(kbd_patterns[p], 0, NULL, &g) == 0) {
            for (size_t i = 0; i < g.gl_pathc && kbd_count < MAX_INPUT_FDS; i++) {
                char *real = resolve_path(g.gl_pathv[i]);
                if (!real) continue;
                bool dup = false;
                for (int k = 0; k < kbd_count; k++) {
                    if (strcmp(kbd_paths[k], real) == 0) { dup = true; break; }
                }
                if (!dup) {
                    snprintf(kbd_paths[kbd_count++], PATH_MAX, "%s", real);
                }
            }
            globfree(&g);
        }
    }

    const char *mouse_patterns[] = {
        "/dev/input/by-id/*-event-mouse",
        "/dev/input/by-path/*-event-mouse",
    };
    for (int p = 0; p < 2 && mouse_path[0] == 0; p++) {
        if (glob(mouse_patterns[p], 0, NULL, &g) == 0) {
            for (size_t i = 0; i < g.gl_pathc; i++) {
                char *real = resolve_path(g.gl_pathv[i]);
                if (real) {
                    snprintf(mouse_path, PATH_MAX, "%s", real);
                    break;
                }
            }
            globfree(&g);
        }
    }

    if (!force && b->input_count > 0) {
        int expected = kbd_count + (mouse_path[0] ? 1 : 0);
        if (expected == b->input_count) return;
    }

    syslog(LOG_INFO, "Rescanning inputs (%d keyboards, mouse=%s)",
           kbd_count, mouse_path[0] ? "yes" : "no");

    close_inputs(b);
    for (int k = 0; k < kbd_count; k++) {
        register_input(b, kbd_paths[k], false);
    }
    if (mouse_path[0]) {
        register_input(b, mouse_path, true);
    }
}

/* ═══════════════════════════════════════════════════
 *  Event handling
 * ═══════════════════════════════════════════════════ */
static void handle_event(Bridge *b, uint16_t type, uint16_t code, int32_t value) {
    if (type == EV_KEY) {
        /* Caps Lock toggle — only on key-down (value=1), not repeat (value=2) */
        if (code == MY_KEY_CAPSLOCK && value == 1) {
            switch_mode(b, (b->mode == MODE_CONTROLLER) ? MODE_MK : MODE_CONTROLLER);
            return;
        }

        /* Track pressed state for both modes */
        if (value)
            press_set(b, code);
        else
            press_clear(b, code);

        /* M&K mode: track modifier bits */
        if (b->mode == MODE_MK) {
            int mod_bit = evdev_modifier_bit(code);
            if (mod_bit >= 0) {
                if (value)
                    b->modifier_bits |= (1 << mod_bit);
                else
                    b->modifier_bits &= ~(1 << mod_bit);
            }
        }
    } else if (type == EV_REL) {
        if (code == REL_X)
            b->mouse_dx += (double)value;
        else if (code == REL_Y)
            b->mouse_dy += (double)value;
        else if (code == REL_WHEEL)
            b->mouse_wheel += value;
    }
}

static void drain_fd(Bridge *b, int fd) {
    struct input_event ev;
    for (;;) {
        ssize_t n = read(fd, &ev, sizeof(ev));
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            syslog(LOG_WARNING, "Lost input device (fd=%d): %s", fd, strerror(errno));
            rescan_inputs(b, true);
            return;
        }
        if (n != sizeof(ev)) return;
        if (ev.type == EV_SYN && ev.code == SYN_REPORT) continue;
        handle_event(b, ev.type, ev.code, ev.value);
    }
}

/* ═══════════════════════════════════════════════════
 *  Controller mode: report building
 * ═══════════════════════════════════════════════════ */
static void build_gamepad_report(Bridge *b, uint8_t report[8]) {
    update_look(b);

    uint16_t buttons = 0;
    static const int mapped_keys[] = {
        MY_KEY_SPACE, MY_KEY_J, MY_KEY_LCTRL, MY_KEY_RCTRL, MY_KEY_K,
        MY_KEY_Q, MY_KEY_H, MY_KEY_E, MY_KEY_U,
        MY_KEY_LSHIFT, MY_KEY_RSHIFT, MY_KEY_R, MY_KEY_I,
        MY_KEY_TAB, MY_KEY_BKSP, MY_KEY_ENTER, MY_KEY_ESC,
        MY_KEY_C, MY_KEY_X, MY_KEY_V, MY_KEY_Z,
        MY_KEY_LALT, MY_KEY_RALT,
        BTN_LEFT_CODE, BTN_RIGHT_CODE, BTN_MIDDLE_CODE,
        BTN_SIDE_CODE, BTN_EXTRA_CODE,
        MY_KEY_F, MY_KEY_T, MY_KEY_G, MY_KEY_B, MY_KEY_N, MY_KEY_M, MY_KEY_L,
    };
    for (int i = 0; i < (int)(sizeof(mapped_keys)/sizeof(mapped_keys[0])); i++) {
        int code = mapped_keys[i];
        if (is_pressed(b, code)) {
            int bit = button_bit_for_code(code);
            if (bit >= 0) buttons |= (1 << bit);
        }
    }

    report[0] = buttons & 0xFF;
    report[1] = (buttons >> 8) & 0xFF;
    report[2] = hat_value(b) & 0x0F;
    report[3] = axis_from_keys(b, MY_KEY_A, MY_KEY_D);
    report[4] = axis_from_keys(b, MY_KEY_W, MY_KEY_S);
    report[5] = clamp_axis(b->look_x);
    report[6] = clamp_axis(b->look_y);
    report[7] = 0;
}

/* ═══════════════════════════════════════════════════
 *  M&K mode: report building
 * ═══════════════════════════════════════════════════ */
static void build_keyboard_report(Bridge *b, uint8_t report[8]) {
    report[0] = b->modifier_bits;
    report[1] = 0;  /* reserved */

    int slot = 2;
    /* Scan pressed keys and fill up to 6 HID keycodes */
    for (int byte = 0; byte < 96 && slot < 8; byte++) {
        uint8_t bits = b->pressed[byte];
        if (!bits) continue;
        for (int bit = 0; bit < 8 && slot < 8; bit++) {
            if (!(bits & (1 << bit))) continue;
            int code = byte * 8 + bit;
            if (code == MY_KEY_CAPSLOCK) continue;  /* don't forward toggle key */
            uint8_t hid = evdev_to_hid(code);
            if (hid != 0)
                report[slot++] = hid;
        }
    }
    /* Fill remaining slots with 0 */
    while (slot < 8) report[slot++] = 0;
}

static void build_mouse_report(Bridge *b, uint8_t report[4]) {
    /* Buttons: bit0=left, bit1=right, bit2=middle */
    uint8_t buttons = 0;
    if (is_pressed(b, BTN_LEFT_CODE))   buttons |= 0x01;
    if (is_pressed(b, BTN_RIGHT_CODE))  buttons |= 0x02;
    if (is_pressed(b, BTN_MIDDLE_CODE)) buttons |= 0x04;
    report[0] = buttons;

    /* Relative X/Y — clamp accumulated delta to signed 8-bit */
    int dx = clamp_i((int)b->mouse_dx, -127, 127);
    int dy = clamp_i((int)b->mouse_dy, -127, 127);
    report[1] = (uint8_t)(int8_t)dx;
    report[2] = (uint8_t)(int8_t)dy;
    b->mouse_dx = 0.0;
    b->mouse_dy = 0.0;

    /* Wheel */
    int wheel = clamp_i(b->mouse_wheel, -127, 127);
    report[3] = (uint8_t)(int8_t)wheel;
    b->mouse_wheel = 0;
}

/* ═══════════════════════════════════════════════════
 *  Debug state dump
 * ═══════════════════════════════════════════════════ */
static void write_debug_state(Bridge *b, const uint8_t report[8]) {
    uint64_t now = monotonic_ms();
    if (now - b->last_debug_dump < DEBUG_STATE_MS) return;
    b->last_debug_dump = now;

    FILE *f = fopen(DEBUG_STATE_PATH, "w");
    if (!f) return;
    fprintf(f, "mode=%s\n", b->mode == MODE_CONTROLLER ? "controller" : "m&k");
    if (b->mode == MODE_CONTROLLER) {
        fprintf(f, "filtered_x=%.2f\nfiltered_y=%.2f\nflick_x=%.2f\nflick_y=%.2f\n"
                   "look_x=%.2f\nlook_y=%.2f\nframe_gap=%.4f\nclipped_x=%d\nclipped_y=%d\n"
                   "report=%d %d %d %d %d %d %d %d\n",
                b->filtered_x, b->filtered_y, b->flick_x, b->flick_y,
                b->look_x, b->look_y, b->last_frame_gap,
                (int)b->clipped_x, (int)b->clipped_y,
                report[0], report[1], report[2], report[3],
                report[4], report[5], report[6], report[7]);
    } else {
        fprintf(f, "kb_report=%d %d %d %d %d %d %d %d\n"
                   "mouse_report=%d %d %d %d\n",
                b->last_kb_report[0], b->last_kb_report[1],
                b->last_kb_report[2], b->last_kb_report[3],
                b->last_kb_report[4], b->last_kb_report[5],
                b->last_kb_report[6], b->last_kb_report[7],
                b->last_mouse_report[0], b->last_mouse_report[1],
                b->last_mouse_report[2], b->last_mouse_report[3]);
    }
    fclose(f);
}

/* ═══════════════════════════════════════════════════
 *  Send reports
 * ═══════════════════════════════════════════════════ */
static void send_reports(Bridge *b, bool force) {
    if (b->hid_gamepad_fd < 0) {
        open_all_hid(b);
        if (b->hid_gamepad_fd < 0) return;
    }

    uint64_t now = monotonic_ms();
    bool refresh_due = (now - b->last_report_at >= REPORT_REFRESH_MS);

    if (b->mode == MODE_CONTROLLER) {
        /* Controller mode: gamepad report only */
        uint8_t report[8];
        build_gamepad_report(b, report);
        write_debug_state(b, report);

        bool changed = !b->has_last_gamepad_report || memcmp(report, b->last_gamepad_report, 8) != 0;
        if (force || changed || refresh_due) {
            if (hid_write(b->hid_gamepad_fd, report, 8)) {
                memcpy(b->last_gamepad_report, report, 8);
                b->has_last_gamepad_report = true;
                b->last_report_at = now;
            } else {
                close_all_hid(b, HID_RETRY_DELAY_MS);
            }
        }
    } else {
        /* M&K mode: keyboard + mouse reports */
        /* Consume accumulated mouse movement (so it doesn't pile up) */
        b->mouse_dx = b->mouse_dx;  /* kept for build_mouse_report */
        b->mouse_dy = b->mouse_dy;

        /* Keyboard report */
        uint8_t kb_report[8];
        build_keyboard_report(b, kb_report);
        bool kb_changed = memcmp(kb_report, b->last_kb_report, 8) != 0;
        if (force || kb_changed) {
            hid_write(b->hid_keyboard_fd, kb_report, 8);
            memcpy(b->last_kb_report, kb_report, 8);
        }

        /* Mouse report */
        uint8_t mouse_report[4];
        build_mouse_report(b, mouse_report);
        bool mouse_changed = memcmp(mouse_report, b->last_mouse_report, 4) != 0;
        if (force || mouse_changed || refresh_due) {
            hid_write(b->hid_mouse_fd, mouse_report, 4);
            memcpy(b->last_mouse_report, mouse_report, 4);
            b->last_report_at = now;
        }

        write_debug_state(b, kb_report);
    }
}

/* ═══════════════════════════════════════════════════
 *  Disable USB autosuspend
 * ═══════════════════════════════════════════════════ */
static void disable_usb_autosuspend(void) {
    glob_t g;
    if (glob("/sys/bus/usb/devices/*/power/control", 0, NULL, &g) != 0) return;
    for (size_t i = 0; i < g.gl_pathc; i++) {
        int fd = open(g.gl_pathv[i], O_WRONLY);
        if (fd >= 0) {
            if (write(fd, "on", 2) == 2)
                syslog(LOG_DEBUG, "Disabled autosuspend: %s", g.gl_pathv[i]);
            close(fd);
        }
    }
    globfree(&g);
}

/* ═══════════════════════════════════════════════════
 *  Main loop
 * ═══════════════════════════════════════════════════ */
static void bridge_init(Bridge *b) {
    memset(b, 0, sizeof(*b));
    b->hid_gamepad_fd = -1;
    b->hid_keyboard_fd = -1;
    b->hid_mouse_fd = -1;
    b->mode = MODE_CONTROLLER;
    for (int i = 0; i < MAX_INPUT_FDS; i++)
        b->input_fds[i] = -1;

    b->epoll_fd = epoll_create1(0);
    if (b->epoll_fd < 0) {
        syslog(LOG_ERR, "epoll_create1 failed: %s", strerror(errno));
        exit(1);
    }

    b->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    if (b->timer_fd < 0) {
        syslog(LOG_ERR, "timerfd_create failed: %s", strerror(errno));
        exit(1);
    }
    struct itimerspec its = {
        .it_interval = { .tv_sec = 0, .tv_nsec = TIMER_INTERVAL_NS },
        .it_value    = { .tv_sec = 0, .tv_nsec = TIMER_INTERVAL_NS },
    };
    timerfd_settime(b->timer_fd, 0, &its, NULL);

    struct epoll_event tev;
    tev.events = EPOLLIN;
    tev.data.fd = b->timer_fd;
    epoll_ctl(b->epoll_fd, EPOLL_CTL_ADD, b->timer_fd, &tev);
}

static void bridge_run(Bridge *b) {
    rescan_inputs(b, true);
    send_reports(b, true);

    struct epoll_event events[MAX_INPUT_FDS + 1];
    while (g_running) {
        int nfds = epoll_wait(b->epoll_fd, events, MAX_INPUT_FDS + 1, 5);

        bool timer_fired = false;
        for (int i = 0; i < nfds; i++) {
            int fd = events[i].data.fd;
            if (fd == b->timer_fd) {
                uint64_t expirations;
                (void)read(b->timer_fd, &expirations, sizeof(expirations));
                timer_fired = true;
            } else {
                drain_fd(b, fd);
            }
        }

        if (timer_fired) {
            rescan_inputs(b, false);
            send_reports(b, false);
        }
    }
}

static void bridge_cleanup(Bridge *b) {
    close_inputs(b);
    close_all_hid(b, 0);
    if (b->timer_fd >= 0) close(b->timer_fd);
    if (b->epoll_fd >= 0) close(b->epoll_fd);
    unlink(DEBUG_STATE_PATH);
}

int main(int argc, char *argv[]) {
    (void)argc; (void)argv;

    openlog("stm32-mkb-bridge-v3", LOG_PID | LOG_NDELAY, LOG_DAEMON);
    syslog(LOG_INFO, "Starting C bridge v3 (Caps Lock toggles controller/M&K)");

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    struct sched_param sp;
    sp.sched_priority = 50;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) < 0) {
        syslog(LOG_WARNING, "Could not set SCHED_FIFO: %s", strerror(errno));
    } else {
        syslog(LOG_INFO, "Running with SCHED_FIFO priority 50");
    }

    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(0, &cpuset);
    if (sched_setaffinity(0, sizeof(cpuset), &cpuset) < 0) {
        syslog(LOG_WARNING, "Could not pin to CPU 0: %s", strerror(errno));
    } else {
        syslog(LOG_INFO, "Pinned to CPU core 0");
    }

    if (mlockall(MCL_CURRENT | MCL_FUTURE) < 0) {
        syslog(LOG_WARNING, "mlockall failed: %s", strerror(errno));
    }

    disable_usb_autosuspend();

    Bridge bridge;
    bridge_init(&bridge);
    bridge_run(&bridge);
    bridge_cleanup(&bridge);

    syslog(LOG_INFO, "Bridge v3 daemon exiting");
    closelog();
    return 0;
}
