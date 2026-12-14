// Host implementations of the SDL2 platform functions the game calls.
#define SDL_MAIN_HANDLED
#include "sdl_bridge.h"
#include "common.h"
#include "memory.h"
#include "platform.h"
#include <SDL.h>
#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

using cpu::Thread;

namespace bridge {
extern bool g_desktop_gl;  // gl_bridge.cpp
namespace {
// ---------- handle tables ----------
template<class T> struct Handles {
    std::mutex m;
    std::unordered_map<uint32_t, T*> by_id;
    std::unordered_map<T*, uint32_t> by_ptr;
    uint32_t next;
    explicit Handles(uint32_t base) : next(base) {}
    uint32_t add(T* p) {
        if (!p) return 0;
        std::lock_guard g(m);
        auto it = by_ptr.find(p);
        if (it != by_ptr.end()) return it->second;
        uint32_t id = next += 16;
        by_id[id] = p; by_ptr[p] = id;
        return id;
    }
    T* get(uint32_t id) { std::lock_guard g(m); auto it = by_id.find(id); return it == by_id.end() ? nullptr : it->second; }
    void remove(uint32_t id) {
        std::lock_guard g(m);
        auto it = by_id.find(id);
        if (it == by_id.end()) return;
        by_ptr.erase(it->second); by_id.erase(it);
    }
};
Handles<SDL_Window> g_windows(0x10000);
Handles<void> g_contexts(0x20000);
Handles<SDL_GameController> g_controllers(0x30000);
Handles<SDL_AudioStream> g_streams(0x40000);

std::mutex g_intern_lock;
std::unordered_map<std::string, uint32_t> g_interned;

// ---------- frame pacing ----------
int g_fps_cap = 60;
int64_t g_next_frame = 0;

// ---------- virtual controller (keyboard + all real pads merged into one) ----------
SDL_Joystick* g_vjoy = nullptr;
SDL_JoystickID g_vjoy_id = -1;
std::map<SDL_JoystickID, SDL_GameController*> g_real_pads;
uint32_t g_kbd_buttons = 0, g_pad_buttons_applied = 0;
int16_t g_kbd_trig[2] = {0, 0};
std::map<SDL_JoystickID, std::pair<uint32_t, std::array<int16_t, 6>>> g_pad_state;

int key_to_button(SDL_Keycode k) {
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

void apply_pad() {
    if (!g_vjoy) return;
    uint32_t b = g_kbd_buttons;
    std::array<int16_t, 6> axes{};
    for (auto& [id, st] : g_pad_state) {
        b |= st.first;
        for (int i = 0; i < 6; i++)
            if (std::abs(int(st.second[i])) > std::abs(int(axes[i]))) axes[i] = st.second[i];
    }
    for (int i = 0; i < SDL_CONTROLLER_BUTTON_MISC1; i++)
        if (((b ^ g_pad_buttons_applied) >> i) & 1) SDL_JoystickSetVirtualButton(g_vjoy, i, (b >> i) & 1);
    g_pad_buttons_applied = b;
    for (int i = 0; i < 6; i++) {
        int16_t v = axes[i];
        if (i >= SDL_CONTROLLER_AXIS_TRIGGERLEFT && g_kbd_trig[i - 4] > v) v = g_kbd_trig[i - 4];
        SDL_JoystickSetVirtualAxis(g_vjoy, i, v);
    }
}

int virtual_index() {
    for (int i = 0; i < SDL_NumJoysticks(); i++)
        if (SDL_JoystickGetDeviceInstanceID(i) == g_vjoy_id) return i;
    return -1;
}

void attach_virtual_pad() {
    if (g_vjoy || !SDL_WasInit(SDL_INIT_JOYSTICK)) return;
    SDL_VirtualJoystickDesc d;
    SDL_zero(d);
    d.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
    d.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
    d.naxes = SDL_CONTROLLER_AXIS_MAX;
    d.nbuttons = SDL_CONTROLLER_BUTTON_MISC1;
    d.button_mask = (1u << d.nbuttons) - 1;
    d.axis_mask = (1u << d.naxes) - 1;
    d.name = "Evercade Virtual Pad";
    int idx = SDL_JoystickAttachVirtualEx(&d);
    if (idx < 0) { logf("virtual pad: %s", SDL_GetError()); return; }
    g_vjoy = SDL_JoystickOpen(idx);
    g_vjoy_id = SDL_JoystickInstanceID(g_vjoy);
    // Pick up pads that were connected before the game started.
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        if (SDL_JoystickGetDeviceInstanceID(i) == g_vjoy_id || !SDL_IsGameController(i)) continue;
        if (auto* gc = SDL_GameControllerOpen(i)) {
            g_real_pads[SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(gc))] = gc;
            logf("controller: %s", SDL_GameControllerName(gc));
        }
    }
}

// Returns true if the event must be hidden from the game.
bool filter_event(SDL_Event& e) {
    switch (e.type) {
    case SDL_KEYDOWN: case SDL_KEYUP: {
        if (e.key.repeat) return false;
        bool down = e.type == SDL_KEYDOWN;
        SDL_Keycode k = e.key.keysym.sym;
        if (k == SDLK_RETURN && down && (e.key.keysym.mod & KMOD_ALT)) {
            // Alt+Enter toggles fullscreen.
            if (auto* w = SDL_GetKeyboardFocus()) {
                bool fs = SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN;
                SDL_SetWindowFullscreen(w, fs ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
            }
            return true;
        }
        if (k == SDLK_e || k == SDLK_r) { g_kbd_trig[k == SDLK_r] = down ? 32767 : 0; apply_pad(); return false; }
        int b = key_to_button(k);
        if (b >= 0) {
            if (down) g_kbd_buttons |= 1u << b; else g_kbd_buttons &= ~(1u << b);
            apply_pad();
        }
        return false;
    }
    case SDL_CONTROLLERDEVICEADDED: {
        int idx = e.cdevice.which;
        SDL_JoystickID jid = SDL_JoystickGetDeviceInstanceID(idx);
        if (jid == g_vjoy_id) { e.cdevice.which = 0; return false; }
        if (!g_real_pads.count(jid))
            if (auto* gc = SDL_GameControllerOpen(idx)) { g_real_pads[jid] = gc; logf("controller: %s", SDL_GameControllerName(gc)); }
        return true;
    }
    case SDL_CONTROLLERDEVICEREMOVED: {
        auto it = g_real_pads.find(e.cdevice.which);
        if (it == g_real_pads.end()) return e.cdevice.which != g_vjoy_id;
        SDL_GameControllerClose(it->second);
        g_real_pads.erase(it);
        g_pad_state.erase(e.cdevice.which);
        apply_pad();
        return true;
    }
    case SDL_CONTROLLERBUTTONDOWN: case SDL_CONTROLLERBUTTONUP: {
        if (e.cbutton.which == g_vjoy_id) return false;
        auto& st = g_pad_state[e.cbutton.which];
        if (e.cbutton.button < 32) {
            if (e.type == SDL_CONTROLLERBUTTONDOWN) st.first |= 1u << e.cbutton.button;
            else st.first &= ~(1u << e.cbutton.button);
        }
        apply_pad();
        return true;
    }
    case SDL_CONTROLLERAXISMOTION:
        if (e.caxis.which == g_vjoy_id) return false;
        if (e.caxis.axis < 6) g_pad_state[e.caxis.which].second[e.caxis.axis] = e.caxis.value;
        apply_pad();
        return true;
    case SDL_JOYDEVICEADDED:
        if (SDL_JoystickGetDeviceInstanceID(e.jdevice.which) == g_vjoy_id) { e.jdevice.which = 0; return false; }
        return true;
    case SDL_JOYDEVICEREMOVED:
        return e.jdevice.which != g_vjoy_id;
    case SDL_JOYAXISMOTION: case SDL_JOYBALLMOTION: case SDL_JOYHATMOTION: case SDL_JOYBUTTONDOWN: case SDL_JOYBUTTONUP:
    case SDL_CONTROLLERDEVICEREMAPPED: case SDL_CONTROLLERTOUCHPADDOWN: case SDL_CONTROLLERTOUCHPADMOTION:
    case SDL_CONTROLLERTOUCHPADUP: case SDL_CONTROLLERSENSORUPDATE: case SDL_JOYBATTERYUPDATED:
        return e.jaxis.which != g_vjoy_id;
    case SDL_SYSWMEVENT: case SDL_DROPFILE: case SDL_DROPTEXT: case SDL_DROPBEGIN: case SDL_DROPCOMPLETE:
    case SDL_TEXTEDITING_EXT:
        return true;
    default:
        return e.type >= SDL_USEREVENT;
    }
}

// ---------- surfaces ----------
struct GSurf { SDL_Surface* host; uint32_t pixels; bool own; };
std::mutex g_surf_lock;
std::unordered_map<uint32_t, GSurf> g_surfaces;
std::unordered_map<uint32_t, SDL_PixelFormat*> g_formats_by_guest;
std::unordered_map<uint32_t, uint32_t> g_guest_format;  // pixel format enum -> guest struct
std::vector<uint32_t> g_slab_free;

uint32_t slab_alloc() {  // 64-byte blocks for guest-visible structs
    if (g_slab_free.empty()) {
        uint32_t page = mem::host_alloc(mem::PAGE);
        for (uint32_t a = page; a < page + mem::PAGE; a += 64) g_slab_free.push_back(a);
    }
    uint32_t a = g_slab_free.back();
    g_slab_free.pop_back();
    std::memset(gp(a), 0, 64);
    return a;
}

uint32_t guest_format(Uint32 fmt) {
    auto it = g_guest_format.find(fmt);
    if (it != g_guest_format.end()) return it->second;
    SDL_PixelFormat* f = SDL_AllocFormat(fmt);
    if (!f) return 0;
    uint32_t a = slab_alloc();
    wr<uint32_t>(a + 0, f->format);
    wr<uint32_t>(a + 4, 0);
    wr<uint8_t>(a + 8, f->BitsPerPixel);
    wr<uint8_t>(a + 9, f->BytesPerPixel);
    wr<uint32_t>(a + 12, f->Rmask); wr<uint32_t>(a + 16, f->Gmask); wr<uint32_t>(a + 20, f->Bmask); wr<uint32_t>(a + 24, f->Amask);
    uint8_t loss[8] = {f->Rloss, f->Gloss, f->Bloss, f->Aloss, f->Rshift, f->Gshift, f->Bshift, f->Ashift};
    std::memcpy(gp(a + 28), loss, 8);
    wr<int32_t>(a + 36, 1);
    g_guest_format[fmt] = a;
    g_formats_by_guest[a] = f;
    return a;
}

// Wrap host pixel storage at guest address `pixels` as a guest-visible SDL_Surface.
uint32_t wrap_surface(int w, int h, int depth, int pitch, Uint32 fmt, uint32_t pixels, bool own) {
    SDL_Surface* hs = SDL_CreateRGBSurfaceWithFormatFrom(gptr(pixels), w, h, depth, pitch, fmt);
    if (!hs) { if (own) mem::host_free(pixels); return 0; }
    uint32_t a = slab_alloc();
    wr<uint32_t>(a + 0, own ? 0 : SDL_PREALLOC);
    wr<uint32_t>(a + 4, guest_format(fmt));
    wr<int32_t>(a + 8, w); wr<int32_t>(a + 12, h); wr<int32_t>(a + 16, pitch);
    wr<uint32_t>(a + 20, pixels);
    wr<int32_t>(a + 36, 0); wr<int32_t>(a + 40, 0); wr<int32_t>(a + 44, w); wr<int32_t>(a + 48, h);
    wr<int32_t>(a + 56, 1);
    g_surfaces[a] = {hs, pixels, own};
    return a;
}

uint32_t new_surface(int w, int h, int depth, Uint32 fmt) {
    SDL_Surface* probe = SDL_CreateRGBSurfaceWithFormat(0, w, h, depth, fmt);
    if (!probe) return 0;
    int pitch = probe->pitch;
    SDL_FreeSurface(probe);
    uint32_t pix = mem::host_alloc(uint32_t(std::max(1, pitch * h)));
    return wrap_surface(w, h, depth, pitch, fmt, pix, true);
}

SDL_Surface* host_surface(uint32_t g) {
    std::lock_guard l(g_surf_lock);
    auto it = g_surfaces.find(g);
    return it == g_surfaces.end() ? nullptr : it->second.host;
}

// ---------- audio ----------
struct AudioDev {
    SDL_AudioDeviceID id = 0;
    uint32_t token = 0;
    std::mutex m;
    std::condition_variable cv;
    uint32_t buf = 0;
    int cap = 0, req_len = 0;
    bool req = false, done = false, closed = false, pump_ready = false;
};
std::mutex g_audio_lock;
std::map<SDL_AudioDeviceID, std::shared_ptr<AudioDev>> g_audio;          // open devices
std::map<uint32_t, std::shared_ptr<AudioDev>> g_audio_tokens;           // callback pumps, never reused
uint32_t g_next_token = 1;

std::shared_ptr<AudioDev> audio_dev(SDL_AudioDeviceID id) {
    std::lock_guard g(g_audio_lock);
    auto it = g_audio.find(id);
    return it == g_audio.end() ? nullptr : it->second;
}
std::shared_ptr<AudioDev> audio_pump(uint32_t token) {
    std::lock_guard g(g_audio_lock);
    auto it = g_audio_tokens.find(token);
    return it == g_audio_tokens.end() ? nullptr : it->second;
}

void SDLCALL audio_cb(void* ud, Uint8* stream, int len) {
    auto* d = static_cast<AudioDev*>(ud);
    int off = 0;
    std::unique_lock l(d->m);
    while (off < len) {
        if (!d->cv.wait_for(l, std::chrono::milliseconds(500), [&] { return d->pump_ready || d->closed; }) || d->closed) break;
        int n = std::min(len - off, d->cap);
        d->req_len = n; d->req = true; d->done = false;
        d->cv.notify_all();
        if (!d->cv.wait_for(l, std::chrono::milliseconds(500), [&] { return d->done || d->closed; }) || d->closed) break;
        std::memcpy(stream + off, gp(d->buf), n);
        off += n;
    }
    if (off < len) std::memset(stream + off, 0, len - off);
}

void read_spec(uint32_t a, SDL_AudioSpec& s) {
    SDL_zero(s);
    s.freq = rd<int32_t>(a); s.format = rd<uint16_t>(a + 4); s.channels = rd<uint8_t>(a + 6);
    s.silence = rd<uint8_t>(a + 7); s.samples = rd<uint16_t>(a + 8); s.size = rd<uint32_t>(a + 12);
}
void write_spec(uint32_t a, const SDL_AudioSpec& s, uint32_t cb, uint32_t ud) {
    wr<int32_t>(a, s.freq); wr<uint16_t>(a + 4, s.format); wr<uint8_t>(a + 6, s.channels);
    wr<uint8_t>(a + 7, s.silence); wr<uint16_t>(a + 8, s.samples); wr<uint16_t>(a + 10, 0);
    wr<uint32_t>(a + 12, s.size); wr<uint32_t>(a + 16, cb); wr<uint32_t>(a + 20, ud);
}

std::mutex g_cvt_lock;
std::unordered_map<uint32_t, SDL_AudioCVT> g_cvts;

// ---------- display modes ----------
void write_mode(uint32_t a, const SDL_DisplayMode& m) {
    wr<uint32_t>(a, m.format); wr<int32_t>(a + 4, m.w); wr<int32_t>(a + 8, m.h);
    wr<int32_t>(a + 12, g_fps_cap > 0 ? g_fps_cap : m.refresh_rate); wr<uint32_t>(a + 16, 0);
}
void read_mode(uint32_t a, SDL_DisplayMode& m) {
    SDL_zero(m);
    m.format = rd<uint32_t>(a); m.w = rd<int32_t>(a + 4); m.h = rd<int32_t>(a + 8); m.refresh_rate = rd<int32_t>(a + 12);
}

// error string ring for SDL_GetError
uint32_t volatile_string(const char* s) {
    static std::mutex m;
    static uint32_t ring[8] = {};
    static int idx = 0;
    std::lock_guard g(m);
    if (!ring[0]) for (auto& r : ring) r = mem::host_alloc(1024);
    uint32_t a = ring[idx];
    idx = (idx + 1) % 8;
    std::strncpy(reinterpret_cast<char*>(gp(a)), s ? s : "", 1023);
    gp(a)[1023] = 0;
    return a;
}

bool g_windowed = false;

// GL context strategy: the game asks for OpenGL ES 2. When the driver can't create an ES
// context (and no ANGLE is installed), fall back to desktop GL 2.1 with shader translation.
struct WinParams { std::string title; int x, y, w, h; uint32_t flags; };
std::map<uint32_t, WinParams> g_win_params;
bool g_gl_forced_desktop = false;

void use_desktop_gl() {
    if (g_desktop_gl) return;
    g_desktop_gl = true;
    logf("OpenGL ES unavailable; using desktop OpenGL 2.1 with shader translation");
    SDL_GL_UnloadLibrary();
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
}

SDL_Window* create_window(const WinParams& p) {
    SDL_Window* w = SDL_CreateWindow(p.title.c_str(), p.x, p.y, p.w, p.h, p.flags);
    if (!w && (p.flags & SDL_WINDOW_OPENGL) && !g_desktop_gl) {
        logf("SDL_CreateWindow failed: %s", SDL_GetError());
        use_desktop_gl();
        w = SDL_CreateWindow(p.title.c_str(), p.x, p.y, p.w, p.h, p.flags);
    }
    if (!w) logf("SDL_CreateWindow failed: %s", SDL_GetError());
    return w;
}

// ---------- test hooks ----------
// DUKE_SHOTS="frame:file.bmp,..."  save the frame about to be presented.
// DUKE_KEYS="frame:keyname,..."     press (and release 4 frames later) a key.
uint64_t g_frame = 0;
std::vector<std::pair<uint64_t, std::string>> g_shots, g_keys;
std::vector<std::pair<uint64_t, SDL_Keycode>> g_key_releases;

std::vector<std::pair<uint64_t, std::string>> parse_schedule(const char* env) {
    std::vector<std::pair<uint64_t, std::string>> out;
    if (!env) return out;
    std::string s = env;
    size_t i = 0;
    while (i < s.size()) {
        size_t j = s.find(',', i);
        if (j == std::string::npos) j = s.size();
        std::string item = s.substr(i, j - i);
        size_t c = item.find(':');
        if (c != std::string::npos) out.emplace_back(std::stoull(item.substr(0, c)), item.substr(c + 1));
        i = j + 1;
    }
    return out;
}

void push_key(SDL_Keycode k, bool down) {
    SDL_Event e;
    SDL_zero(e);
    e.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    e.key.state = down ? SDL_PRESSED : SDL_RELEASED;
    e.key.keysym.sym = k;
    e.key.keysym.scancode = SDL_GetScancodeFromKey(k);
    if (auto* w = SDL_GetKeyboardFocus()) e.key.windowID = SDL_GetWindowID(w);
    SDL_PushEvent(&e);
}

void run_test_hooks(SDL_Window* w) {
    g_frame++;
    static int64_t t0 = 0;
    static uint64_t f0 = 0;
    int64_t now = plat::monotonic_ns();
    if (!t0) { t0 = now; f0 = g_frame; }
    if (now - t0 >= 5000000000ll) {
        if (g_verbose || std::getenv("DUKE_FPSLOG")) logf("fps: %.1f", double(g_frame - f0) * 1e9 / double(now - t0));
        t0 = now; f0 = g_frame;
    }
    for (auto& [f, name] : g_keys)
        if (f == g_frame) {
            SDL_Keycode k = SDL_GetKeyFromName(name.c_str());
            if (k == SDLK_UNKNOWN) { logf("DUKE_KEYS: unknown key %s", name.c_str()); continue; }
            push_key(k, true);
            g_key_releases.emplace_back(g_frame + 4, k);
        }
    for (auto& [f, k] : g_key_releases) if (f == g_frame) push_key(k, false);
    for (auto& [f, file] : g_shots)
        if (f == g_frame) {
            int ww, hh;
            SDL_GL_GetDrawableSize(w, &ww, &hh);
            auto rp = reinterpret_cast<void (*)(int, int, int, int, unsigned, unsigned, void*)>(SDL_GL_GetProcAddress("glReadPixels"));
            SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, ww, hh, 32, SDL_PIXELFORMAT_ABGR8888);
            rp(0, 0, ww, hh, 0x1908 /*GL_RGBA*/, 0x1401 /*GL_UNSIGNED_BYTE*/, s->pixels);
            SDL_Surface* flipped = SDL_CreateRGBSurfaceWithFormat(0, ww, hh, 32, SDL_PIXELFORMAT_ABGR8888);
            for (int y = 0; y < hh; y++)
                std::memcpy(static_cast<uint8_t*>(flipped->pixels) + y * flipped->pitch,
                            static_cast<uint8_t*>(s->pixels) + (hh - 1 - y) * s->pitch, size_t(ww) * 4);
            SDL_SaveBMP(flipped, file.c_str());
            SDL_FreeSurface(s);
            SDL_FreeSurface(flipped);
            logf("saved frame %llu to %s", (unsigned long long)g_frame, file.c_str());
        }
}
}  // namespace

uint32_t intern(const char* s) {
    if (!s) return 0;
    std::lock_guard g(g_intern_lock);
    auto it = g_interned.find(s);
    if (it != g_interned.end()) return it->second;
    uint32_t a = mem::host_strdup(s);
    g_interned[s] = a;
    return a;
}

void init() {
    if (const char* f = std::getenv("DUKE_FPS")) g_fps_cap = std::atoi(f);
    g_windowed = std::getenv("DUKE_WINDOWED") != nullptr;
    g_shots = parse_schedule(std::getenv("DUKE_SHOTS"));
    g_keys = parse_schedule(std::getenv("DUKE_KEYS"));
    if (const char* gl = std::getenv("DUKE_GL")) g_gl_forced_desktop = std::strcmp(gl, "desktop") == 0;
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");
}

void shutdown() {
    SDL_Quit();
}

// ============ runtime calls ============
#define ARG(n) t.arg(n)
#define RET(v) (t.r(0) = uint32_t(v))
#define HC_DEF(name) static void hc_##name(Thread& t)

HC_DEF(SDL_Init) {
    uint32_t flags = ARG(0);
    int r = SDL_Init(flags);
    if (g_gl_forced_desktop) use_desktop_gl();
    if (r == 0 && (flags & (SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER))) attach_virtual_pad();
    VLOG("SDL_Init(%#x) = %d", flags, r);
    RET(r);
}
HC_DEF(SDL_InitSubSystem) {
    uint32_t flags = ARG(0);
    int r = SDL_InitSubSystem(flags);
    if (r == 0 && (flags & (SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER))) attach_virtual_pad();
    RET(r);
}
HC_DEF(SDL_Quit) { (void)t; }  // the runtime shuts SDL down when the process exits
HC_DEF(SDL_WasInit) { RET(SDL_WasInit(ARG(0))); }
HC_DEF(SDL_GetVersion) {
    SDL_version v; SDL_GetVersion(&v);
    if (ARG(0)) { gp(ARG(0))[0] = v.major; gp(ARG(0))[1] = v.minor; gp(ARG(0))[2] = v.patch; }
}
HC_DEF(SDL_ClearError) { (void)t; SDL_ClearError(); }
HC_DEF(SDL_Error) { RET(SDL_Error(SDL_errorcode(ARG(0)))); }
HC_DEF(SDL_GetError) { RET(volatile_string(SDL_GetError())); }
HC_DEF(SDL_GetCurrentAudioDriver) { RET(intern(SDL_GetCurrentAudioDriver())); }
HC_DEF(SDL_GetCurrentVideoDriver) { RET(intern(SDL_GetCurrentVideoDriver())); }
HC_DEF(SDL_GetHintBoolean) { RET(SDL_GetHintBoolean(gstr(ARG(0)), SDL_bool(ARG(1)))); }
HC_DEF(SDL_GetTicks) { RET(SDL_GetTicks()); }
HC_DEF(SDL_Delay) { plat::sleep_ns(int64_t(ARG(0)) * 1000000); }
HC_DEF(SDL_GetModState) { RET(SDL_GetModState()); }
HC_DEF(SDL_GetKeyFromName) { RET(SDL_GetKeyFromName(gstr(ARG(0)))); }
HC_DEF(SDL_GetKeyName) { RET(intern(SDL_GetKeyName(SDL_Keycode(ARG(0))))); }

// The game sees exactly one controller: the virtual pad.
HC_DEF(SDL_NumJoysticks) { RET(virtual_index() >= 0 ? 1 : 0); }
HC_DEF(SDL_IsGameController) { RET(int32_t(ARG(0)) == 0 && virtual_index() >= 0); }
HC_DEF(SDL_JoystickNameForIndex) {
    int vi = virtual_index();
    RET(int32_t(ARG(0)) == 0 && vi >= 0 ? intern(SDL_JoystickNameForIndex(vi)) : 0);
}
HC_DEF(SDL_JoystickGetDeviceGUID) {  // struct returned through r0
    uint32_t out = ARG(0);
    int vi = virtual_index();
    SDL_JoystickGUID g{};
    if (int32_t(ARG(1)) == 0 && vi >= 0) g = SDL_JoystickGetDeviceGUID(vi);
    std::memcpy(gp(out), g.data, 16);
}
HC_DEF(SDL_JoystickGetGUIDString) {  // guid in r0-r3, buffer and size on the stack
    SDL_JoystickGUID g;
    for (int i = 0; i < 4; i++) { uint32_t w = t.r(i); std::memcpy(g.data + 4 * i, &w, 4); }
    uint32_t buf = ARG(4);
    int cb = int32_t(ARG(5));
    if (buf && cb > 0) SDL_JoystickGetGUIDString(g, reinterpret_cast<char*>(gp(buf)), cb);
}
HC_DEF(SDL_GameControllerOpen) {
    int vi = virtual_index();
    SDL_GameController* gc = (int32_t(ARG(0)) == 0 && vi >= 0) ? SDL_GameControllerOpen(vi) : nullptr;
    if (!gc) SDL_SetError("No controller at index %d", int32_t(ARG(0)));
    RET(g_controllers.add(gc));
}
HC_DEF(SDL_GameControllerClose) {
    if (auto* gc = g_controllers.get(ARG(0))) { SDL_GameControllerClose(gc); g_controllers.remove(ARG(0)); }
}
HC_DEF(SDL_GameControllerName) {
    auto* gc = g_controllers.get(ARG(0));
    RET(gc ? intern(SDL_GameControllerName(gc)) : 0);
}

HC_DEF(SDL_CreateWindow) {
    const char* title = gstr(ARG(0));
    int x = int32_t(ARG(1)), y = int32_t(ARG(2)), w = int32_t(ARG(3)), h = int32_t(ARG(4));
    uint32_t flags = ARG(5);
    logf("game requested window %dx%d flags %#x", w, h, flags);
    if (flags & SDL_WINDOW_FULLSCREEN) flags = (flags & ~SDL_WINDOW_FULLSCREEN) | SDL_WINDOW_FULLSCREEN_DESKTOP;
    if (g_windowed) {
        flags &= ~SDL_WINDOW_FULLSCREEN_DESKTOP;
        flags |= SDL_WINDOW_RESIZABLE;
        SDL_DisplayMode dm;
        if (SDL_GetDesktopDisplayMode(0, &dm) == 0 && (w >= dm.w || h >= dm.h || w <= 0)) { w = dm.w * 3 / 4; h = dm.h * 3 / 4; }
        x = y = SDL_WINDOWPOS_CENTERED;
    }
    WinParams p{title ? title : "Duke Nukem 1+2", x, y, w, h, flags};
    uint32_t id = g_windows.add(create_window(p));
    if (id) g_win_params[id] = p;
    RET(id);
}
HC_DEF(SDL_DestroyWindow) {
    if (auto* w = g_windows.get(ARG(0))) { SDL_DestroyWindow(w); g_windows.remove(ARG(0)); }
}
HC_DEF(SDL_GetWindowDisplayIndex) { auto* w = g_windows.get(ARG(0)); RET(w ? SDL_GetWindowDisplayIndex(w) : -1); }
HC_DEF(SDL_GetWindowDisplayMode) {
    auto* w = g_windows.get(ARG(0));
    SDL_DisplayMode m;
    int r = w ? SDL_GetWindowDisplayMode(w, &m) : -1;
    if (r == 0) write_mode(ARG(1), m);
    RET(r);
}
HC_DEF(SDL_GetDesktopDisplayMode) {
    SDL_DisplayMode m;
    int r = SDL_GetDesktopDisplayMode(int32_t(ARG(0)), &m);
    if (r == 0) write_mode(ARG(1), m);
    RET(r);
}
HC_DEF(SDL_GetWindowFlags) {
    auto* w = g_windows.get(ARG(0));
    uint32_t f = w ? SDL_GetWindowFlags(w) : 0;
    RET(f);
}
HC_DEF(SDL_GetWindowSize) {
    auto* w = g_windows.get(ARG(0));
    int ww = 0, hh = 0;
    if (w) SDL_GetWindowSize(w, &ww, &hh);
    if (ARG(1)) wr<int32_t>(ARG(1), ww);
    if (ARG(2)) wr<int32_t>(ARG(2), hh);
}
HC_DEF(SDL_SetWindowDisplayMode) {
    auto* w = g_windows.get(ARG(0));
    SDL_DisplayMode m;
    if (ARG(1)) read_mode(ARG(1), m);
    RET(w ? SDL_SetWindowDisplayMode(w, ARG(1) ? &m : nullptr) : -1);
}
HC_DEF(SDL_SetWindowFullscreen) {
    auto* w = g_windows.get(ARG(0));
    uint32_t f = ARG(1);
    if (f & SDL_WINDOW_FULLSCREEN) f = SDL_WINDOW_FULLSCREEN_DESKTOP;
    if (g_windowed) f = 0;
    RET(w ? SDL_SetWindowFullscreen(w, f) : -1);
}
HC_DEF(SDL_SetWindowPosition) { if (auto* w = g_windows.get(ARG(0))) if (!g_windowed) SDL_SetWindowPosition(w, int32_t(ARG(1)), int32_t(ARG(2))); }
HC_DEF(SDL_SetWindowSize) { if (auto* w = g_windows.get(ARG(0))) if (!g_windowed) SDL_SetWindowSize(w, int32_t(ARG(1)), int32_t(ARG(2))); }
HC_DEF(SDL_ShowCursor) { RET(SDL_ShowCursor(int32_t(ARG(0)))); }
HC_DEF(SDL_DisableScreenSaver) { (void)t; SDL_DisableScreenSaver(); }
HC_DEF(SDL_ShowSimpleMessageBox) {
    RET(SDL_ShowSimpleMessageBox(ARG(0), gstr(ARG(1)), gstr(ARG(2)), g_windows.get(ARG(3))));
}

void gl_context_created();  // gl_bridge.cpp
HC_DEF(SDL_GL_CreateContext) {
    uint32_t wid = ARG(0);
    auto* w = g_windows.get(wid);
    SDL_GLContext c = w ? SDL_GL_CreateContext(w) : nullptr;
    if (!c && w && !g_desktop_gl) {
        // Retry with desktop GL. The window must be recreated for the other GL library;
        // the game keeps the same handle.
        logf("ES context failed: %s", SDL_GetError());
        SDL_DestroyWindow(w);
        {
            std::lock_guard g(g_windows.m);
            g_windows.by_ptr.erase(w);
        }
        use_desktop_gl();
        w = create_window(g_win_params[wid]);
        if (w) {
            {
                std::lock_guard g(g_windows.m);
                g_windows.by_id[wid] = w;
                g_windows.by_ptr[w] = wid;
            }
            c = SDL_GL_CreateContext(w);
        }
    }
    if (!c) {
        logf("GL context creation failed: %s", SDL_GetError());
        plat::message_box("Duke Nukem 1+2", (std::string("Could not create an OpenGL ES 2 context.\n\n") + SDL_GetError()).c_str());
    } else {
        gl_context_created();
    }
    RET(g_contexts.add(c));
}
HC_DEF(SDL_GL_DeleteContext) {
    if (auto* c = g_contexts.get(ARG(0))) { SDL_GL_DeleteContext(c); g_contexts.remove(ARG(0)); }
}
HC_DEF(SDL_GL_GetDrawableSize) {
    auto* w = g_windows.get(ARG(0));
    int ww = 0, hh = 0;
    if (w) SDL_GL_GetDrawableSize(w, &ww, &hh);
    if (ARG(1)) wr<int32_t>(ARG(1), ww);
    if (ARG(2)) wr<int32_t>(ARG(2), hh);
}
HC_DEF(SDL_GL_LoadLibrary) { RET(SDL_GL_LoadLibrary(nullptr)); }
HC_DEF(SDL_GL_SetAttribute) {
    auto attr = SDL_GLattr(ARG(0));
    int v = int32_t(ARG(1));
    VLOG("SDL_GL_SetAttribute(%u, %d)", ARG(0), v);
    if (g_desktop_gl) {
        if (attr == SDL_GL_CONTEXT_PROFILE_MASK) v = 0;
        else if (attr == SDL_GL_CONTEXT_MAJOR_VERSION) v = 2;
        else if (attr == SDL_GL_CONTEXT_MINOR_VERSION) v = 1;
    }
    RET(SDL_GL_SetAttribute(attr, v));
}
HC_DEF(SDL_GL_SetSwapInterval) { RET(SDL_GL_SetSwapInterval(int32_t(ARG(0)))); }
HC_DEF(SDL_GL_SwapWindow) {
    auto* w = g_windows.get(ARG(0));
    if (!w) return;
    if (g_fps_cap > 0) {
        // The engine advances one 1/refresh step per frame, so frames must come at the rate we report.
        const int64_t period = 1000000000ll / g_fps_cap;
        int64_t now = plat::monotonic_ns();
        if (g_next_frame == 0 || now - g_next_frame > period * 4) g_next_frame = now;
        if (now < g_next_frame) {
            int64_t wait = g_next_frame - now;
            if (wait > 2000000) plat::sleep_ns(wait - 1500000);
            while (plat::monotonic_ns() < g_next_frame) {}
        }
        g_next_frame += period;
    }
    run_test_hooks(w);
    SDL_GL_SwapWindow(w);
}

static int poll_one(SDL_Event* e, bool wait) {
    for (;;) {
        int r = wait ? SDL_WaitEvent(e) : SDL_PollEvent(e);
        if (!r) return 0;
        if (!filter_event(*e)) return 1;
    }
}
HC_DEF(SDL_PollEvent) {
    SDL_Event e;
    if (!ARG(0)) { RET(SDL_PollEvent(nullptr)); return; }
    int r = poll_one(&e, false);
    if (r) std::memcpy(gp(ARG(0)), &e, 56);
    RET(r);
}
HC_DEF(SDL_WaitEvent) {
    SDL_Event e;
    int r = poll_one(&e, true);
    if (r && ARG(0)) std::memcpy(gp(ARG(0)), &e, 56);
    RET(r);
}

HC_DEF(SDL_CreateRGBSurfaceWithFormat) {
    std::lock_guard l(g_surf_lock);
    RET(new_surface(int32_t(ARG(1)), int32_t(ARG(2)), int32_t(ARG(3)), ARG(4)));
}
HC_DEF(SDL_CreateRGBSurfaceWithFormatFrom) {
    std::lock_guard l(g_surf_lock);
    RET(wrap_surface(int32_t(ARG(1)), int32_t(ARG(2)), int32_t(ARG(3)), int32_t(ARG(4)), ARG(5), ARG(0), false));
}
HC_DEF(SDL_FreeSurface) {
    std::lock_guard l(g_surf_lock);
    auto it = g_surfaces.find(ARG(0));
    if (it == g_surfaces.end()) return;
    int32_t rc = rd<int32_t>(ARG(0) + 56);
    if (rc > 1) { wr<int32_t>(ARG(0) + 56, rc - 1); return; }
    SDL_FreeSurface(it->second.host);
    if (it->second.own) mem::host_free(it->second.pixels);
    g_slab_free.push_back(ARG(0));
    g_surfaces.erase(it);
}
HC_DEF(SDL_FillRect) {
    SDL_Surface* s = host_surface(ARG(0));
    RET(s ? SDL_FillRect(s, static_cast<SDL_Rect*>(gptr(ARG(1))), ARG(2)) : SDL_SetError("invalid surface"));
}
HC_DEF(SDL_FillRects) {
    SDL_Surface* s = host_surface(ARG(0));
    RET(s ? SDL_FillRects(s, static_cast<SDL_Rect*>(gptr(ARG(1))), int32_t(ARG(2)), ARG(3)) : SDL_SetError("invalid surface"));
}
HC_DEF(SDL_MapRGBA) {
    SDL_PixelFormat* f;
    {
        std::lock_guard l(g_surf_lock);
        auto it = g_formats_by_guest.find(ARG(0));
        f = it == g_formats_by_guest.end() ? nullptr : it->second;
    }
    if (!f && ARG(0)) {  // a format struct we didn't create: build one from its enum
        std::lock_guard l(g_surf_lock);
        f = g_formats_by_guest[guest_format(rd<uint32_t>(ARG(0)))];
    }
    RET(f ? SDL_MapRGBA(f, uint8_t(ARG(1)), uint8_t(ARG(2)), uint8_t(ARG(3)), uint8_t(ARG(4))) : 0);
}
HC_DEF(SDL_SetColorKey) {
    SDL_Surface* s = host_surface(ARG(0));
    RET(s ? SDL_SetColorKey(s, int32_t(ARG(1)), ARG(2)) : SDL_SetError("invalid surface"));
}
HC_DEF(SDL_SetSurfaceBlendMode) {
    SDL_Surface* s = host_surface(ARG(0));
    RET(s ? SDL_SetSurfaceBlendMode(s, SDL_BlendMode(ARG(1))) : SDL_SetError("invalid surface"));
}
HC_DEF(SDL_ConvertSurfaceFormat) {
    SDL_Surface* s = host_surface(ARG(0));
    if (!s) { RET(0); return; }
    SDL_Surface* tmp = SDL_ConvertSurfaceFormat(s, ARG(1), 0);
    if (!tmp) { RET(0); return; }
    std::lock_guard l(g_surf_lock);
    uint32_t g = new_surface(tmp->w, tmp->h, tmp->format->BitsPerPixel, tmp->format->format);
    if (g) {
        SDL_Surface* d = g_surfaces[g].host;
        for (int y = 0; y < tmp->h; y++)
            std::memcpy(static_cast<uint8_t*>(d->pixels) + y * d->pitch, static_cast<uint8_t*>(tmp->pixels) + y * tmp->pitch,
                        size_t(std::min(d->pitch, tmp->pitch)));
        SDL_BlendMode bm;
        if (SDL_GetSurfaceBlendMode(tmp, &bm) == 0) SDL_SetSurfaceBlendMode(d, bm);
        Uint32 key;
        if (SDL_GetColorKey(tmp, &key) == 0) SDL_SetColorKey(d, SDL_TRUE, key);
    }
    SDL_FreeSurface(tmp);
    RET(g);
}

HC_DEF(SDL_CloseAudioDevice) {
    auto d = audio_dev(ARG(0));
    if (d) { std::lock_guard l(d->m); d->closed = true; d->cv.notify_all(); }
    SDL_CloseAudioDevice(ARG(0));
    std::lock_guard g(g_audio_lock);
    g_audio.erase(ARG(0));
    if (d) g_audio_tokens.erase(d->token);
}
HC_DEF(SDL_PauseAudioDevice) { SDL_PauseAudioDevice(ARG(0), int32_t(ARG(1))); }
HC_DEF(SDL_LockAudioDevice) { SDL_LockAudioDevice(ARG(0)); }
HC_DEF(SDL_UnlockAudioDevice) { SDL_UnlockAudioDevice(ARG(0)); }
HC_DEF(SDL_QueueAudio) { RET(SDL_QueueAudio(ARG(0), gptr(ARG(1)), ARG(2))); }
HC_DEF(SDL_GetQueuedAudioSize) {
    Uint32 n = SDL_GetQueuedAudioSize(ARG(0));
    if (g_verbose >= 3) logf("  queued=%u t=%.1fms", n, plat::monotonic_ns() / 1e6);
    RET(n);
}
HC_DEF(SDL_NewAudioStream) {
    SDL_AudioStream* s = SDL_NewAudioStream(SDL_AudioFormat(ARG(0)), uint8_t(ARG(1)), int32_t(ARG(2)),
                                            SDL_AudioFormat(ARG(3)), uint8_t(ARG(4)), int32_t(ARG(5)));
    RET(g_streams.add(s));
}
HC_DEF(SDL_AudioStreamPut) { auto* s = g_streams.get(ARG(0)); RET(s ? SDL_AudioStreamPut(s, gptr(ARG(1)), int32_t(ARG(2))) : -1); }
HC_DEF(SDL_AudioStreamGet) { auto* s = g_streams.get(ARG(0)); RET(s ? SDL_AudioStreamGet(s, gptr(ARG(1)), int32_t(ARG(2))) : -1); }
HC_DEF(SDL_AudioStreamFlush) { auto* s = g_streams.get(ARG(0)); RET(s ? SDL_AudioStreamFlush(s) : -1); }
HC_DEF(SDL_AudioStreamClear) { if (auto* s = g_streams.get(ARG(0))) SDL_AudioStreamClear(s); }
HC_DEF(SDL_FreeAudioStream) { if (auto* s = g_streams.get(ARG(0))) { SDL_FreeAudioStream(s); g_streams.remove(ARG(0)); } }

// SDL_AudioCVT is packed; guest layout: needed@0 src_format@4 dst_format@6 rate_incr@8 buf@16 len@20
// len_cvt@24 len_mult@28 len_ratio@32 filters@40 filter_index@80.
HC_DEF(SDL_BuildAudioCVT) {
    uint32_t g = ARG(0);
    SDL_AudioCVT cvt;
    int r = SDL_BuildAudioCVT(&cvt, SDL_AudioFormat(ARG(1)), uint8_t(ARG(2)), int32_t(ARG(3)),
                              SDL_AudioFormat(ARG(4)), uint8_t(ARG(5)), int32_t(ARG(6)));
    if (r >= 0 && g) {
        wr<int32_t>(g, cvt.needed); wr<uint16_t>(g + 4, cvt.src_format); wr<uint16_t>(g + 6, cvt.dst_format);
        wr<double>(g + 8, cvt.rate_incr); wr<uint32_t>(g + 16, 0); wr<int32_t>(g + 20, 0); wr<int32_t>(g + 24, 0);
        wr<int32_t>(g + 28, cvt.len_mult); wr<double>(g + 32, cvt.len_ratio);
        std::memset(gp(g + 40), 0, 44);
        std::lock_guard l(g_cvt_lock);
        g_cvts[g] = cvt;
    }
    RET(r);
}
HC_DEF(SDL_ConvertAudio) {
    uint32_t g = ARG(0);
    SDL_AudioCVT cvt;
    {
        std::lock_guard l(g_cvt_lock);
        auto it = g_cvts.find(g);
        if (it == g_cvts.end()) { RET(SDL_SetError("SDL_ConvertAudio: CVT was not built")); return; }
        cvt = it->second;
    }
    cvt.buf = static_cast<Uint8*>(gptr(rd<uint32_t>(g + 16)));
    cvt.len = rd<int32_t>(g + 20);
    int r = SDL_ConvertAudio(&cvt);
    wr<int32_t>(g + 24, cvt.len_cvt);
    RET(r);
}
HC_DEF(SDL_MixAudioFormat) {
    SDL_MixAudioFormat(static_cast<Uint8*>(gptr(ARG(0))), static_cast<const Uint8*>(gptr(ARG(1))), SDL_AudioFormat(ARG(2)), ARG(3), int32_t(ARG(4)));
}

// ---- helpers used by the stub ----
HC_DEF(host_set_error) { SDL_SetError("%s", gstr(ARG(0))); }
HC_DEF(host_log) { logf("%s", gstr(ARG(0))); }
HC_DEF(host_open_audio) {
    const char* dev = gstr(ARG(0));
    int iscap = int32_t(ARG(1));
    uint32_t want = ARG(2), have = ARG(3);
    int allowed = int32_t(ARG(4));
    SDL_AudioSpec w, h;
    read_spec(want, w);
    uint32_t gcb = rd<uint32_t>(want + 16), gud = rd<uint32_t>(want + 20);
    auto d = std::make_shared<AudioDev>();
    if (gcb) { w.callback = audio_cb; w.userdata = d.get(); }
    SDL_AudioDeviceID id = SDL_OpenAudioDevice(dev, iscap, &w, &h, allowed);
    if (!id && !iscap) {
        // The game crashes later if it runs without a mixer, so play silently instead.
        logf("no audio device (%s); continuing without sound", SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        if (SDL_AudioInit("dummy") == 0) id = SDL_OpenAudioDevice(nullptr, 0, &w, &h, allowed);
    }
    logf("audio: %d Hz, %d ch, format %#x, %d samples -> device %u", h.freq, h.channels, h.format, h.samples, id);
    t.r(1) = 0;
    if (id) {
        d->id = id;
        if (have) write_spec(have, h, gcb, gud);
        std::lock_guard g(g_audio_lock);
        g_audio[id] = d;
        if (gcb) { d->token = g_next_token++; g_audio_tokens[d->token] = d; t.r(1) = d->token; }
    }
    RET(id);
}
HC_DEF(host_audio_wait) {
    auto d = audio_pump(ARG(0));
    if (!d) { RET(-1); return; }
    std::unique_lock l(d->m);
    d->buf = ARG(1);
    d->cap = int32_t(ARG(2));
    d->pump_ready = true;
    d->cv.notify_all();
    d->cv.wait(l, [&] { return d->req || d->closed; });
    if (d->closed) { RET(-1); return; }
    d->req = false;
    RET(d->req_len);
}
HC_DEF(host_audio_done) {
    auto d = audio_pump(ARG(0));
    if (!d) return;
    std::lock_guard l(d->m);
    d->done = true;
    d->cv.notify_all();
}
HC_DEF(host_load_wav) {
    SDL_AudioSpec spec;
    Uint8* buf = nullptr;
    Uint32 len = 0;
    SDL_RWops* rw = SDL_RWFromConstMem(gptr(ARG(0)), int32_t(ARG(1)));
    if (!SDL_LoadWAV_RW(rw, 1, &spec, &buf, &len)) { RET(0); return; }
    uint32_t g = mem::host_alloc(len ? len : 1);
    std::memcpy(gp(g), buf, len);
    SDL_FreeWAV(buf);
    write_spec(ARG(2), spec, 0, 0);
    wr<uint32_t>(ARG(3), g);
    wr<uint32_t>(ARG(4), len);
    RET(ARG(2));
}
HC_DEF(host_add_mappings) {
    SDL_RWops* rw = SDL_RWFromConstMem(gptr(ARG(0)), int32_t(ARG(1)));
    RET(SDL_GameControllerAddMappingsFromRW(rw, 1));
}
HC_DEF(host_free) { mem::host_free(ARG(0)); }

namespace {
using Fn = void (*)(Thread&);
const Fn g_sdl_table[] = {
#define HC(name) hc_##name,
#include "host_thunk_ids.inc"
#undef HC
};
}

const char* const g_sdl_names[] = {
#define HC(name) #name,
#include "host_thunk_ids.inc"
#undef HC
};

bool call_sdl(Thread& t, uint32_t n) {
    if (n >= std::size(g_sdl_table)) return false;
    if (g_verbose >= 2) logf("[%d] %s(%x, %x, %x, %x)", t.tid, g_sdl_names[n], t.r(0), t.r(1), t.r(2), t.r(3));
    g_sdl_table[n](t);
    return true;
}
}  // namespace bridge
