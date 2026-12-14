/*
 * padshim: LD_PRELOAD shim for the Evercade RigelEngine build running under qemu-arm.
 *
 * qemu-user cannot pass evdev/joystick ioctls through, so the game never sees real
 * controllers, and its menus only react to controller input. This shim attaches an
 * SDL virtual game controller right after SDL_Init and drives it from:
 *   - the keyboard (SDL event watch), and
 *   - a host-side bridge (padbridge.py) that writes controller state into a FIFO.
 */
#define _GNU_SOURCE
#include <SDL2/SDL.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PAD_MAGIC 0x31444150u /* "PAD1" */

struct pad_packet {
    uint32_t magic;
    uint32_t buttons;  /* bit i = SDL_CONTROLLER_BUTTON i */
    int16_t axes[6];   /* SDL_CONTROLLER_AXIS order */
};

static SDL_Joystick *g_joy;
static SDL_mutex *g_lock;
static uint32_t g_kbd_buttons, g_pad_buttons, g_applied_buttons;
static int16_t g_kbd_trig[2];
static int16_t g_pad_axes[6];

static void apply_state(void)
{
    if (!g_joy)
        return;
    SDL_LockMutex(g_lock);
    uint32_t b = g_kbd_buttons | g_pad_buttons;
    for (int i = 0; i < SDL_CONTROLLER_BUTTON_MAX; i++) {
        if (((b ^ g_applied_buttons) >> i) & 1)
            SDL_JoystickSetVirtualButton(g_joy, i, (b >> i) & 1);
    }
    g_applied_buttons = b;
    for (int i = 0; i < 6; i++) {
        int16_t v = g_pad_axes[i];
        if (i >= SDL_CONTROLLER_AXIS_TRIGGERLEFT && g_kbd_trig[i - 4] > v)
            v = g_kbd_trig[i - 4];
        SDL_JoystickSetVirtualAxis(g_joy, i, v);
    }
    SDL_UnlockMutex(g_lock);
}

static int key_to_button(SDL_Keycode k)
{
    switch (k) {
    case SDLK_UP: return SDL_CONTROLLER_BUTTON_DPAD_UP;
    case SDLK_DOWN: return SDL_CONTROLLER_BUTTON_DPAD_DOWN;
    case SDLK_LEFT: return SDL_CONTROLLER_BUTTON_DPAD_LEFT;
    case SDLK_RIGHT: return SDL_CONTROLLER_BUTTON_DPAD_RIGHT;
    case SDLK_z: case SDLK_LCTRL: case SDLK_SPACE: return SDL_CONTROLLER_BUTTON_A;
    case SDLK_x: case SDLK_LALT: case SDLK_ESCAPE: return SDL_CONTROLLER_BUTTON_B;
    case SDLK_a: return SDL_CONTROLLER_BUTTON_X;
    case SDLK_s: return SDL_CONTROLLER_BUTTON_Y;
    case SDLK_q: return SDL_CONTROLLER_BUTTON_LEFTSHOULDER;
    case SDLK_w: return SDL_CONTROLLER_BUTTON_RIGHTSHOULDER;
    case SDLK_RETURN: case SDLK_KP_ENTER: return SDL_CONTROLLER_BUTTON_START;
    case SDLK_BACKSPACE: case SDLK_TAB: return SDL_CONTROLLER_BUTTON_BACK;
    default: return -1;
    }
}

static int SDLCALL key_watch(void *ud, SDL_Event *ev)
{
    (void)ud;
    if ((ev->type != SDL_KEYDOWN && ev->type != SDL_KEYUP) || ev->key.repeat)
        return 1;
    int down = ev->type == SDL_KEYDOWN;
    SDL_Keycode k = ev->key.keysym.sym;
    if (k == SDLK_e || k == SDLK_r) { /* L2 / R2 */
        g_kbd_trig[k == SDLK_r] = down ? 32767 : 0;
        apply_state();
        return 1;
    }
    int btn = key_to_button(k);
    if (btn < 0)
        return 1;
    if (down)
        g_kbd_buttons |= 1u << btn;
    else
        g_kbd_buttons &= ~(1u << btn);
    apply_state();
    return 1;
}

static void *fifo_thread(void *arg)
{
    const char *path = arg;
    for (;;) {
        int fd = open(path, O_RDONLY);
        if (fd < 0) {
            sleep(1);
            continue;
        }
        struct pad_packet p;
        for (;;) {
            ssize_t n = read(fd, &p, sizeof p);
            if (n != (ssize_t)sizeof p)
                break;
            if (p.magic != PAD_MAGIC)
                continue;
            g_pad_buttons = p.buttons;
            memcpy(g_pad_axes, p.axes, sizeof g_pad_axes);
            apply_state();
        }
        close(fd);
        g_pad_buttons = 0;
        memset(g_pad_axes, 0, sizeof g_pad_axes);
        apply_state();
    }
    return NULL;
}

static void attach_virtual_pad(void)
{
    static int done;
    if (done || !SDL_WasInit(SDL_INIT_JOYSTICK))
        return;
    done = 1;

    SDL_VirtualJoystickDesc d;
    SDL_zero(d);
    d.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    d.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
    d.naxes = SDL_CONTROLLER_AXIS_MAX;
    d.nbuttons = SDL_CONTROLLER_BUTTON_MISC1; /* the 15 classic buttons */
    d.button_mask = (1u << d.nbuttons) - 1;
    d.axis_mask = (1u << d.naxes) - 1;
    d.name = "Evercade Virtual Pad";

    int idx = SDL_JoystickAttachVirtualEx(&d);
    if (idx < 0) {
        fprintf(stderr, "[padshim] attach failed: %s\n", SDL_GetError());
        return;
    }
    g_lock = SDL_CreateMutex();
    g_joy = SDL_JoystickOpen(idx);
    fprintf(stderr, "[padshim] virtual pad attached (index %d)\n", idx);

    SDL_AddEventWatch(key_watch, NULL);

    const char *fifo = getenv("PADSHIM_FIFO");
    if (fifo && *fifo) {
        pthread_t t;
        pthread_create(&t, NULL, fifo_thread, strdup(fifo));
        pthread_detach(t);
    }
}

static int cap_fps(void)
{
    const char *s = getenv("DUKE_FPS");
    return (s && *s) ? atoi(s) : 60;
}

/* The engine runs a fixed timestep of 1/refresh_rate per frame (it expects vsync).
 * Report the frame cap as the refresh rate so game speed matches the capped frame
 * rate; with no cap, report 0 so it falls back to dynamic delta time. */
static void fix_refresh(SDL_DisplayMode *m)
{
    if (m)
        m->refresh_rate = cap_fps() > 0 ? cap_fps() : 0;
}

int SDL_GetDesktopDisplayMode(int idx, SDL_DisplayMode *m)
{
    static int (*real)(int, SDL_DisplayMode *);
    if (!real)
        real = (int (*)(int, SDL_DisplayMode *))dlsym(RTLD_NEXT, "SDL_GetDesktopDisplayMode");
    int r = real(idx, m);
    if (r == 0)
        fix_refresh(m);
    return r;
}

int SDL_GetWindowDisplayMode(SDL_Window *w, SDL_DisplayMode *m)
{
    static int (*real)(SDL_Window *, SDL_DisplayMode *);
    if (!real)
        real = (int (*)(SDL_Window *, SDL_DisplayMode *))dlsym(RTLD_NEXT, "SDL_GetWindowDisplayMode");
    int r = real(w, m);
    if (r == 0)
        fix_refresh(m);
    return r;
}

/* Frame cap: the Evercade build's own limiter doesn't engage here, so without
 * this the game would spin at hundreds of fps. DUKE_FPS=0 disables the cap. */
void SDL_GL_SwapWindow(SDL_Window *w)
{
    static void (*real)(SDL_Window *);
    static double period = -1;
    static struct timespec next;
    if (!real)
        real = (void (*)(SDL_Window *))dlsym(RTLD_NEXT, "SDL_GL_SwapWindow");
    if (period < 0) {
        int fps = cap_fps();
        period = fps > 0 ? 1.0 / fps : 0;
        clock_gettime(CLOCK_MONOTONIC, &next);
    }
    real(w);
    if (period <= 0)
        return;
    long ns = (long)(period * 1e9);
    next.tv_nsec += ns;
    while (next.tv_nsec >= 1000000000L) {
        next.tv_nsec -= 1000000000L;
        next.tv_sec++;
    }
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double behind = (now.tv_sec - next.tv_sec) + (now.tv_nsec - next.tv_nsec) / 1e9;
    if (behind > 0.1) /* fell far behind (loading etc.): resync */
        next = now;
    else if (behind < 0)
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
}

int SDL_Init(Uint32 flags)
{
    static int (*real)(Uint32);
    if (!real)
        real = (int (*)(Uint32))dlsym(RTLD_NEXT, "SDL_Init");
    int r = real(flags);
    if (r == 0)
        attach_virtual_pad();
    return r;
}

int SDL_InitSubSystem(Uint32 flags)
{
    static int (*real)(Uint32);
    if (!real)
        real = (int (*)(Uint32))dlsym(RTLD_NEXT, "SDL_InitSubSystem");
    int r = real(flags);
    if (r == 0)
        attach_virtual_pad();
    return r;
}
