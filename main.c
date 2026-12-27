#include "wlr-virtual-pointer.h"
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#define ANSI_RED "\x1b[31m"
#define ANSI_BLUE "\x1b[34m"
#define ANSI_BOLD "\x1b[1m"
#define ANSI_RESET "\x1b[0m"

#define MAX_CPS 1000000
#define NSEC_PER_SEC 1000000000LL

#define INFO(...)                                                                                  \
    do {                                                                                           \
        fprintf(stderr, "[" ANSI_BLUE "i" ANSI_RESET "] ");                                        \
        fprintf(stderr, __VA_ARGS__);                                                              \
    } while (0)

#define ERR(...)                                                                                   \
    do {                                                                                           \
        fprintf(stderr, "[" ANSI_RED "e" ANSI_RESET "] ");                                         \
        fprintf(stderr, __VA_ARGS__);                                                              \
    } while (0)

static volatile sig_atomic_t running = 1;

void int_handler(int sig) {
    running = 0;
    (void)sig;
}

struct ClientState {
    struct wl_display*                      display;
    struct wl_registry*                     registry;
    struct zwlr_virtual_pointer_manager_v1* pointer_manager;
    struct zwlr_virtual_pointer_v1*         virtual_pointer;
    int                                     click_interval_ns;
    bool                                    key_pressed;
    int                                     kbd_fd;
};

static bool handle_keyboard(struct ClientState* state, bool toggle_click) {
    struct input_event ev;
    ssize_t            n;

    while ((n = read(state->kbd_fd, &ev, sizeof(ev))) == sizeof(ev)) {
        if (ev.type != EV_KEY || ev.code != KEY_F8)
            continue;

        if (!toggle_click)
            state->key_pressed = ev.value != 0;
        else if (ev.value == 1)
            state->key_pressed = !state->key_pressed;
    }

    if (n == -1 && errno != EAGAIN && errno != EINTR) {
        ERR("Error receiving keyboard input: %s\n", strerror(errno));
        return false;
    }

    return true;
}

static char* get_keyboard_device() {
    FILE* f = fopen("/proc/bus/input/devices", "r");
    if (!f) {
        ERR("Failed to open /proc/bus/input/devices: %s\n", strerror(errno));
        return NULL;
    }

    static char result[32];
    char        line[256];
    char        current_event[32] = "";

    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n")] = 0;
        if (strncmp(line, "H: Handlers=", 12) == 0) {
            char* event_name = strstr(line, "event");
            if (event_name) {
                event_name[strcspn(event_name, " \t\r\n")] = '\0';
                snprintf(current_event, sizeof(current_event), "%s", event_name);
            }
        } else if (strncmp(line, "B: EV=", 6) == 0) {
            int ev;
            sscanf(line, "B: EV=%x", &ev);

            if ((ev & 0x120013) == 0x120013 && current_event[0] != '\0') {
                snprintf(result, sizeof(result), "/dev/input/%s", current_event);
                fclose(f);
                return result;
            }
        }
    }

    fclose(f);
    return NULL;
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

static void send_click(struct ClientState* state, int button) {
    switch (button) {
    case 0:
        button = BTN_LEFT;
        break;
    case 1:
        button = BTN_RIGHT;
        break;
    case 2:
        button = BTN_MIDDLE;
        break;
    default:
        button = BTN_LEFT;
        break;
    }
    zwlr_virtual_pointer_v1_button(state->virtual_pointer, timestamp(), button,
                                   WL_POINTER_BUTTON_STATE_PRESSED);
    zwlr_virtual_pointer_v1_frame(state->virtual_pointer);
    wl_display_flush(state->display);

    zwlr_virtual_pointer_v1_button(state->virtual_pointer, timestamp(), button,
                                   WL_POINTER_BUTTON_STATE_RELEASED);
    zwlr_virtual_pointer_v1_frame(state->virtual_pointer);
    wl_display_flush(state->display);
}

static bool init(struct ClientState* state, unsigned int cps) {
    cps = cps <= 0 ? 1 : cps;
    state->click_interval_ns = (1e9 / cps);

    state->display = wl_display_connect(NULL);
    if (!state->display) {
        ERR("Failed to connect to Wayland display.\n");
        return false;
    }

    state->registry = wl_display_get_registry(state->display);
    wl_registry_add_listener(state->registry, &registry_listener, state);
    wl_display_roundtrip(state->display);

    if (!state->pointer_manager) {
        ERR("Your compositor does not support wlr-virtual-pointer.\n");
        return false;
    }

    state->virtual_pointer =
        zwlr_virtual_pointer_manager_v1_create_virtual_pointer(state->pointer_manager, NULL);

    char* kbd_device = get_keyboard_device();
    if (!kbd_device) {
        ERR("Failed to find a keyboard device.\n");
        return false;
    }

    INFO("Found keyboard device: %s\n", kbd_device);

    int kbd_fd = open(kbd_device, O_RDONLY);
    if (kbd_fd == -1) {
        ERR("Failed to open keyboard device %s: %s\n", kbd_device, strerror(errno));
        return false;
    }

    int flags = fcntl(kbd_fd, F_GETFL, 0);
    fcntl(kbd_fd, F_SETFL, flags | O_NONBLOCK);

    state->kbd_fd = kbd_fd;

    return true;
}

static void finish(struct ClientState* state) {
    write(STDERR_FILENO, "\r", 1);
    INFO("Exiting...\n");

    close(state->kbd_fd);
    zwlr_virtual_pointer_v1_destroy(state->virtual_pointer);
    zwlr_virtual_pointer_manager_v1_destroy(state->pointer_manager);
    wl_registry_destroy(state->registry);
    wl_display_disconnect(state->display);
}

static bool run(struct ClientState* state, unsigned int button, bool toggle_click,
                const sigset_t* wait_mask) {
    long long     next_click = 0;
    struct pollfd fds[2] = {
        {.fd = state->kbd_fd, .events = POLLIN},
        {.fd = wl_display_get_fd(state->display)},
    };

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
        fds[1].events = blocked ? POLLIN | POLLOUT : POLLIN;

        struct timespec  timeout;
        struct timespec* timeout_ptr = NULL;
        if (state->key_pressed && !blocked) {
            long long remaining = next_click - now_ns();
            if (remaining < 0)
                remaining = 0;
            timeout.tv_sec = remaining / NSEC_PER_SEC;
            timeout.tv_nsec = remaining % NSEC_PER_SEC;
            timeout_ptr = &timeout;
        }

        if (ppoll(fds, 2, timeout_ptr, wait_mask) == -1) {
            wl_display_cancel_read(state->display);
            if (errno == EINTR)
                continue;
            ERR("Error waiting for events: %s\n", strerror(errno));
            return false;
        }

        if (fds[1].revents & (POLLIN | POLLERR | POLLHUP)) {
            if (wl_display_read_events(state->display) == -1)
                goto wayland_error;
        } else
            wl_display_cancel_read(state->display);

        if (wl_display_dispatch_pending(state->display) == -1)
            goto wayland_error;

        bool was_pressed = state->key_pressed;
        if (fds[0].revents && !handle_keyboard(state, toggle_click))
            return false;

        if (!state->key_pressed || blocked)
            continue;

        long long now = now_ns();
        if (!was_pressed && next_click < now)
            next_click = now;

        if (now >= next_click) {
            send_click(state, button);
            next_click += state->click_interval_ns;
            if (next_click < now)
                next_click = now;
        }
    }

    return true;

wayland_error:
    ERR("Lost connection to the Wayland display: %s\n", strerror(errno));
    return false;
}

static const struct option long_options[] = {{"toggle", no_argument, NULL, 't'},
                                             {"help", no_argument, NULL, 'h'},
                                             {"button", required_argument, NULL, 'b'},
                                             {"version", no_argument, NULL, 'v'},
                                             {NULL, 0, NULL, 0}};

static const char usage[] =
    "Usage: wl-clicker [clicks-per-second] [options]\n"
    "\n"
    "  -b  --button <0|1|2>    Specify which mouse button to click (0 for left, 1 for right, 2 for "
    "middle)\n"
    "  -t, --toggle            Toggle the autoclicker on keypress\n"
    "  -h, --help              Show this menu\n"
    "  -v, --version           Print version number\n"
    "\n";

int main(int argc, char* argv[]) {
    unsigned int  clicks_per_second = 20;
    unsigned int  button = 0;  // left click
    bool          toggle_click = false;
    bool          version = false;
    int           c;

    INFO(ANSI_BOLD "wl-clicker " ANSI_RESET "%s\n", VERSION);

    while (1) {
        int option_index = 0;
        c = getopt_long(argc, argv, "thb:v", long_options, &option_index);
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
            if (optarg[1] != '\0' || (optarg[0] != '0' && optarg[0] != '1' && optarg[0] != '2')) {
                ERR("Invalid button type.\n");
                exit(EXIT_FAILURE);
            }
            button = (unsigned int)strtol(optarg, NULL, 0);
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

    if (optind < argc) {
        char* end;
        long  cps = strtol(argv[optind], &end, 10);
        if (*end != '\0' || cps < 1 || cps > MAX_CPS) {
            ERR("Invalid cps argument, expected a number from 1 to %d.\n", MAX_CPS);
            exit(EXIT_FAILURE);
        }
        clicks_per_second = (unsigned int)cps;
    }

    if (prctl(PR_SET_TIMERSLACK, 1) == -1) {
        ERR("Error with prctl: %s\n", strerror(errno));
        exit(EXIT_FAILURE);
    }

    struct ClientState state = {0};

    if (!init(&state, clicks_per_second))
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

    char* click_type = "";
    switch (button) {
        case 0:
            click_type = "left";
            break;
        case 1:
            click_type = "right";
            break;
        case 2:
            click_type = "middle";
            break;
    }

    INFO("Ready, running at %i cps, using %s click\n", clicks_per_second, click_type);

    bool ok = run(&state, button, toggle_click, &wait_mask);

    finish(&state);

    return ok ? 0 : 1;
}
