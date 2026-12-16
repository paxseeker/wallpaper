#include "renderer.h"
#include "cover.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-egl.h>

typedef EGLImageKHR (*CreateImageKHRProc)(EGLDisplay display, EGLContext ctx,
    EGLenum target, EGLClientBuffer buffer, const EGLint *attrib_list);
typedef EGLBoolean (*DestroyImageKHRProc)(EGLDisplay display, EGLImageKHR image);
typedef void (*ImageTargetTextureProc)(GLenum target, void *image);

struct Renderer {
  struct wl_display *wl_display;
  struct wl_egl_window *egl_window;
  EGLDisplay display;
  EGLContext context;
  EGLSurface window_surface;
  EGLConfig config;

  GLuint program;
  GLuint vbo;
  GLint u_tex;
  GLint u_uv_scale;
  GLint u_uv_offset;

  CreateImageKHRProc create_image;
  DestroyImageKHRProc destroy_image;
  ImageTargetTextureProc image_target;

  int has_import_modifiers;
  int width;
  int height;
  double video_aspect;

  GLuint current_texture;
  EGLImageKHR current_image;
};

static int has_extension(const char *extensions, const char *name)
{
  size_t len = strlen(name);
  const char *p = extensions;

  if (!extensions || !name || len == 0)
    return 0;

  while ((p = strstr(p, name)) != NULL) {
    if ((p == extensions || p[-1] == ' ') &&
        (p[len] == ' ' || p[len] == '\0'))
      return 1;
    p += len;
  }
  return 0;
}

static GLuint compile_shader(GLenum type, const char *source)
{
  GLuint shader;
  GLint compiled = 0;

  shader = glCreateShader(type);
  if (!shader) {
    fprintf(stderr, "renderer: glCreateShader failed\n");
    return 0;
  }

  glShaderSource(shader, 1, &source, NULL);
  glCompileShader(shader);
  glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
  if (!compiled) {
    char log[1024];
    GLsizei length = 0;
    glGetShaderInfoLog(shader, sizeof(log), &length, log);
    log[length < (GLsizei)sizeof(log) ? length : (GLsizei)sizeof(log) - 1] = '\0';
    fprintf(stderr, "renderer: shader compile failed: %s\n", log);
    glDeleteShader(shader);
    return 0;
  }

  return shader;
}

static GLuint create_program(const char *vertex_source,
    const char *fragment_source)
{
  GLuint vs;
  GLuint fs;
  GLuint program;
  GLint linked = 0;

  vs = compile_shader(GL_VERTEX_SHADER, vertex_source);
  if (!vs)
    return 0;

  fs = compile_shader(GL_FRAGMENT_SHADER, fragment_source);
  if (!fs) {
    glDeleteShader(vs);
    return 0;
  }

  program = glCreateProgram();
  if (!program) {
    glDeleteShader(vs);
    glDeleteShader(fs);
    fprintf(stderr, "renderer: glCreateProgram failed\n");
    return 0;
  }

  glAttachShader(program, vs);
  glAttachShader(program, fs);
  glBindAttribLocation(program, 0, "a_pos");
  glLinkProgram(program);
  glDeleteShader(vs);
  glDeleteShader(fs);

  glGetProgramiv(program, GL_LINK_STATUS, &linked);
  if (!linked) {
    char log[1024];
    GLsizei length = 0;
    glGetProgramInfoLog(program, sizeof(log), &length, log);
    log[length < (GLsizei)sizeof(log) ? length : (GLsizei)sizeof(log) - 1] = '\0';
    fprintf(stderr, "renderer: program link failed: %s\n", log);
    glDeleteProgram(program);
    return 0;
  }

  return program;
}

static void renderer_clear_current(struct Renderer *renderer)
{
  if (renderer->current_texture) {
    glDeleteTextures(1, &renderer->current_texture);
    renderer->current_texture = 0;
  }
  if (renderer->current_image != EGL_NO_IMAGE_KHR &&
      renderer->destroy_image && renderer->display != EGL_NO_DISPLAY) {
    renderer->destroy_image(renderer->display, renderer->current_image);
  }
  renderer->current_image = EGL_NO_IMAGE_KHR;
}

struct Renderer *renderer_create(struct wl_display *display,
    struct wl_surface *surface, int width, int height, double video_aspect)
{
  static const char *vertex_shader =
      "attribute vec2 a_pos;\n"
      "varying vec2 v_uv;\n"
      "uniform vec2 u_uv_scale;\n"
      "uniform vec2 u_uv_offset;\n"
      "void main() {\n"
      "  vec2 uv = a_pos * 0.5 + 0.5;\n"
      "  v_uv = vec2(1.0 - uv.x, 1.0 - uv.y) * u_uv_scale + u_uv_offset;\n"
      "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
      "}\n";
  static const char *fragment_shader =
      "#extension GL_OES_EGL_image_external : require\n"
      "precision mediump float;\n"
      "varying vec2 v_uv;\n"
      "uniform samplerExternalOES u_tex;\n"
      "void main() {\n"
      "  gl_FragColor = texture2D(u_tex, v_uv);\n"
      "}\n";
  static const GLfloat vertices[] = {
    -1.0f, -1.0f,
     1.0f, -1.0f,
    -1.0f,  1.0f,
     1.0f,  1.0f,
  };

  struct Renderer *renderer;
  EGLint major = 0;
  EGLint minor = 0;
  EGLint config_count = 0;
  EGLConfig config = NULL;
  const char *egl_extensions;
  const char *gl_extensions;

  if (!display || !surface || width <= 0 || height <= 0) {
    fprintf(stderr, "renderer: invalid arguments\n");
    return NULL;
  }

  renderer = calloc(1, sizeof(*renderer));
  if (!renderer) {
    fprintf(stderr, "renderer: out of memory\n");
    return NULL;
  }

  renderer->wl_display = display;
  renderer->display = EGL_NO_DISPLAY;
  renderer->context = EGL_NO_CONTEXT;
  renderer->window_surface = EGL_NO_SURFACE;
  renderer->current_image = EGL_NO_IMAGE_KHR;
  renderer->width = width;
  renderer->height = height;
  renderer->video_aspect = video_aspect > 0.0 ? video_aspect : 1.0;

  renderer->egl_window = wl_egl_window_create(surface, width, height);
  if (!renderer->egl_window) {
    fprintf(stderr, "renderer: wl_egl_window_create failed\n");
    goto fail;
  }

  renderer->display = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR,
      display, NULL);
  if (renderer->display == EGL_NO_DISPLAY) {
    fprintf(stderr, "renderer: eglGetPlatformDisplay failed: 0x%x\n",
        eglGetError());
    goto fail;
  }

  if (!eglInitialize(renderer->display, &major, &minor)) {
    fprintf(stderr, "renderer: eglInitialize failed: 0x%x\n", eglGetError());
    goto fail;
  }

  egl_extensions = eglQueryString(renderer->display, EGL_EXTENSIONS);
  if (!egl_extensions)
    egl_extensions = "";

  if (!has_extension(egl_extensions, "EGL_EXT_image_dma_buf_import")) {
    fprintf(stderr,
        "renderer: EGL_EXT_image_dma_buf_import is required\n");
    goto fail;
  }
  renderer->has_import_modifiers = has_extension(egl_extensions,
      "EGL_EXT_image_dma_buf_import_modifiers");

  renderer->create_image = (CreateImageKHRProc)
      eglGetProcAddress("eglCreateImageKHR");
  renderer->destroy_image = (DestroyImageKHRProc)
      eglGetProcAddress("eglDestroyImageKHR");
  renderer->image_target = (ImageTargetTextureProc)
      eglGetProcAddress("glEGLImageTargetTexture2DOES");

  if (!renderer->create_image || !renderer->destroy_image ||
      !renderer->image_target) {
    fprintf(stderr,
        "renderer: failed to resolve EGL/GLES DMA-BUF import functions\n");
    goto fail;
  }

  if (!eglBindAPI(EGL_OPENGL_ES_API)) {
    fprintf(stderr, "renderer: eglBindAPI failed: 0x%x\n", eglGetError());
    goto fail;
  }

  {
    EGLint config_attribs[] = {
      EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
      EGL_RED_SIZE, 8,
      EGL_GREEN_SIZE, 8,
      EGL_BLUE_SIZE, 8,
      EGL_ALPHA_SIZE, 8,
      EGL_NONE
    };

    if (!eglChooseConfig(renderer->display, config_attribs, &config, 1,
            &config_count) || config_count < 1) {
      fprintf(stderr, "renderer: eglChooseConfig failed: 0x%x\n",
          eglGetError());
      goto fail;
    }
  }
  renderer->config = config;

  renderer->window_surface = eglCreateWindowSurface(renderer->display,
      config, (EGLNativeWindowType)renderer->egl_window, NULL);
  if (renderer->window_surface == EGL_NO_SURFACE) {
    fprintf(stderr, "renderer: eglCreateWindowSurface failed: 0x%x\n",
        eglGetError());
    goto fail;
  }

  {
    EGLint context_attribs[] = {
      EGL_CONTEXT_CLIENT_VERSION, 2,
      EGL_NONE
    };

    renderer->context = eglCreateContext(renderer->display, config,
        EGL_NO_CONTEXT, context_attribs);
  }
  if (renderer->context == EGL_NO_CONTEXT) {
    fprintf(stderr, "renderer: eglCreateContext failed: 0x%x\n",
        eglGetError());
    goto fail;
  }

  if (!eglMakeCurrent(renderer->display, renderer->window_surface,
          renderer->window_surface, renderer->context)) {
    fprintf(stderr, "renderer: eglMakeCurrent failed: 0x%x\n", eglGetError());
    goto fail;
  }

  eglSwapInterval(renderer->display, 1);

  gl_extensions = (const char *)glGetString(GL_EXTENSIONS);
  if (!gl_extensions)
    gl_extensions = "";

  if (!has_extension(gl_extensions, "GL_OES_EGL_image") ||
      !has_extension(gl_extensions, "GL_OES_EGL_image_external")) {
    fprintf(stderr,
        "renderer: GL_OES_EGL_image and GL_OES_EGL_image_external are required\n");
    goto fail;
  }

  renderer->program = create_program(vertex_shader, fragment_shader);
  if (!renderer->program)
    goto fail;

  renderer->u_tex = glGetUniformLocation(renderer->program, "u_tex");
  renderer->u_uv_scale = glGetUniformLocation(renderer->program, "u_uv_scale");
  renderer->u_uv_offset = glGetUniformLocation(renderer->program, "u_uv_offset");
  if (renderer->u_tex < 0 || renderer->u_uv_scale < 0 ||
      renderer->u_uv_offset < 0) {
    fprintf(stderr, "renderer: failed to find shader uniforms\n");
    goto fail;
  }

  glGenBuffers(1, &renderer->vbo);
  if (!renderer->vbo) {
    fprintf(stderr, "renderer: failed to create vertex buffer\n");
    goto fail;
  }
  glBindBuffer(GL_ARRAY_BUFFER, renderer->vbo);
  glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
  glBindBuffer(GL_ARRAY_BUFFER, 0);

  return renderer;

fail:
  renderer_destroy(renderer);
  return NULL;
}

int renderer_resize(struct Renderer *renderer, int width, int height)
{
  if (!renderer || !renderer->egl_window || width <= 0 || height <= 0) {
    fprintf(stderr, "renderer: invalid resize arguments\n");
    return -1;
  }

  if (width == renderer->width && height == renderer->height)
    return 0;

  wl_egl_window_resize(renderer->egl_window, width, height, 0, 0);
  renderer->width = width;
  renderer->height = height;
  return 0;
}

int renderer_draw(struct Renderer *renderer, const struct VideoFrame *frame)
{
  EGLint attrs[64];
  int n = 0;
  int i;
  EGLImageKHR image;
  GLuint texture = 0;
  GLenum gl_error;
  struct CoverTransform transform;
  double surface_aspect;

  static const EGLint fd_attr[2] = {
    EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT
  };
  static const EGLint offset_attr[2] = {
    EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT
  };
  static const EGLint pitch_attr[2] = {
    EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT
  };
  static const EGLint modifier_lo_attr[2] = {
    EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT
  };
  static const EGLint modifier_hi_attr[2] = {
    EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT
  };

  if (!renderer || !frame) {
    fprintf(stderr, "renderer: invalid draw arguments\n");
    return -1;
  }

  if (frame->format != DRM_FORMAT_NV12 || frame->nb_planes != 2 ||
      frame->width <= 0 || frame->height <= 0) {
    fprintf(stderr,
        "renderer: unsupported frame format=0x%08x planes=%d size=%dx%d "
        "(expected NV12 with 2 planes)\n",
        frame->format, frame->nb_planes, frame->width, frame->height);
    return -1;
  }

  renderer_clear_current(renderer);

  attrs[n++] = EGL_WIDTH;
  attrs[n++] = frame->width;
  attrs[n++] = EGL_HEIGHT;
  attrs[n++] = frame->height;
  attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
  attrs[n++] = (EGLint)frame->format;

  for (i = 0; i < 2; i++) {
    const struct VideoPlane *plane = &frame->planes[i];

    if (plane->fd < 0) {
      fprintf(stderr, "renderer: invalid DMA-BUF fd for plane %d\n", i);
      return -1;
    }

    attrs[n++] = fd_attr[i];
    attrs[n++] = plane->fd;
    attrs[n++] = offset_attr[i];
    attrs[n++] = (EGLint)plane->offset;
    attrs[n++] = pitch_attr[i];
    attrs[n++] = (EGLint)plane->pitch;

    if (renderer->has_import_modifiers) {
      attrs[n++] = modifier_lo_attr[i];
      attrs[n++] = (EGLint)(uint32_t)(plane->modifier & 0xffffffffu);
      attrs[n++] = modifier_hi_attr[i];
      attrs[n++] = (EGLint)(uint32_t)(plane->modifier >> 32);
    } else if (plane->modifier != 0) {
      fprintf(stderr,
          "renderer: modifier 0x%llx requires "
          "EGL_EXT_image_dma_buf_import_modifiers\n",
          (unsigned long long)plane->modifier);
      return -1;
    }
  }
  attrs[n++] = EGL_NONE;

  image = renderer->create_image(renderer->display, EGL_NO_CONTEXT,
      EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
  if (image == EGL_NO_IMAGE_KHR) {
    fprintf(stderr,
        "renderer: eglCreateImageKHR failed: 0x%x format=0x%08x "
        "modifier=0x%llx\n",
        eglGetError(), frame->format,
        (unsigned long long)frame->planes[0].modifier);
    return -1;
  }

  glGenTextures(1, &texture);
  if (!texture) {
    fprintf(stderr, "renderer: glGenTextures failed\n");
    renderer->destroy_image(renderer->display, image);
    return -1;
  }

  glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

  renderer->image_target(GL_TEXTURE_EXTERNAL_OES, image);
  gl_error = glGetError();
  if (gl_error != GL_NO_ERROR) {
    fprintf(stderr, "renderer: glEGLImageTargetTexture2DOES failed: 0x%x\n",
        gl_error);
    glDeleteTextures(1, &texture);
    renderer->destroy_image(renderer->display, image);
    return -1;
  }

  renderer->current_texture = texture;
  renderer->current_image = image;

  surface_aspect = (double)renderer->width / (double)renderer->height;
  cover_compute(renderer->video_aspect, surface_aspect, &transform);

  glViewport(0, 0, renderer->width, renderer->height);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);

  glUseProgram(renderer->program);
  glUniform2f(renderer->u_uv_scale, transform.scale_x, transform.scale_y);
  glUniform2f(renderer->u_uv_offset, transform.offset_x, transform.offset_y);
  glUniform1i(renderer->u_tex, 0);

  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, renderer->current_texture);

  glBindBuffer(GL_ARRAY_BUFFER, renderer->vbo);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glDisableVertexAttribArray(0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
  glUseProgram(0);

  gl_error = glGetError();
  if (gl_error != GL_NO_ERROR) {
    fprintf(stderr, "renderer: GL draw failed: 0x%x\n", gl_error);
    renderer_clear_current(renderer);
    return -1;
  }

  return 0;
}

int renderer_present(struct Renderer *renderer)
{
  if (!renderer || renderer->window_surface == EGL_NO_SURFACE) {
    fprintf(stderr, "renderer: invalid present state\n");
    return -1;
  }

  if (!eglSwapBuffers(renderer->display, renderer->window_surface)) {
    fprintf(stderr, "renderer: eglSwapBuffers failed: 0x%x\n", eglGetError());
    renderer_clear_current(renderer);
    return -1;
  }

  if (wl_display_flush(renderer->wl_display) < 0 && errno != EAGAIN) {
    fprintf(stderr, "renderer: wl_display_flush failed: %s\n",
        strerror(errno));
    renderer_clear_current(renderer);
    return -1;
  }

  renderer_clear_current(renderer);
  return 0;
}

void renderer_destroy(struct Renderer *renderer)
{
  if (!renderer)
    return;

  if (renderer->display != EGL_NO_DISPLAY && renderer->context != EGL_NO_CONTEXT
      && renderer->window_surface != EGL_NO_SURFACE) {
    renderer_clear_current(renderer);
  }

  if (renderer->vbo)
    glDeleteBuffers(1, &renderer->vbo);
  if (renderer->program)
    glDeleteProgram(renderer->program);

  if (renderer->display != EGL_NO_DISPLAY) {
    eglMakeCurrent(renderer->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
        EGL_NO_CONTEXT);
    if (renderer->window_surface != EGL_NO_SURFACE)
      eglDestroySurface(renderer->display, renderer->window_surface);
    if (renderer->context != EGL_NO_CONTEXT)
      eglDestroyContext(renderer->display, renderer->context);
  }

  if (renderer->egl_window)
    wl_egl_window_destroy(renderer->egl_window);

  if (renderer->display != EGL_NO_DISPLAY)
    eglTerminate(renderer->display);

  free(renderer);
}
