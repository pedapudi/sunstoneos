/* Render the first-milestone scene (scene.h) with Mesa's llvmpipe software
 * renderer through OpenGL 4.5 on surfaceless EGL, as the reference image for
 * the board's frame.
 *
 * Usage: reference IMAGE-OUT
 *
 * glClipControl(GL_UPPER_LEFT, GL_ZERO_TO_ONE) gives OpenGL Vulkan's clip
 * conventions: clip-space y = -1 lands on the top row. OpenGL numbers window
 * rows from the bottom, so the top row is the last row glReadPixels returns,
 * and the output reverses the row order. The output is 64 x 64 RGBA8 bytes,
 * top row first, as in the Vulkan image. */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/glcorearb.h>
#include <stdio.h>
#include <stdlib.h>
#include "scene.h"

#define GLF(X) \
    X(PFNGLCLIPCONTROLPROC, glClipControl) X(PFNGLVIEWPORTPROC, glViewport) \
    X(PFNGLGENFRAMEBUFFERSPROC, glGenFramebuffers) X(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer) \
    X(PFNGLGENRENDERBUFFERSPROC, glGenRenderbuffers) X(PFNGLBINDRENDERBUFFERPROC, glBindRenderbuffer) \
    X(PFNGLRENDERBUFFERSTORAGEPROC, glRenderbufferStorage) \
    X(PFNGLFRAMEBUFFERRENDERBUFFERPROC, glFramebufferRenderbuffer) \
    X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, glCheckFramebufferStatus) X(PFNGLCLEARBUFFERFVPROC, glClearBufferfv) \
    X(PFNGLCREATESHADERPROC, glCreateShader) X(PFNGLSHADERSOURCEPROC, glShaderSource) \
    X(PFNGLCOMPILESHADERPROC, glCompileShader) X(PFNGLGETSHADERIVPROC, glGetShaderiv) \
    X(PFNGLCREATEPROGRAMPROC, glCreateProgram) X(PFNGLATTACHSHADERPROC, glAttachShader) \
    X(PFNGLLINKPROGRAMPROC, glLinkProgram) X(PFNGLGETPROGRAMIVPROC, glGetProgramiv) \
    X(PFNGLUSEPROGRAMPROC, glUseProgram) X(PFNGLGENVERTEXARRAYSPROC, glGenVertexArrays) \
    X(PFNGLBINDVERTEXARRAYPROC, glBindVertexArray) X(PFNGLGENBUFFERSPROC, glGenBuffers) \
    X(PFNGLBINDBUFFERPROC, glBindBuffer) X(PFNGLBUFFERDATAPROC, glBufferData) \
    X(PFNGLVERTEXATTRIBPOINTERPROC, glVertexAttribPointer) \
    X(PFNGLENABLEVERTEXATTRIBARRAYPROC, glEnableVertexAttribArray) X(PFNGLDRAWARRAYSPROC, glDrawArrays) \
    X(PFNGLREADPIXELSPROC, glReadPixels) X(PFNGLFINISHPROC, glFinish) X(PFNGLGETERRORPROC, glGetError)
#define DECLARE(type, name) static type p_##name;
GLF(DECLARE)

static void die(const char *what)
{
    fprintf(stderr, "reference: %s\n", what);
    exit(1);
}

static unsigned shader(GLenum kind, const char *source)
{
    unsigned s = p_glCreateShader(kind);
    GLint ok = 0;
    p_glShaderSource(s, 1, &source, NULL);
    p_glCompileShader(s);
    p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) die("shader compilation");
    return s;
}

int main(int argc, char **argv)
{
    if (argc != 2) die("usage: reference IMAGE-OUT");
    EGLDisplay display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, NULL, NULL)) die("EGL initialization");
    if (!eglBindAPI(EGL_OPENGL_API)) die("EGL OpenGL API");
    static const EGLint attributes[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 5,
        EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
    EGLContext context = eglCreateContext(display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attributes);
    if (context == EGL_NO_CONTEXT || !eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context))
        die("EGL context");
#define LOAD(type, name) if (!(p_##name = (type)eglGetProcAddress(#name))) die("missing " #name);
    GLF(LOAD)

    unsigned fbo, rbo;
    p_glGenRenderbuffers(1, &rbo);
    p_glBindRenderbuffer(GL_RENDERBUFFER, rbo);
    p_glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, SCENE_SIZE, SCENE_SIZE);
    p_glGenFramebuffers(1, &fbo);
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rbo);
    if (p_glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) die("framebuffer");
    p_glClipControl(GL_UPPER_LEFT, GL_ZERO_TO_ONE);
    p_glViewport(0, 0, SCENE_SIZE, SCENE_SIZE);
    p_glClearBufferfv(GL_COLOR, 0, scene_clear);

    unsigned program = p_glCreateProgram();
    p_glAttachShader(program, shader(GL_VERTEX_SHADER,
        "#version 450 core\n"
        "layout(location = 0) in vec4 position;\n"
        "layout(location = 1) in vec4 colour;\n"
        "layout(location = 0) out vec4 v_colour;\n"
        "void main() { gl_Position = position; v_colour = colour; }\n"));
    p_glAttachShader(program, shader(GL_FRAGMENT_SHADER,
        "#version 450 core\n"
        "layout(location = 0) in vec4 v_colour;\n"
        "layout(location = 0) out vec4 o_colour;\n"
        "void main() { o_colour = v_colour; }\n"));
    p_glLinkProgram(program);
    GLint ok = 0;
    p_glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) die("program link");
    p_glUseProgram(program);

    float v[24];
    for (unsigned i = 0; i < 3; ++i) {
        v[8 * i] = scene_clip(i, 0);
        v[8 * i + 1] = scene_clip(i, 1);
        v[8 * i + 2] = 0;
        v[8 * i + 3] = 1;
        for (unsigned c = 0; c < 4; ++c) v[8 * i + 4 + c] = scene_colour[i][c];
    }
    unsigned vao, vbo;
    p_glGenVertexArrays(1, &vao);
    p_glBindVertexArray(vao);
    p_glGenBuffers(1, &vbo);
    p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
    p_glBufferData(GL_ARRAY_BUFFER, sizeof v, v, GL_STATIC_DRAW);
    p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 32, (void *)0);
    p_glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 32, (void *)16);
    p_glEnableVertexAttribArray(0);
    p_glEnableVertexAttribArray(1);
    p_glDrawArrays(GL_TRIANGLES, 0, 3);

    static unsigned char pixels[SCENE_SIZE * SCENE_SIZE * 4];
    p_glReadPixels(0, 0, SCENE_SIZE, SCENE_SIZE, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    p_glFinish();
    if (p_glGetError() != GL_NO_ERROR) die("OpenGL error");
    FILE *f = fopen(argv[1], "wb");
    if (!f) die("cannot write the image");
    for (int y = SCENE_SIZE - 1; y >= 0; --y)
        if (fwrite(pixels + (size_t)y * SCENE_SIZE * 4, 1, SCENE_SIZE * 4, f) != SCENE_SIZE * 4) die("cannot write the image");
    if (fclose(f)) die("cannot write the image");
    return 0;
}
