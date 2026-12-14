// GLES2 calls from the guest, forwarded to the host's GL driver.
#define SDL_MAIN_HANDLED
#include "common.h"
#include "cpu.h"
#include "sdl_bridge.h"
#include <SDL.h>
// SDL's bundled GLES2 headers, without SDL_opengles2.h (which wants system GLES2 headers).
#include <SDL_opengles2_khrplatform.h>
#include <SDL_opengles2_gl2platform.h>
#include <SDL_opengles2_gl2.h>
#include <regex>
#include <string>
#include <vector>

using cpu::Thread;

namespace bridge {
bool g_desktop_gl = false;  // true when running the game's GLES2 on a desktop GL 2.1 context

namespace {
// Desktop GL 2.1 equivalents for the few ES2-only entry points.
void GL_APIENTRY fb_glClearDepthf(GLfloat d) {
    static auto f = reinterpret_cast<void (GL_APIENTRY*)(double)>(SDL_GL_GetProcAddress("glClearDepth"));
    if (f) f(d);
}
void GL_APIENTRY fb_glDepthRangef(GLfloat n, GLfloat fa) {
    static auto f = reinterpret_cast<void (GL_APIENTRY*)(double, double)>(SDL_GL_GetProcAddress("glDepthRange"));
    if (f) f(n, fa);
}
void GL_APIENTRY fb_glReleaseShaderCompiler() {}
void GL_APIENTRY fb_glShaderBinary(GLsizei, const GLuint*, GLenum, const void*, GLsizei) {}
void GL_APIENTRY fb_glGetShaderPrecisionFormat(GLenum, GLenum ptype, GLint* range, GLint* prec) {
    bool is_float = ptype <= GL_HIGH_FLOAT;
    if (range) { range[0] = is_float ? 127 : 31; range[1] = is_float ? 127 : 30; }
    if (prec) *prec = is_float ? 23 : 0;
}

void* gl_resolve(const char* name) {
    void* p = SDL_GL_GetProcAddress(name);
    if (p) return p;
    struct { const char* n; void* f; } fallbacks[] = {
        {"glClearDepthf", reinterpret_cast<void*>(&fb_glClearDepthf)},
        {"glDepthRangef", reinterpret_cast<void*>(&fb_glDepthRangef)},
        {"glReleaseShaderCompiler", reinterpret_cast<void*>(&fb_glReleaseShaderCompiler)},
        {"glShaderBinary", reinterpret_cast<void*>(&fb_glShaderBinary)},
        {"glGetShaderPrecisionFormat", reinterpret_cast<void*>(&fb_glGetShaderPrecisionFormat)},
    };
    for (auto& f : fallbacks) if (std::strcmp(f.n, name) == 0) return f.f;
    fatal("the graphics driver has no %s", name);
}

// GLSL ES 1.00 -> desktop GLSL 1.20.
std::string desktop_shader(const std::string& src) {
    static const std::regex precision_stmt(R"(precision\s+(lowp|mediump|highp)\s+\w+\s*;)");
    static const std::regex version(R"(#version\s+100[^\n]*)");
    std::string s = std::regex_replace(src, precision_stmt, "");
    const char* header = "#version 120\n#define lowp\n#define mediump\n#define highp\n";
    if (std::regex_search(s, version)) s = std::regex_replace(s, version, header, std::regex_constants::format_first_only);
    else s = header + s;
    return s;
}
#define GL_RESOLVE(n) do { if (!p_##n) p_##n = reinterpret_cast<decltype(p_##n)>(gl_resolve(#n)); } while (0)

// Client-side pointers vs. buffer offsets depend on the current bindings.
GLuint g_array_buffer = 0, g_element_buffer = 0;

#include "gl_dispatch.inc"

void gl_glBindBuffer(Thread& t) {
    GL_RESOLVE(glBindBuffer);
    GLenum target = t.arg(0);
    GLuint b = t.arg(1);
    if (target == GL_ARRAY_BUFFER) g_array_buffer = b;
    else if (target == GL_ELEMENT_ARRAY_BUFFER) g_element_buffer = b;
    p_glBindBuffer(target, b);
}
void gl_glDeleteBuffers(Thread& t) {
    GL_RESOLVE(glDeleteBuffers);
    GLsizei n = GLsizei(t.arg(0));
    const GLuint* ids = static_cast<const GLuint*>(gptr(t.arg(1)));
    for (GLsizei i = 0; ids && i < n; i++) {
        if (ids[i] == g_array_buffer) g_array_buffer = 0;
        if (ids[i] == g_element_buffer) g_element_buffer = 0;
    }
    p_glDeleteBuffers(n, ids);
}
void gl_glVertexAttribPointer(Thread& t) {
    GL_RESOLVE(glVertexAttribPointer);
    uint32_t p = t.arg(5);
    const void* ptr = g_array_buffer ? reinterpret_cast<const void*>(uintptr_t(p)) : gptr(p);
    p_glVertexAttribPointer(t.arg(0), GLint(t.arg(1)), t.arg(2), GLboolean(t.arg(3)), GLsizei(t.arg(4)), ptr);
}
void gl_glDrawElements(Thread& t) {
    GL_RESOLVE(glDrawElements);
    uint32_t p = t.arg(3);
    const void* ptr = g_element_buffer ? reinterpret_cast<const void*>(uintptr_t(p)) : gptr(p);
    p_glDrawElements(t.arg(0), GLsizei(t.arg(1)), t.arg(2), ptr);
}
void gl_glShaderSource(Thread& t) {
    GL_RESOLVE(glShaderSource);
    GLsizei n = GLsizei(t.arg(1));
    std::vector<std::string> strs(size_t(std::max(n, 0)));
    const GLint* lens = static_cast<const GLint*>(gptr(t.arg(3)));
    for (GLsizei i = 0; i < n; i++) {
        const char* p = gstr(rd<uint32_t>(t.arg(2) + 4 * i));
        strs[i] = (lens && lens[i] >= 0) ? std::string(p, size_t(lens[i])) : std::string(p);
    }
    if (g_desktop_gl && n > 0) {  // the #version line must stay first, so translate the joined source
        std::string all;
        for (auto& x : strs) all += x;
        strs.assign(1, desktop_shader(all));
    }
    if (g_verbose) for (auto& x : strs) logf("shader source:\n%s", x.c_str());
    std::vector<const GLchar*> ptrs;
    for (auto& x : strs) ptrs.push_back(x.c_str());
    p_glShaderSource(t.arg(0), GLsizei(ptrs.size()), ptrs.data(), nullptr);
}
void gl_glGetVertexAttribPointerv(Thread& t) {
    GL_RESOLVE(glGetVertexAttribPointerv);
    void* p = nullptr;
    p_glGetVertexAttribPointerv(t.arg(0), t.arg(1), &p);
    uintptr_t v = reinterpret_cast<uintptr_t>(p);
    uintptr_t base = reinterpret_cast<uintptr_t>(mem::g_base);
    wr<uint32_t>(t.arg(2), uint32_t(v >= base && v < base + (1ull << 32) ? v - base : v));
}
void gl_glGetString(Thread& t) {
    GL_RESOLVE(glGetString);
    GLenum name = t.arg(0);
    const char* s = reinterpret_cast<const char*>(p_glGetString(name));
    std::string out = s ? s : "";
    // The game's GL loader parses an ES version string.
    // Report ES 2.0 everywhere: the Evercade is a GLES 2.0 device and that's the path the game was tested on.
    if (name == GL_VERSION) out = "OpenGL ES 2.0 (" + out + ")";
    if (name == GL_SHADING_LANGUAGE_VERSION) out = "OpenGL ES GLSL ES 1.00 (" + out + ")";
    t.r(0) = intern(out.c_str());
}
}  // namespace

void gl_context_created() {
    g_array_buffer = g_element_buffer = 0;
    GL_RESOLVE(glGetString);
    logf("GL: %s | %s | %s%s", p_glGetString(GL_VENDOR), p_glGetString(GL_RENDERER), p_glGetString(GL_VERSION),
         g_desktop_gl ? " (desktop GL fallback)" : "");
    if (g_desktop_gl) {
        // In ES2, gl_PointSize and gl_PointCoord always work; desktop GL 2.1 needs these enabled.
        auto en = reinterpret_cast<void (GL_APIENTRY*)(GLenum)>(SDL_GL_GetProcAddress("glEnable"));
        en(0x8642);  // GL_VERTEX_PROGRAM_POINT_SIZE
        en(0x8861);  // GL_POINT_SPRITE
        auto ge = reinterpret_cast<GLenum (GL_APIENTRY*)()>(SDL_GL_GetProcAddress("glGetError"));
        while (ge() != GL_NO_ERROR) {}
    }
}

bool call_gl(Thread& t, uint32_t n) {
    if (n >= std::size(gl_table)) return false;
    gl_table[n](t);
    return true;
}
}  // namespace bridge
