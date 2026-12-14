/*
 * ARM-side libSDL2-2.0.so.0 for the duke12 runtime.
 *
 * Platform functions (video, GL, input, audio devices, timers) are svc stubs that
 * the host implements with the native SDL2 (see guest_thunks.S, generated).
 * Everything that is plain library code runs here, inside the guest, so that
 * memory it returns belongs to the guest's own allocator.
 */
#define _GNU_SOURCE
#define SDL_DISABLE_ANALYZE_MACROS 1
#include <SDL2/SDL.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define RUNTIME_LO 0xC0000000u
#define RUNTIME_HI 0xE0000000u

/* host helpers (svc stubs) */
extern void host_set_error(const char *msg);
extern void host_log(const char *msg);
/* returns the device id in the low word and a unique pump token in the high word */
extern uint64_t host_open_audio(const char *dev, int iscapture, const SDL_AudioSpec *want, SDL_AudioSpec *have, int allowed);
extern int host_audio_wait(uint32_t token, void *buf, int cap);
extern void host_audio_done(uint32_t token);
extern SDL_AudioSpec *host_load_wav(const void *buf, int len, SDL_AudioSpec *spec, Uint8 **out, Uint32 *outlen);
extern int host_add_mappings(const char *buf, int len);
extern void host_free(void *p);

static int is_runtime_mem(const void *p)
{
    uintptr_t a = (uintptr_t)p;
    return a >= RUNTIME_LO && a < RUNTIME_HI;
}

/* ---- stdlib ---- */
void *SDL_malloc(size_t n) { return malloc(n ? n : 1); }
void *SDL_calloc(size_t a, size_t b) { return calloc(a ? a : 1, b ? b : 1); }
void *SDL_realloc(void *p, size_t n)
{
    if (is_runtime_mem(p)) {
        SDL_SetError("SDL_realloc on runtime memory");
        return NULL;
    }
    return realloc(p, n ? n : 1);
}
void SDL_free(void *p)
{
    if (!p)
        return;
    if (is_runtime_mem(p))
        host_free(p);
    else
        free(p);
}
int SDL_memcmp(const void *a, const void *b, size_t n) { return memcmp(a, b, n); }
void *SDL_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *SDL_memmove(void *d, const void *s, size_t n) { return memmove(d, s, n); }
void *SDL_memset(void *d, int c, size_t n) { return memset(d, c, n); }
size_t SDL_strlen(const char *s) { return strlen(s); }
int SDL_strcmp(const char *a, const char *b) { return strcmp(a, b); }
int SDL_strcasecmp(const char *a, const char *b) { return strcasecmp(a, b); }
char *SDL_strchr(const char *s, int c) { return strchr(s, c); }
char *SDL_strrchr(const char *s, int c) { return strrchr(s, c); }
char *SDL_strdup(const char *s) { return strdup(s); }
char *SDL_strtokr(char *s, const char *d, char **save) { return strtok_r(s, d, save); }
Sint64 SDL_strtoll(const char *s, char **e, int b) { return strtoll(s, e, b); }
double SDL_atof(const char *s) { return atof(s); }
int SDL_atoi(const char *s) { return atoi(s); }
char *SDL_getenv(const char *n) { return getenv(n); }
size_t SDL_strlcpy(char *dst, const char *src, size_t maxlen)
{
    size_t n = strlen(src);
    if (maxlen) {
        size_t c = n < maxlen - 1 ? n : maxlen - 1;
        memcpy(dst, src, c);
        dst[c] = 0;
    }
    return n;
}
int SDL_snprintf(char *buf, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}
int SDL_AtomicGet(SDL_atomic_t *a) { return __atomic_load_n(&a->value, __ATOMIC_SEQ_CST); }
int SDL_AtomicSet(SDL_atomic_t *a, int v) { return __atomic_exchange_n(&a->value, v, __ATOMIC_SEQ_CST); }

/* ---- errors / logging ---- */
int SDL_SetError(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    host_set_error(buf);
    return -1;
}
void SDL_Log(const char *fmt, ...)
{
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    host_log(buf);
}

/* ---- RWops ---- */
SDL_RWops *SDL_AllocRW(void)
{
    SDL_RWops *rw = calloc(1, sizeof *rw);
    if (!rw)
        SDL_SetError("Out of memory");
    else
        rw->type = SDL_RWOPS_UNKNOWN;
    return rw;
}
void SDL_FreeRW(SDL_RWops *rw) { free(rw); }

static Sint64 SDLCALL std_size(SDL_RWops *c)
{
    FILE *f = c->hidden.stdio.fp;
    off_t cur = ftello(f);
    if (fseeko(f, 0, SEEK_END) != 0)
        return -1;
    off_t end = ftello(f);
    fseeko(f, cur, SEEK_SET);
    return end;
}
static Sint64 SDLCALL std_seek(SDL_RWops *c, Sint64 off, int whence)
{
    FILE *f = c->hidden.stdio.fp;
    if (fseeko(f, (off_t)off, whence) != 0)
        return SDL_SetError("fseek failed");
    return ftello(f);
}
static size_t SDLCALL std_read(SDL_RWops *c, void *p, size_t size, size_t n)
{
    size_t r = fread(p, size, n, c->hidden.stdio.fp);
    if (r == 0 && ferror(c->hidden.stdio.fp))
        SDL_SetError("Error reading from datastream");
    return r;
}
static size_t SDLCALL std_write(SDL_RWops *c, const void *p, size_t size, size_t n)
{
    size_t r = fwrite(p, size, n, c->hidden.stdio.fp);
    if (r == 0 && ferror(c->hidden.stdio.fp))
        SDL_SetError("Error writing to datastream");
    return r;
}
static int SDLCALL std_close(SDL_RWops *c)
{
    int st = 0;
    if (c->hidden.stdio.autoclose && fclose(c->hidden.stdio.fp) != 0)
        st = SDL_SetError("Error writing to datastream");
    SDL_FreeRW(c);
    return st;
}

SDL_RWops *SDL_RWFromFile(const char *file, const char *mode)
{
    if (!file || !*file || !mode || !*mode) {
        SDL_SetError("SDL_RWFromFile(): No file or no mode specified");
        return NULL;
    }
    FILE *f = fopen(file, mode);
    if (!f) {
        SDL_SetError("Couldn't open %s", file);
        return NULL;
    }
    SDL_RWops *rw = SDL_AllocRW();
    if (!rw) {
        fclose(f);
        return NULL;
    }
    rw->size = std_size;
    rw->seek = std_seek;
    rw->read = std_read;
    rw->write = std_write;
    rw->close = std_close;
    rw->hidden.stdio.fp = f;
    rw->hidden.stdio.autoclose = SDL_TRUE;
    rw->type = SDL_RWOPS_STDFILE;
    return rw;
}

static Sint64 SDLCALL mem_size(SDL_RWops *c) { return c->hidden.mem.stop - c->hidden.mem.base; }
static Sint64 SDLCALL mem_seek(SDL_RWops *c, Sint64 off, int whence)
{
    Uint8 *p;
    switch (whence) {
    case RW_SEEK_SET: p = c->hidden.mem.base + off; break;
    case RW_SEEK_CUR: p = c->hidden.mem.here + off; break;
    case RW_SEEK_END: p = c->hidden.mem.stop + off; break;
    default: return SDL_SetError("Unknown value for 'whence'");
    }
    if (p < c->hidden.mem.base) p = c->hidden.mem.base;
    if (p > c->hidden.mem.stop) p = c->hidden.mem.stop;
    c->hidden.mem.here = p;
    return p - c->hidden.mem.base;
}
static size_t SDLCALL mem_read(SDL_RWops *c, void *ptr, size_t size, size_t n)
{
    size_t total = size * n, avail = c->hidden.mem.stop - c->hidden.mem.here;
    if (!size || !n || total / n != size)
        return 0;
    if (total > avail)
        total = avail;
    memcpy(ptr, c->hidden.mem.here, total);
    c->hidden.mem.here += total;
    return total / size;
}
static size_t SDLCALL mem_write(SDL_RWops *c, const void *ptr, size_t size, size_t n)
{
    size_t avail = c->hidden.mem.stop - c->hidden.mem.here;
    if (avail < size * n)
        n = avail / size;
    memcpy(c->hidden.mem.here, ptr, n * size);
    c->hidden.mem.here += n * size;
    return n;
}
static int SDLCALL mem_close(SDL_RWops *c)
{
    SDL_FreeRW(c);
    return 0;
}

SDL_RWops *SDL_RWFromMem(void *mem, int size)
{
    if (!mem || size <= 0) {
        SDL_SetError(!mem ? "Parameter 'mem' is invalid" : "Parameter 'size' is invalid");
        return NULL;
    }
    SDL_RWops *rw = SDL_AllocRW();
    if (!rw)
        return NULL;
    rw->size = mem_size;
    rw->seek = mem_seek;
    rw->read = mem_read;
    rw->write = mem_write;
    rw->close = mem_close;
    rw->hidden.mem.base = rw->hidden.mem.here = mem;
    rw->hidden.mem.stop = (Uint8 *)mem + size;
    rw->type = SDL_RWOPS_MEMORY;
    return rw;
}

Sint64 SDL_RWsize(SDL_RWops *c) { return c->size(c); }
Sint64 SDL_RWseek(SDL_RWops *c, Sint64 off, int whence) { return c->seek(c, off, whence); }
Sint64 SDL_RWtell(SDL_RWops *c) { return c->seek(c, 0, RW_SEEK_CUR); }
size_t SDL_RWread(SDL_RWops *c, void *p, size_t size, size_t n) { return c->read(c, p, size, n); }
int SDL_RWclose(SDL_RWops *c) { return c->close(c); }

Uint16 SDL_ReadBE16(SDL_RWops *s)
{
    Uint8 b[2] = {0, 0};
    SDL_RWread(s, b, 2, 1);
    return (Uint16)((b[0] << 8) | b[1]);
}
Uint32 SDL_ReadBE32(SDL_RWops *s)
{
    Uint8 b[4] = {0, 0, 0, 0};
    SDL_RWread(s, b, 4, 1);
    return ((Uint32)b[0] << 24) | ((Uint32)b[1] << 16) | ((Uint32)b[2] << 8) | b[3];
}
Uint32 SDL_ReadLE32(SDL_RWops *s)
{
    Uint32 v = 0;
    SDL_RWread(s, &v, 4, 1);
    return v;
}

/* Read a whole stream into a NUL-terminated malloc'd buffer. */
static char *slurp(SDL_RWops *rw, size_t *len)
{
    size_t cap = 65536, n = 0;
    Sint64 sz = rw->size(rw);
    if (sz > 0)
        cap = (size_t)sz + 1;
    char *buf = malloc(cap);
    for (;;) {
        if (n + 1 >= cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) {
                free(buf);
                return NULL;
            }
            buf = nb;
        }
        size_t r = rw->read(rw, buf + n, 1, cap - n - 1);
        if (r == 0)
            break;
        n += r;
    }
    buf[n] = 0;
    *len = n;
    return buf;
}

SDL_AudioSpec *SDL_LoadWAV_RW(SDL_RWops *src, int freesrc, SDL_AudioSpec *spec, Uint8 **audio_buf, Uint32 *audio_len)
{
    if (!src) {
        SDL_SetError("Parameter 'src' is invalid");
        return NULL;
    }
    size_t len = 0;
    char *data = slurp(src, &len);
    if (freesrc)
        SDL_RWclose(src);
    if (!data) {
        SDL_SetError("Out of memory");
        return NULL;
    }
    SDL_AudioSpec *r = host_load_wav(data, (int)len, spec, audio_buf, audio_len);
    free(data);
    return r;
}

int SDL_GameControllerAddMappingsFromRW(SDL_RWops *rw, int freerw)
{
    if (!rw)
        return SDL_SetError("Invalid RWops");
    size_t len = 0;
    char *data = slurp(rw, &len);
    if (freerw)
        SDL_RWclose(rw);
    if (!data)
        return SDL_SetError("Out of memory");
    int r = host_add_mappings(data, (int)len);
    free(data);
    return r;
}

/* ---- paths ---- */
char *SDL_GetPrefPath(const char *org, const char *app)
{
    if (!app) {
        SDL_SetError("Parameter 'app' is invalid");
        return NULL;
    }
    if (!org)
        org = "";
    const char *xdg = getenv("XDG_DATA_HOME"), *append = "/";
    if (!xdg || !*xdg) {
        xdg = getenv("HOME");
        if (!xdg) {
            SDL_SetError("neither XDG_DATA_HOME nor HOME environment is set");
            return NULL;
        }
        append = "/.local/share/";
    }
    size_t len = strlen(xdg) + strlen(append) + strlen(org) + strlen(app) + 3;
    char *path = malloc(len);
    if (*org)
        snprintf(path, len, "%s%s%s/%s/", xdg, append, org, app);
    else
        snprintf(path, len, "%s%s%s/", xdg, append, app);
    for (char *p = path + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (mkdir(path, 0700) != 0 && errno != EEXIST) {
                SDL_SetError("Couldn't create directory '%s'", path);
                free(path);
                return NULL;
            }
            *p = '/';
        }
    }
    return path;
}

/* ---- GL entry points ---- */
struct gl_entry { const char *name; void (*fn)(void); };
extern const struct gl_entry gl_entries[];

void *SDL_GL_GetProcAddress(const char *proc)
{
    for (const struct gl_entry *e = gl_entries; e->name; e++)
        if (strcmp(e->name, proc) == 0)
            return (void *)e->fn;
    return NULL;
}

/* ---- audio callback pump ----
 * The host's audio thread can't run guest code itself (it has no guest TLS), so a
 * guest thread waits for requests and runs the game's callback on its behalf. */
struct pump { uint32_t token; SDL_AudioCallback cb; void *ud; int cap; };

static void *pump_main(void *arg)
{
    struct pump *p = arg;
    Uint8 *buf = malloc(p->cap);
    for (;;) {
        int len = host_audio_wait(p->token, buf, p->cap);
        if (len < 0)
            break;
        p->cb(p->ud, buf, len);
        host_audio_done(p->token);
    }
    free(buf);
    free(p);
    return NULL;
}

SDL_AudioDeviceID SDL_OpenAudioDevice(const char *device, int iscapture, const SDL_AudioSpec *desired,
                                      SDL_AudioSpec *obtained, int allowed_changes)
{
    SDL_AudioSpec local;
    if (!obtained)
        obtained = &local;
    uint64_t r = host_open_audio(device, iscapture, desired, obtained, allowed_changes);
    SDL_AudioDeviceID id = (SDL_AudioDeviceID)r;
    if (id && desired && desired->callback) {
        struct pump *p = malloc(sizeof *p);
        p->token = (uint32_t)(r >> 32);
        p->cb = desired->callback;
        p->ud = desired->userdata;
        p->cap = 1 << 16;
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_create(&th, &at, pump_main, p);
        pthread_attr_destroy(&at);
    }
    return id;
}
