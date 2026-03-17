/*
 * stm32-mkb-gamepad bridge — C rewrite
 * Reads Linux evdev keyboard + mouse, writes USB HID gamepad reports to /dev/hidg0.
 * Designed for STM32MP157F-DK1 running OpenSTLinux.
 *
 * Eliminates Python GC pauses and interpreter overhead for deterministic timing.
 * Uses epoll + timerfd for a fixed-rate 1 kHz loop with zero busy-waiting.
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
#include <linux/input.h>
#include <syslog.h>
#include <limits.h>

/* ─── Timing ─── */
#define TIMER_HZ             1000          /* 1 kHz fixed-rate loop */
#define TIMER_INTERVAL_NS    (1000000000L / TIMER_HZ)  /* 1 ms */
#define RESCAN_INTERVAL_MS   2000
#define REPORT_REFRESH_MS    10
#define HID_RETRY_DELAY_MS   200
#define DEBUG_STATE_MS        100

/* ─── Look tuning (matches hybrid profile) ─── */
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
#define MY_KEY_W       17
#define MY_KEY_A       30
#define MY_KEY_S       31
#define MY_KEY_D       32
#define MY_KEY_Q       16
#define MY_KEY_E       18
#define MY_KEY_R       19
#define MY_KEY_1        2
#define MY_KEY_2        3
#define MY_KEY_4        5
#define MY_KEY_6        7
#define MY_KEY_8        9
#define MY_KEY_F       33
#define MY_KEY_C       46
#define MY_KEY_V       47
#define MY_KEY_TAB     15
#define MY_KEY_ENTER   28
#define MY_KEY_SPACE   57
#define MY_KEY_LCTRL   29
#define MY_KEY_RCTRL   97
#define MY_KEY_LSHIFT  42
#define MY_KEY_RSHIFT  54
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

/* ─── Gamepad button bit indices (report positions, not Linux keycodes) ─── */
#define GP_SOUTH   0
#define GP_EAST    1
#define GP_WEST    2
#define GP_NORTH   3
#define GP_LB      4
#define GP_RB      5
#define GP_BACK    6
#define GP_START   7
#define GP_LS      8
#define GP_RS      9
#define GP_LT     10
#define GP_RT     11
#define GP_EXTRA  12

/* ─── Limits ─── */
#define MAX_INPUT_FDS   16
#define MAX_PRESSED    256
#define DEBUG_STATE_PATH "/tmp/stm32-mkb-state-c"

/* ─── Utility ─── */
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

/* ─── Bridge state ─── */
typedef struct {
    /* input fds */
    int input_fds[MAX_INPUT_FDS];
    char input_paths[MAX_INPUT_FDS][PATH_MAX];
    bool input_is_mouse[MAX_INPUT_FDS];
    int input_count;

    /* epoll */
    int epoll_fd;
    int timer_fd;

    /* HID */
    int hid_fd;
    uint64_t hid_retry_at;

    /* pressed keys (bitset for codes up to 767) */
    uint8_t pressed[96];  /* 768 bits */

    /* mouse accumulators */
    double mouse_dx;
    double mouse_dy;

    /* look state */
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

    /* report */
    uint8_t last_report[8];
    bool    has_last_report;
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

/* ─── Button mapping ─── */
static int button_bit_for_code(int code) {
    switch (code) {
        case MY_KEY_SPACE:  return GP_SOUTH;
        case MY_KEY_LCTRL:  return GP_EAST;
        case MY_KEY_RCTRL:  return GP_EAST;
        case MY_KEY_Q:      return GP_WEST;
        case MY_KEY_E:      return GP_NORTH;
        case MY_KEY_LSHIFT: return GP_LB;
        case MY_KEY_RSHIFT: return GP_LB;
        case MY_KEY_R:      return GP_RB;
        case MY_KEY_TAB:    return GP_BACK;
        case MY_KEY_ENTER:  return GP_START;
        case MY_KEY_C:      return GP_LS;
        case MY_KEY_V:      return GP_RS;
        case BTN_LEFT_CODE: return GP_LT;
        case BTN_RIGHT_CODE:return GP_RT;
        case BTN_MIDDLE_CODE:return GP_EXTRA;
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

/* ─── Look math ─── */
static double weighted_delta(double *history, int *count, int *idx, double delta) {
    int i_idx = *idx;
    history[i_idx] = delta;
    *idx = (i_idx + 1) % LOOK_HISTORY_SIZE;
    if (*count < LOOK_HISTORY_SIZE) (*count)++;

    double total = 0.0, weight_total = 0.0, weight = 1.0;
    int n = *count;
    /* iterate from oldest to newest — newest gets highest weight */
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

/* ─── HID ─── */
static void open_hid(Bridge *b) {
    if (b->hid_fd >= 0) return;
    uint64_t now = monotonic_ms();
    if (now < b->hid_retry_at) return;

    b->hid_fd = open("/dev/hidg0", O_WRONLY | O_NONBLOCK);
    if (b->hid_fd < 0) {
        b->hid_retry_at = now + HID_RETRY_DELAY_MS;
        if (now - b->last_hid_log >= 1000) {
            syslog(LOG_WARNING, "Cannot open /dev/hidg0: %s", strerror(errno));
            b->last_hid_log = now;
        }
    } else {
        syslog(LOG_INFO, "Opened /dev/hidg0 (fd=%d)", b->hid_fd);
    }
}

static void close_hid(Bridge *b, int retry_ms) {
    if (b->hid_fd >= 0) {
        close(b->hid_fd);
        b->hid_fd = -1;
        b->has_last_report = false;
        b->last_report_at = 0;
    }
    if (retry_ms > 0)
        b->hid_retry_at = monotonic_ms() + (uint64_t)retry_ms;
}

/* ─── Input device discovery ─── */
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

/* Resolve symlink to real path */
static char *resolve_path(const char *path) {
    static char buf[PATH_MAX];
    char *r = realpath(path, buf);
    return r;
}

static void rescan_inputs(Bridge *b, bool force) {
    uint64_t now = monotonic_ms();
    if (!force && (now - b->last_scan < RESCAN_INTERVAL_MS)) return;
    b->last_scan = now;

    /* Gather candidate paths */
    char kbd_paths[MAX_INPUT_FDS][PATH_MAX];
    int  kbd_count = 0;
    char mouse_path[PATH_MAX] = {0};

    glob_t g;
    /* keyboards: by-id and by-path */
    const char *kbd_patterns[] = {
        "/dev/input/by-id/*-event-kbd",
        "/dev/input/by-path/*-event-kbd",
    };
    for (int p = 0; p < 2; p++) {
        if (glob(kbd_patterns[p], 0, NULL, &g) == 0) {
            for (size_t i = 0; i < g.gl_pathc && kbd_count < MAX_INPUT_FDS; i++) {
                char *real = resolve_path(g.gl_pathv[i]);
                if (!real) continue;
                /* deduplicate */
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

    /* mouse: first match */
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

    /* Check if anything changed vs current */
    if (!force && b->input_count > 0) {
        /* Simple change detection: count match + mouse present */
        int expected = kbd_count + (mouse_path[0] ? 1 : 0);
        if (expected == b->input_count) return;  /* good enough heuristic */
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

/* ─── Event handling ─── */
static void handle_event(Bridge *b, uint16_t type, uint16_t code, int32_t value) {
    if (type == EV_KEY) {
        if (value)
            press_set(b, code);
        else
            press_clear(b, code);
    } else if (type == EV_REL) {
        if (code == REL_X)
            b->mouse_dx += (double)value;
        else if (code == REL_Y)
            b->mouse_dy += (double)value;
    }
}

static void drain_fd(Bridge *b, int fd) {
    struct input_event ev;
    for (;;) {
        ssize_t n = read(fd, &ev, sizeof(ev));
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            /* device lost */
            syslog(LOG_WARNING, "Lost input device (fd=%d): %s", fd, strerror(errno));
            rescan_inputs(b, true);
            return;
        }
        if (n != sizeof(ev)) return;
        if (ev.type == EV_SYN && ev.code == SYN_REPORT) continue;
        handle_event(b, ev.type, ev.code, ev.value);
    }
}

/* ─── Report building ─── */
static void build_report(Bridge *b, uint8_t report[8]) {
    update_look(b);

    uint16_t buttons = 0;
    /* Check each mapped key */
    static const int mapped_keys[] = {
        MY_KEY_SPACE, MY_KEY_LCTRL, MY_KEY_RCTRL, MY_KEY_Q, MY_KEY_E,
        MY_KEY_LSHIFT, MY_KEY_RSHIFT, MY_KEY_R, MY_KEY_TAB, MY_KEY_ENTER,
        MY_KEY_C, MY_KEY_V, BTN_LEFT_CODE, BTN_RIGHT_CODE, BTN_MIDDLE_CODE,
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

/* ─── Debug state dump ─── */
static void write_debug_state(Bridge *b, const uint8_t report[8]) {
    uint64_t now = monotonic_ms();
    if (now - b->last_debug_dump < DEBUG_STATE_MS) return;
    b->last_debug_dump = now;

    FILE *f = fopen(DEBUG_STATE_PATH, "w");
    if (!f) return;
    fprintf(f, "filtered_x=%.2f\nfiltered_y=%.2f\nflick_x=%.2f\nflick_y=%.2f\n"
               "look_x=%.2f\nlook_y=%.2f\nframe_gap=%.4f\nclipped_x=%d\nclipped_y=%d\n"
               "report=%d %d %d %d %d %d %d %d\n",
            b->filtered_x, b->filtered_y, b->flick_x, b->flick_y,
            b->look_x, b->look_y, b->last_frame_gap,
            (int)b->clipped_x, (int)b->clipped_y,
            report[0], report[1], report[2], report[3],
            report[4], report[5], report[6], report[7]);
    fclose(f);
}

/* ─── Send report ─── */
static void send_report(Bridge *b, bool force) {
    if (b->hid_fd < 0) {
        open_hid(b);
        if (b->hid_fd < 0) return;
    }

    uint8_t report[8];
    build_report(b, report);
    write_debug_state(b, report);

    uint64_t now = monotonic_ms();
    bool refresh_due = (now - b->last_report_at >= REPORT_REFRESH_MS);
    bool changed = !b->has_last_report || memcmp(report, b->last_report, 8) != 0;

    if (!force && !changed && !refresh_due) return;

    ssize_t n = write(b->hid_fd, report, 8);
    if (n == 8) {
        memcpy(b->last_report, report, 8);
        b->has_last_report = true;
        b->last_report_at = now;
    } else if (n < 0) {
        int e = errno;
        if (e == EAGAIN || e == EWOULDBLOCK) {
            if (now - b->last_block_log >= 1000) {
                syslog(LOG_WARNING, "HID write would block");
                b->last_block_log = now;
            }
        } else if (e == EPIPE || e == ESHUTDOWN || e == ENODEV || e == ECONNRESET) {
            if (now - b->last_hid_log >= 1000) {
                syslog(LOG_WARNING, "HID endpoint disconnected: %s", strerror(e));
                b->last_hid_log = now;
            }
            close_hid(b, HID_RETRY_DELAY_MS);
        }
    }
}

/* ─── Main loop ─── */
static void bridge_init(Bridge *b) {
    memset(b, 0, sizeof(*b));
    b->hid_fd = -1;
    for (int i = 0; i < MAX_INPUT_FDS; i++)
        b->input_fds[i] = -1;

    b->epoll_fd = epoll_create1(0);
    if (b->epoll_fd < 0) {
        syslog(LOG_ERR, "epoll_create1 failed: %s", strerror(errno));
        exit(1);
    }

    /* Create timerfd for fixed 1 kHz loop */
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
    send_report(b, true);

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

        /* Always drain input, but only send reports on timer tick */
        if (timer_fired) {
            rescan_inputs(b, false);
            send_report(b, false);
        }
    }
}

static void bridge_cleanup(Bridge *b) {
    close_inputs(b);
    close_hid(b, 0);
    if (b->timer_fd >= 0) close(b->timer_fd);
    if (b->epoll_fd >= 0) close(b->epoll_fd);
    unlink(DEBUG_STATE_PATH);
}

int main(int argc, char *argv[]) {
    (void)argc; (void)argv;

    openlog("stm32-mkb-bridge", LOG_PID | LOG_NDELAY, LOG_DAEMON);
    syslog(LOG_INFO, "Starting C bridge daemon (1 kHz timerfd loop)");

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    /* Request SCHED_FIFO real-time priority */
    struct sched_param sp;
    sp.sched_priority = 50;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) < 0) {
        syslog(LOG_WARNING, "Could not set SCHED_FIFO: %s (continuing with normal scheduling)", strerror(errno));
    } else {
        syslog(LOG_INFO, "Running with SCHED_FIFO priority 50");
    }

    Bridge bridge;
    bridge_init(&bridge);
    bridge_run(&bridge);
    bridge_cleanup(&bridge);

    syslog(LOG_INFO, "Bridge daemon exiting");
    closelog();
    return 0;
}
