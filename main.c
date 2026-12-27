#include "wlr-virtual-pointer.h"
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <glob.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#define ANSI_RED "\x1b[31m"
#define ANSI_BLUE "\x1b[34m"
#define ANSI_BOLD "\x1b[1m"
#define ANSI_RESET "\x1b[0m"

#define MAX_CPS 1000000
#define NSEC_PER_SEC 1000000000LL
#define NSEC_PER_MSEC 1000000LL
#define MAX_HOLD_MS 1000

static bool stdout_color = false;
static bool stderr_color = false;

#define COLOR(enabled, code) ((enabled) ? (code) : "")

#define INFO(...)                                                                                  \
    do {                                                                                           \
        fprintf(stdout, "[%si%s] ", COLOR(stdout_color, ANSI_BLUE),                                \
                COLOR(stdout_color, ANSI_RESET));                                                  \
        fprintf(stdout, __VA_ARGS__);                                                              \
    } while (0)

#define ERR(...)                                                                                   \
    do {                                                                                           \
        int saved_errno = errno;                                                                   \
        fprintf(stderr, "[%se%s] ", COLOR(stderr_color, ANSI_RED),                                 \
                COLOR(stderr_color, ANSI_RESET));                                                  \
        errno = saved_errno;                                                                       \
        fprintf(stderr, __VA_ARGS__);                                                              \
    } while (0)

static volatile sig_atomic_t running = 1;

static void int_handler(int sig) {
    running = 0;
    (void)sig;
}

struct Keyboard {
    int  fd; // -1 once disconnected
    bool held;
};

struct ClientState {
    struct wl_display*                      display;
    struct wl_registry*                     registry;
    struct zwlr_virtual_pointer_manager_v1* pointer_manager;
    struct zwlr_virtual_pointer_v1*         virtual_pointer;
    struct Keyboard*                        keyboards;
    size_t                                  keyboard_count;
    long long                               click_interval_ns;
    long long                               hold_ns;
    uint32_t                                button;
    bool                                    button_down;
    bool                                    toggle_click;
    bool                                    key_pressed;
};

static const struct {
    uint32_t    code;
    const char* name;
} buttons[] = {
    {BTN_LEFT, "left"},
    {BTN_RIGHT, "right"},
    {BTN_MIDDLE, "middle"},
};

static void read_keyboard(struct ClientState* state, struct Keyboard* keyboard) {
    struct input_event ev;
    ssize_t            n;

    while ((n = read(keyboard->fd, &ev, sizeof(ev))) == sizeof(ev)) {
        if (ev.type != EV_KEY || ev.code != KEY_F8)
            continue;

        keyboard->held = ev.value != 0;
        if (state->toggle_click && ev.value == 1)
            state->key_pressed = !state->key_pressed;
    }

    if (n == -1 && (errno == EAGAIN || errno == EINTR))
        return;

    if (n == -1 && errno != ENODEV)
        ERR("Error receiving keyboard input: %s\n", strerror(errno));
    else
        INFO("Keyboard disconnected.\n");
    close(keyboard->fd);
    keyboard->fd = -1;
    keyboard->held = false;
}

static bool handle_keyboards(struct ClientState* state, const struct pollfd* fds) {
    bool any_connected = false;
    bool any_held = false;

    for (size_t i = 0; i < state->keyboard_count; i++) {
        struct Keyboard* keyboard = &state->keyboards[i];
        if (keyboard->fd != -1 && fds[i].revents)
            read_keyboard(state, keyboard);
        any_connected |= keyboard->fd != -1;
        any_held |= keyboard->held;
    }

    if (!state->toggle_click)
        state->key_pressed = any_held;

    if (!any_connected)
        ERR("No keyboards left.\n");
    return any_connected;
}

static bool has_trigger_key(int fd) {
    unsigned char keys[KEY_MAX / 8 + 1] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) == -1)
        return false;
    return keys[KEY_F8 / 8] & (1 << (KEY_F8 % 8));
}

static bool open_keyboards(struct ClientState* state) {
    glob_t paths;
    if (glob("/dev/input/event*", 0, NULL, &paths) != 0) {
        ERR("Failed to find any input devices.\n");
        return false;
    }

    state->keyboards = calloc(paths.gl_pathc, sizeof(*state->keyboards));
    if (!state->keyboards) {
        ERR("Out of memory.\n");
        globfree(&paths);
        return false;
    }

    int open_error = 0;
    for (size_t i = 0; i < paths.gl_pathc; i++) {
        int fd = open(paths.gl_pathv[i], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd == -1) {
            open_error = errno;
            continue;
        }
        if (!has_trigger_key(fd)) {
            close(fd);
            continue;
        }

        char name[128] = "";
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) == -1)
            snprintf(name, sizeof(name), "unknown");
        INFO("Found keyboard device: %s (%s)\n", paths.gl_pathv[i], name);
        state->keyboards[state->keyboard_count++].fd = fd;
    }
    globfree(&paths);

    if (state->keyboard_count == 0) {
        if (open_error)
            ERR("Failed to open input devices: %s\n", strerror(open_error));
        else
            ERR("Failed to find a keyboard device.\n");
        return false;
    }

    return true;
}

static void registry_global(void* data, struct wl_registry* registry, uint32_t name,
                            const char* interface, uint32_t version) {
    struct ClientState* state = data;
    (void)version;

    if (strcmp(interface, zwlr_virtual_pointer_manager_v1_interface.name) == 0) {
        state->pointer_manager =
            wl_registry_bind(registry, name, &zwlr_virtual_pointer_manager_v1_interface, 1);
    }
}

static void registry_global_remove(void* data, struct wl_registry* registry, uint32_t name) {
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static uint32_t timestamp() {
    struct timespec tp;
    clock_gettime(CLOCK_MONOTONIC, &tp);
    uint32_t ms = 1000 * tp.tv_sec + tp.tv_nsec / 1000000;
    return ms;
}

static long long now_ns() {
    struct timespec tp;
    clock_gettime(CLOCK_MONOTONIC, &tp);
    return tp.tv_sec * NSEC_PER_SEC + tp.tv_nsec;
}

static void send_button(struct ClientState* state, bool pressed) {
    zwlr_virtual_pointer_v1_button(state->virtual_pointer, timestamp(), state->button,
                                   pressed ? WL_POINTER_BUTTON_STATE_PRESSED
                                           : WL_POINTER_BUTTON_STATE_RELEASED);
    zwlr_virtual_pointer_v1_frame(state->virtual_pointer);
    wl_display_flush(state->display);
    state->button_down = pressed;
}

static bool init(struct ClientState* state) {
    state->display = wl_display_connect(NULL);
    if (!state->display) {
        ERR("Failed to connect to Wayland display.\n");
        return false;
    }

    state->registry = wl_display_get_registry(state->display);
    wl_registry_add_listener(state->registry, &registry_listener, state);
    if (wl_display_roundtrip(state->display) == -1) {
        ERR("Failed to communicate with the Wayland display: %s\n", strerror(errno));
        return false;
    }

    if (!state->pointer_manager) {
        ERR("Your compositor does not support wlr-virtual-pointer.\n");
        return false;
    }

    state->virtual_pointer =
        zwlr_virtual_pointer_manager_v1_create_virtual_pointer(state->pointer_manager, NULL);

    return open_keyboards(state);
}

static void finish(struct ClientState* state) {
    if (stdout_color)
        printf("\r");
    INFO("Exiting...\n");

    if (state->button_down) {
        send_button(state, false);
        wl_display_roundtrip(state->display);
    }

    for (size_t i = 0; i < state->keyboard_count; i++) {
        if (state->keyboards[i].fd != -1)
            close(state->keyboards[i].fd);
    }
    free(state->keyboards);
    zwlr_virtual_pointer_v1_destroy(state->virtual_pointer);
    zwlr_virtual_pointer_manager_v1_destroy(state->pointer_manager);
    wl_registry_destroy(state->registry);
    wl_display_disconnect(state->display);
}

static bool run(struct ClientState* state, const sigset_t* wait_mask) {
    long long next_click = 0;
    long long release_at = 0;

    nfds_t        fd_count = state->keyboard_count + 1;
    struct pollfd fds[fd_count];
    fds[0].fd = wl_display_get_fd(state->display);

    while (running) {
        while (wl_display_prepare_read(state->display) == -1) {
            if (wl_display_dispatch_pending(state->display) == -1)
                goto wayland_error;
        }

        bool blocked = false;
        if (wl_display_flush(state->display) == -1) {
            if (errno != EAGAIN) {
                wl_display_cancel_read(state->display);
                goto wayland_error;
            }
            blocked = true;
        }
        fds[0].events = blocked ? POLLIN | POLLOUT : POLLIN;
        for (size_t i = 0; i < state->keyboard_count; i++) {
            fds[i + 1] = (struct pollfd){.fd = state->keyboards[i].fd, .events = POLLIN};
        }

        struct timespec  timeout;
        struct timespec* timeout_ptr = NULL;
        if ((state->button_down || state->key_pressed) && !blocked) {
            long long remaining = (state->button_down ? release_at : next_click) - now_ns();
            if (remaining < 0)
                remaining = 0;
            timeout.tv_sec = remaining / NSEC_PER_SEC;
            timeout.tv_nsec = remaining % NSEC_PER_SEC;
            timeout_ptr = &timeout;
        }

        if (ppoll(fds, fd_count, timeout_ptr, wait_mask) == -1) {
            wl_display_cancel_read(state->display);
            if (errno == EINTR)
                continue;
            ERR("Error waiting for events: %s\n", strerror(errno));
            return false;
        }

        if (fds[0].revents & (POLLIN | POLLERR | POLLHUP)) {
            if (wl_display_read_events(state->display) == -1)
                goto wayland_error;
        } else
            wl_display_cancel_read(state->display);

        if (wl_display_dispatch_pending(state->display) == -1)
            goto wayland_error;

        bool was_pressed = state->key_pressed;
        if (!handle_keyboards(state, &fds[1]))
            return false;

        long long now = now_ns();
        if (state->key_pressed && !was_pressed && next_click < now)
            next_click = now;

        if (blocked)
            continue;

        if (state->button_down) {
            if (now >= release_at)
                send_button(state, false);
        } else if (state->key_pressed && now >= next_click) {
            send_button(state, true);
            if (state->hold_ns > 0)
                release_at = now + state->hold_ns;
            else
                send_button(state, false);

            next_click += state->click_interval_ns;
            if (next_click < now)
                next_click = now + state->click_interval_ns;
        }
    }

    return true;

wayland_error:
    ERR("Lost connection to the Wayland display: %s\n", strerror(errno));
    return false;
}

static const struct option long_options[] = {
    {"toggle", no_argument, NULL, 't'},       {"help", no_argument, NULL, 'h'},
    {"button", required_argument, NULL, 'b'}, {"hold", required_argument, NULL, 'H'},
    {"version", no_argument, NULL, 'v'},      {NULL, 0, NULL, 0}};

static const char usage[] =
    "Usage: wl-clicker [clicks-per-second] [options]\n"
    "\n"
    "Hold down F8 to click. The default speed is 20 cps.\n"
    "\n"
    "  -b, --button <0|1|2>    Specify which mouse button to click (0 for left, 1 for right, 2 for "
    "middle)\n"
    "  -H, --hold <ms>         Hold time in milliseconds for each click (default: 0)\n"
    "  -t, --toggle            Toggle the autoclicker on keypress\n"
    "  -h, --help              Show this menu\n"
    "  -v, --version           Print version number\n"
    "\n";

int main(int argc, char* argv[]) {
    long  clicks_per_second = 20;
    long  hold_ms = 0;
    int   button = 0;
    bool  toggle_click = false;
    bool  version = false;
    char* end;
    int   c;

    stdout_color = isatty(STDOUT_FILENO);
    stderr_color = isatty(STDERR_FILENO);

    INFO("%swl-clicker %s%s\n", COLOR(stdout_color, ANSI_BOLD), COLOR(stdout_color, ANSI_RESET),
         VERSION);

    while (1) {
        int option_index = 0;
        c = getopt_long(argc, argv, "thb:H:v", long_options, &option_index);
        if (c == -1)
            break;
        switch (c) {
        case 'h': // help
            INFO("%s", usage);
            exit(EXIT_SUCCESS);
        case 't': // toggle
            toggle_click = true;
            break;
        case 'b': // button
            if (optarg[0] < '0' || optarg[0] > '2' || optarg[1] != '\0') {
                ERR("Invalid button type.\n");
                exit(EXIT_FAILURE);
            }
            button = optarg[0] - '0';
            break;
        case 'H': // hold
            hold_ms = strtol(optarg, &end, 10);
            if (end == optarg || *end != '\0' || hold_ms < 0 || hold_ms > MAX_HOLD_MS) {
                ERR("Invalid hold time, expected a number from 0 to %d.\n", MAX_HOLD_MS);
                exit(EXIT_FAILURE);
            }
            break;
        case 'v': // version
            version = true;
            break;
        default:
            INFO("%s", usage);
            exit(EXIT_FAILURE);
        }
    }

    if (version)
        return 0;

    if (optind + 1 < argc) {
        ERR("Unexpected argument: %s\n", argv[optind + 1]);
        exit(EXIT_FAILURE);
    }

    if (optind < argc) {
        clicks_per_second = strtol(argv[optind], &end, 10);
        if (*end != '\0' || clicks_per_second < 1 || clicks_per_second > MAX_CPS) {
            ERR("Invalid cps argument, expected a number from 1 to %d.\n", MAX_CPS);
            exit(EXIT_FAILURE);
        }
    }

    struct ClientState state = {
        .click_interval_ns = NSEC_PER_SEC / clicks_per_second,
        .hold_ns = hold_ms * NSEC_PER_MSEC,
        .button = buttons[button].code,
        .toggle_click = toggle_click,
    };

    if (state.hold_ns >= state.click_interval_ns) {
        ERR("Hold time too long (%g ms at %ld cps).\n",
            (double)state.click_interval_ns / NSEC_PER_MSEC, clicks_per_second);
        exit(EXIT_FAILURE);
    }

    if (prctl(PR_SET_TIMERSLACK, 1) == -1) {
        ERR("Error with prctl: %s\n", strerror(errno));
        exit(EXIT_FAILURE);
    }

    if (!init(&state))
        return 1;

    sigset_t block_mask, wait_mask;
    sigemptyset(&block_mask);
    sigaddset(&block_mask, SIGINT);
    sigaddset(&block_mask, SIGTERM);
    sigprocmask(SIG_BLOCK, &block_mask, &wait_mask);
    sigdelset(&wait_mask, SIGINT);
    sigdelset(&wait_mask, SIGTERM);

    signal(SIGINT, int_handler);
    signal(SIGTERM, int_handler);

    INFO("Ready, running at %ld cps, using %s click\n", clicks_per_second, buttons[button].name);

    bool ok = run(&state, &wait_mask);

    finish(&state);

    return ok ? 0 : 1;
}
