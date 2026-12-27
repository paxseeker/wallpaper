#include "renderer.h"
#include "cover.h"
#include "cuda_gl.h"
#include "yuv.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-egl.h>

#ifndef EGL_DEVICE_EXT
#define EGL_DEVICE_EXT 0x322C
#endif
#ifndef EGL_NO_DEVICE_EXT
#define EGL_NO_DEVICE_EXT ((EGLDeviceEXT)0)
#endif
#ifndef EGL_DRM_DEVICE_FILE_EXT
#define EGL_DRM_DEVICE_FILE_EXT 0x3233
#endif
#ifndef EGL_DRM_RENDER_NODE_FILE_EXT
#define EGL_DRM_RENDER_NODE_FILE_EXT 0x3377
#endif
#ifndef GL_UNPACK_ROW_LENGTH_EXT
#define GL_UNPACK_ROW_LENGTH_EXT 0x0CF2
#endif

typedef EGLImageKHR (*CreateImageKHRProc)(EGLDisplay display, EGLContext ctx,
    EGLenum target, EGLClientBuffer buffer, const EGLint *attrib_list);
typedef EGLBoolean (*DestroyImageKHRProc)(EGLDisplay display, EGLImageKHR image);
typedef void (*ImageTargetTextureProc)(GLenum target, void *image);
typedef EGLBoolean (*QueryDisplayAttribProc)(EGLDisplay display,
    EGLint attribute, EGLAttrib *value);
typedef const char *(*QueryDeviceStringProc)(EGLDeviceEXT device,
    EGLint name);

struct Renderer {
  struct wl_display *wl_display;
  struct wl_egl_window *egl_window;
  EGLDisplay display;
  EGLContext context;
  EGLSurface window_surface;
  EGLConfig config;

  GLuint dma_program;
  GLuint cpu_program;
  GLint u_dma_tex;
  GLint u_dma_uv_scale;
  GLint u_dma_uv_offset;
  GLint u_cpu_y;
  GLint u_cpu_uv;
  GLint u_cpu_matrix;
  GLint u_cpu_offset;
  GLint u_cpu_uv_scale;
  GLint u_cpu_uv_offset;
  GLuint vbo;

  CreateImageKHRProc create_image;
  DestroyImageKHRProc destroy_image;
  ImageTargetTextureProc image_target;

  int has_dma_import;
  int has_gl_external;
  int has_import_modifiers;
  int has_unpack_subimage;
  int width;
  int height;
  double video_aspect;

  enum GpuKind gpu_kind;
  char render_node[64];

  GLuint current_texture;
  EGLImageKHR current_image;

  GLuint y_texture;
  GLuint uv_texture;
  int y_width;
  int y_height;
  int uv_width;
  int uv_height;
  uint8_t *staging;
  size_t staging_size;

  struct CudaGl *cuda;
  struct CudaGlTexture *cuda_y;
  struct CudaGlTexture *cuda_uv;
  GLuint cuda_y_texture;
  GLuint cuda_uv_texture;
  int cuda_y_width;
  int cuda_y_height;
  int cuda_uv_width;
  int cuda_uv_height;
  void *cuda_context;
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

static void destroy_cuda_textures(struct Renderer *renderer)
{
  if (!renderer || !renderer->cuda)
    return;
  if (renderer->cuda_y)
    cuda_gl_texture_destroy(renderer->cuda, renderer->cuda_y);
  if (renderer->cuda_uv)
    cuda_gl_texture_destroy(renderer->cuda, renderer->cuda_uv);
  if (renderer->cuda_y_texture)
    glDeleteTextures(1, &renderer->cuda_y_texture);
  if (renderer->cuda_uv_texture)
    glDeleteTextures(1, &renderer->cuda_uv_texture);
  renderer->cuda_y = NULL;
  renderer->cuda_uv = NULL;
  renderer->cuda_y_texture = 0;
  renderer->cuda_uv_texture = 0;
  renderer->cuda_y_width = 0;
  renderer->cuda_y_height = 0;
  renderer->cuda_uv_width = 0;
  renderer->cuda_uv_height = 0;
  renderer->cuda_context = NULL;
}

static void renderer_detect_gpu(struct Renderer *renderer)
{
  const char *egl_extensions = eglQueryString(renderer->display,
      EGL_EXTENSIONS);
  const char *gl_vendor = (const char *)glGetString(GL_VENDOR);
  const char *gl_renderer = (const char *)glGetString(GL_RENDERER);
  enum GpuKind kind = GPU_UNKNOWN;

  renderer->gpu_kind = GPU_UNKNOWN;
  renderer->render_node[0] = '\0';

  if (egl_extensions &&
      has_extension(egl_extensions, "EGL_EXT_device_query")) {
    QueryDisplayAttribProc query_display =
        (QueryDisplayAttribProc)eglGetProcAddress(
            "eglQueryDisplayAttribEXT");
    QueryDeviceStringProc query_device =
        (QueryDeviceStringProc)eglGetProcAddress(
            "eglQueryDeviceStringEXT");

    if (query_display && query_device) {
      EGLAttrib attrib = 0;
      EGLDeviceEXT device = EGL_NO_DEVICE_EXT;

      if (query_display(renderer->display, EGL_DEVICE_EXT, &attrib)) {
        device = (EGLDeviceEXT)(uintptr_t)attrib;
        if (device != EGL_NO_DEVICE_EXT) {
          if (has_extension(egl_extensions,
                  "EGL_EXT_device_drm_render_node")) {
            const char *node = query_device(device,
                EGL_DRM_RENDER_NODE_FILE_EXT);
            if (node && node[0]) {
              snprintf(renderer->render_node,
                  sizeof(renderer->render_node), "%s", node);
              kind = gpu_kind_from_device_path(renderer->render_node);
            }
          }
          if (kind == GPU_UNKNOWN) {
            const char *node = query_device(device,
                EGL_DRM_DEVICE_FILE_EXT);
            if (node && node[0])
              kind = gpu_kind_from_device_path(node);
          }
        }
      }
    }
  }

  if (kind == GPU_UNKNOWN) {
    if ((gl_vendor && strstr(gl_vendor, "NVIDIA")) ||
        (gl_renderer && strstr(gl_renderer, "NVIDIA")))
      kind = GPU_NVIDIA;
    else if ((gl_vendor && strstr(gl_vendor, "Intel")) ||
        (gl_renderer && strstr(gl_renderer, "Intel")))
      kind = GPU_INTEL;
    else if ((gl_vendor && (strstr(gl_vendor, "AMD") ||
            strstr(gl_vendor, "ATI"))) ||
        (gl_renderer && (strstr(gl_renderer, "AMD") ||
            strstr(gl_renderer, "Radeon"))))
      kind = GPU_AMD;
  }

  renderer->gpu_kind = kind;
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
      "  v_uv = vec2(uv.x, 1.0 - uv.y) * u_uv_scale + u_uv_offset;\n"
      "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
      "}\n";
  static const char *dma_fragment_shader =
      "#extension GL_OES_EGL_image_external : require\n"
      "precision mediump float;\n"
      "varying vec2 v_uv;\n"
      "uniform samplerExternalOES u_tex;\n"
      "void main() {\n"
      "  gl_FragColor = texture2D(u_tex, v_uv);\n"
      "}\n";
  static const char *cpu_fragment_shader =
      "precision mediump float;\n"
      "varying vec2 v_uv;\n"
      "uniform sampler2D u_y_tex;\n"
      "uniform sampler2D u_uv_tex;\n"
      "uniform mat3 u_yuv_matrix;\n"
      "uniform vec3 u_yuv_offset;\n"
      "void main() {\n"
      "  float y = texture2D(u_y_tex, v_uv).r;\n"
      "  vec2 uv = texture2D(u_uv_tex, v_uv).ra;\n"
      "  vec3 rgb = u_yuv_matrix * vec3(y, uv.x, uv.y) + u_yuv_offset;\n"
      "  gl_FragColor = vec4(rgb, 1.0);\n"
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
  renderer->gpu_kind = GPU_UNKNOWN;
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

  renderer->has_dma_import = has_extension(egl_extensions,
      "EGL_EXT_image_dma_buf_import");
  renderer->has_import_modifiers = has_extension(egl_extensions,
      "EGL_EXT_image_dma_buf_import_modifiers");

  renderer->create_image = (CreateImageKHRProc)
      eglGetProcAddress("eglCreateImageKHR");
  renderer->destroy_image = (DestroyImageKHRProc)
      eglGetProcAddress("eglDestroyImageKHR");
  renderer->image_target = (ImageTargetTextureProc)
      eglGetProcAddress("glEGLImageTargetTexture2DOES");
  if (!renderer->create_image || !renderer->destroy_image ||
      !renderer->image_target)
    renderer->has_dma_import = 0;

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

  renderer->has_gl_external = has_extension(gl_extensions,
      "GL_OES_EGL_image") &&
      has_extension(gl_extensions, "GL_OES_EGL_image_external");
  renderer->has_unpack_subimage = has_extension(gl_extensions,
      "GL_EXT_unpack_subimage");
  renderer_detect_gpu(renderer);

  if (renderer->gpu_kind == GPU_NVIDIA) {
    renderer->cuda = cuda_gl_create();
    if (!renderer->cuda)
      fprintf(stderr,
          "renderer: CUDA-GL interop unavailable; using CPU NV12 fallback\n");
  }

  if (renderer->has_dma_import && renderer->has_gl_external) {
    renderer->dma_program = create_program(vertex_shader,
        dma_fragment_shader);
    if (!renderer->dma_program)
      goto fail;
    renderer->u_dma_tex = glGetUniformLocation(renderer->dma_program,
        "u_tex");
    renderer->u_dma_uv_scale = glGetUniformLocation(renderer->dma_program,
        "u_uv_scale");
    renderer->u_dma_uv_offset = glGetUniformLocation(renderer->dma_program,
        "u_uv_offset");
    if (renderer->u_dma_tex < 0 || renderer->u_dma_uv_scale < 0 ||
        renderer->u_dma_uv_offset < 0) {
      fprintf(stderr, "renderer: failed to find DMA-BUF shader uniforms\n");
      goto fail;
    }
  } else {
    fprintf(stderr,
        "renderer: DMA-BUF import unavailable; using CPU frame path\n");
  }

  renderer->cpu_program = create_program(vertex_shader, cpu_fragment_shader);
  if (!renderer->cpu_program)
    goto fail;
  renderer->u_cpu_y = glGetUniformLocation(renderer->cpu_program,
      "u_y_tex");
  renderer->u_cpu_uv = glGetUniformLocation(renderer->cpu_program,
      "u_uv_tex");
  renderer->u_cpu_matrix = glGetUniformLocation(renderer->cpu_program,
      "u_yuv_matrix");
  renderer->u_cpu_offset = glGetUniformLocation(renderer->cpu_program,
      "u_yuv_offset");
  renderer->u_cpu_uv_scale = glGetUniformLocation(renderer->cpu_program,
      "u_uv_scale");
  renderer->u_cpu_uv_offset = glGetUniformLocation(renderer->cpu_program,
      "u_uv_offset");
  if (renderer->u_cpu_y < 0 || renderer->u_cpu_uv < 0 ||
      renderer->u_cpu_matrix < 0 || renderer->u_cpu_offset < 0 ||
      renderer->u_cpu_uv_scale < 0 || renderer->u_cpu_uv_offset < 0) {
    fprintf(stderr, "renderer: failed to find CPU shader uniforms\n");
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

int renderer_cuda_interop_available(struct Renderer *renderer)
{
  return renderer && renderer->cuda && renderer->gpu_kind == GPU_NVIDIA;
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

static int draw_dmabuf(struct Renderer *renderer, const struct VideoFrame *frame)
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
  if (!renderer->has_dma_import || !renderer->has_gl_external ||
      !renderer->create_image || !renderer->destroy_image ||
      !renderer->image_target || !renderer->dma_program) {
    fprintf(stderr,
        "renderer: DMA-BUF rendering is not supported by this EGL/GLES "
        "context\n");
    return -1;
  }
  if (frame->kind != VIDEO_FRAME_DMABUF ||
      frame->u.dmabuf.format != DRM_FORMAT_NV12 ||
      frame->u.dmabuf.nb_planes != 2 ||
      frame->width <= 0 || frame->height <= 0) {
    fprintf(stderr,
        "renderer: unsupported frame format=0x%08x planes=%d size=%dx%d "
        "(expected NV12 with 2 planes)\n",
        frame->u.dmabuf.format, frame->u.dmabuf.nb_planes,
        frame->width, frame->height);
    return -1;
  }

  renderer_clear_current(renderer);

  attrs[n++] = EGL_WIDTH;
  attrs[n++] = frame->width;
  attrs[n++] = EGL_HEIGHT;
  attrs[n++] = frame->height;
  attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
  attrs[n++] = (EGLint)frame->u.dmabuf.format;

  for (i = 0; i < 2; i++) {
    const struct VideoPlane *plane = &frame->u.dmabuf.planes[i];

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
        eglGetError(), frame->u.dmabuf.format,
        (unsigned long long)frame->u.dmabuf.planes[0].modifier);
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

  glUseProgram(renderer->dma_program);
  glUniform2f(renderer->u_dma_uv_scale, transform.scale_x,
      transform.scale_y);
  glUniform2f(renderer->u_dma_uv_offset, transform.offset_x,
      transform.offset_y);
  glUniform1i(renderer->u_dma_tex, 0);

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

static int ensure_cpu_textures(struct Renderer *renderer, int width, int height)
{
  int uv_width = width / 2;
  int uv_height = height / 2;

  if (!renderer->y_texture || !renderer->uv_texture) {
    if (renderer->y_texture) {
      glDeleteTextures(1, &renderer->y_texture);
      renderer->y_texture = 0;
    }
    if (renderer->uv_texture) {
      glDeleteTextures(1, &renderer->uv_texture);
      renderer->uv_texture = 0;
    }
    glGenTextures(1, &renderer->y_texture);
    glGenTextures(1, &renderer->uv_texture);
    if (!renderer->y_texture || !renderer->uv_texture) {
      if (renderer->y_texture)
        glDeleteTextures(1, &renderer->y_texture);
      if (renderer->uv_texture)
        glDeleteTextures(1, &renderer->uv_texture);
      renderer->y_texture = 0;
      renderer->uv_texture = 0;
      fprintf(stderr, "renderer: failed to create CPU textures\n");
      return -1;
    }
    glBindTexture(GL_TEXTURE_2D, renderer->y_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, renderer->uv_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  }

  if (renderer->y_width != width || renderer->y_height != height) {
    glBindTexture(GL_TEXTURE_2D, renderer->y_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, width, height, 0,
        GL_LUMINANCE, GL_UNSIGNED_BYTE, NULL);
    renderer->y_width = width;
    renderer->y_height = height;
  }
  if (renderer->uv_width != uv_width || renderer->uv_height != uv_height) {
    glBindTexture(GL_TEXTURE_2D, renderer->uv_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE_ALPHA, uv_width, uv_height,
        0, GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, NULL);
    renderer->uv_width = uv_width;
    renderer->uv_height = uv_height;
  }
  return 0;
}

static int ensure_cuda_textures(struct Renderer *renderer,
    const struct VideoFrame *frame)
{
  int width = frame->width;
  int height = frame->height;
  int uv_width = width / 2;
  int uv_height = height / 2;

  if (!renderer->cuda || !frame->u.cuda.cuda_context) {
    fprintf(stderr, "renderer: CUDA-GL not initialized for CUDA frame\n");
    return -1;
  }
  if (renderer->cuda_y &&
      renderer->cuda_context != frame->u.cuda.cuda_context) {
    fprintf(stderr,
        "renderer: CUDA context changed while CUDA textures are active\n");
    return -1;
  }
  if (renderer->cuda_y &&
      (renderer->cuda_y_width != width ||
       renderer->cuda_y_height != height ||
       renderer->cuda_uv_width != uv_width ||
       renderer->cuda_uv_height != uv_height))
    destroy_cuda_textures(renderer);

  if (renderer->cuda_y)
    return 0;

  renderer->cuda_context = frame->u.cuda.cuda_context;
  glGenTextures(1, &renderer->cuda_y_texture);
  glGenTextures(1, &renderer->cuda_uv_texture);
  if (!renderer->cuda_y_texture || !renderer->cuda_uv_texture) {
    fprintf(stderr, "renderer: failed to create CUDA GL textures\n");
    destroy_cuda_textures(renderer);
    return -1;
  }

  glBindTexture(GL_TEXTURE_2D, renderer->cuda_y_texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, width, height, 0,
      GL_LUMINANCE, GL_UNSIGNED_BYTE, NULL);

  glBindTexture(GL_TEXTURE_2D, renderer->cuda_uv_texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE_ALPHA, uv_width, uv_height, 0,
      GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, NULL);

  renderer->cuda_y = cuda_gl_texture_create(renderer->cuda,
      renderer->cuda_y_texture);
  renderer->cuda_uv = cuda_gl_texture_create(renderer->cuda,
      renderer->cuda_uv_texture);
  if (!renderer->cuda_y || !renderer->cuda_uv) {
    fprintf(stderr, "renderer: failed to register CUDA GL textures\n");
    destroy_cuda_textures(renderer);
    return -1;
  }

  renderer->cuda_y_width = width;
  renderer->cuda_y_height = height;
  renderer->cuda_uv_width = uv_width;
  renderer->cuda_uv_height = uv_height;
  return 0;
}

static int ensure_staging(struct Renderer *renderer, size_t size)
{
  uint8_t *staging;

  if (renderer->staging_size >= size)
    return 0;
  staging = realloc(renderer->staging, size);
  if (!staging) {
    fprintf(stderr, "renderer: out of memory for staging buffer\n");
    return -1;
  }
  renderer->staging = staging;
  renderer->staging_size = size;
  return 0;
}

static int upload_cpu_plane(struct Renderer *renderer, GLuint texture,
    int width, int height, GLenum format, const uint8_t *data, int linesize,
    int row_bytes)
{
  int row_length = linesize / row_bytes;

  if (row_length < width) {
    fprintf(stderr, "renderer: invalid CPU plane stride %d for width %d\n",
        linesize, width);
    return -1;
  }

  glBindTexture(GL_TEXTURE_2D, texture);
  if (row_length == width) {
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, format,
        GL_UNSIGNED_BYTE, data);
    return 0;
  }

  if (renderer->has_unpack_subimage) {
    glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, row_length);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, format,
        GL_UNSIGNED_BYTE, data);
    glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 0);
    return 0;
  }

  if (ensure_staging(renderer, (size_t)width * height * row_bytes) != 0)
    return -1;
  for (int y = 0; y < height; y++) {
    memcpy(renderer->staging + (size_t)y * width * row_bytes,
        data + (size_t)y * linesize, (size_t)width * row_bytes);
  }
  glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, format,
      GL_UNSIGNED_BYTE, renderer->staging);
  return 0;
}

static int draw_yuv_textures(struct Renderer *renderer,
    const struct VideoFrame *frame, GLuint y_texture, GLuint uv_texture)
{
  struct CoverTransform transform;
  float matrix[9];
  float offset[3];
  double surface_aspect;
  GLenum gl_error;

  surface_aspect = (double)renderer->width / (double)renderer->height;
  cover_compute(renderer->video_aspect, surface_aspect, &transform);
  yuv_compute_matrix(frame->colorspace, frame->color_range, matrix, offset);

  glViewport(0, 0, renderer->width, renderer->height);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);

  glUseProgram(renderer->cpu_program);
  glUniform2f(renderer->u_cpu_uv_scale, transform.scale_x, transform.scale_y);
  glUniform2f(renderer->u_cpu_uv_offset, transform.offset_x, transform.offset_y);
  glUniform1i(renderer->u_cpu_y, 0);
  glUniform1i(renderer->u_cpu_uv, 1);
  glUniformMatrix3fv(renderer->u_cpu_matrix, 1, GL_TRUE, matrix);
  glUniform3fv(renderer->u_cpu_offset, 1, offset);

  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, y_texture);
  glActiveTexture(GL_TEXTURE1);
  glBindTexture(GL_TEXTURE_2D, uv_texture);

  glBindBuffer(GL_ARRAY_BUFFER, renderer->vbo);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (const void *)0);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glDisableVertexAttribArray(0);
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glActiveTexture(GL_TEXTURE1);
  glBindTexture(GL_TEXTURE_2D, 0);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, 0);
  glUseProgram(0);

  gl_error = glGetError();
  if (gl_error != GL_NO_ERROR) {
    fprintf(stderr, "renderer: GL YUV draw failed: 0x%x\n", gl_error);
    return -1;
  }
  return 0;
}

static int draw_cpu(struct Renderer *renderer, const struct VideoFrame *frame)
{
  if (!renderer || !frame || frame->kind != VIDEO_FRAME_CPU_NV12 ||
      frame->width <= 0 || frame->height <= 0 ||
      !frame->u.cpu.data[0] || !frame->u.cpu.data[1] ||
      frame->u.cpu.linesize[0] <= 0 || frame->u.cpu.linesize[1] <= 0) {
    fprintf(stderr, "renderer: invalid CPU NV12 frame\n");
    return -1;
  }

  if (ensure_cpu_textures(renderer, frame->width, frame->height) != 0)
    return -1;

  renderer_clear_current(renderer);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  if (upload_cpu_plane(renderer, renderer->y_texture,
          frame->width, frame->height, GL_LUMINANCE,
          frame->u.cpu.data[0], frame->u.cpu.linesize[0], 1) != 0)
    return -1;
  if (upload_cpu_plane(renderer, renderer->uv_texture,
          frame->width / 2, frame->height / 2, GL_LUMINANCE_ALPHA,
          frame->u.cpu.data[1], frame->u.cpu.linesize[1], 2) != 0)
    return -1;

  return draw_yuv_textures(renderer, frame, renderer->y_texture,
      renderer->uv_texture);
}

static int draw_cuda(struct Renderer *renderer, const struct VideoFrame *frame)
{
  int rc;

  if (!renderer || !frame || frame->kind != VIDEO_FRAME_CUDA ||
      frame->width <= 0 || frame->height <= 0 ||
      (frame->width % 2) != 0 || (frame->height % 2) != 0 ||
      !frame->u.cuda.data[0] || !frame->u.cuda.data[1] ||
      frame->u.cuda.linesize[0] <= 0 || frame->u.cuda.linesize[1] <= 0 ||
      !frame->u.cuda.cuda_context) {
    fprintf(stderr, "renderer: invalid CUDA NV12 frame\n");
    return -1;
  }
  if (!renderer->cuda) {
    fprintf(stderr, "renderer: CUDA-GL interop is unavailable\n");
    return -1;
  }
  if (cuda_gl_push_context(renderer->cuda,
          frame->u.cuda.cuda_context) != 0) {
    fprintf(stderr, "renderer: failed to enter CUDA context\n");
    return -1;
  }

  rc = ensure_cuda_textures(renderer, frame);
  if (rc == 0) {
    rc = cuda_gl_copy_texture(renderer->cuda, renderer->cuda_y,
        (const void *)(uintptr_t)frame->u.cuda.data[0],
        frame->u.cuda.linesize[0], frame->width, frame->height);
    if (rc == 0)
      rc = cuda_gl_copy_texture(renderer->cuda, renderer->cuda_uv,
          (const void *)(uintptr_t)frame->u.cuda.data[1],
          frame->u.cuda.linesize[1], frame->width, frame->height / 2);
  }
  cuda_gl_pop_context(renderer->cuda);
  if (rc != 0) {
    fprintf(stderr, "renderer: CUDA-GL texture copy failed\n");
    return -1;
  }

  renderer_clear_current(renderer);
  return draw_yuv_textures(renderer, frame, renderer->cuda_y_texture,
      renderer->cuda_uv_texture);
}

int renderer_draw(struct Renderer *renderer, const struct VideoFrame *frame)
{
  if (!renderer || !frame) {
    fprintf(stderr, "renderer: invalid draw arguments\n");
    return -1;
  }
  if (frame->kind == VIDEO_FRAME_DMABUF)
    return draw_dmabuf(renderer, frame);
  if (frame->kind == VIDEO_FRAME_CPU_NV12)
    return draw_cpu(renderer, frame);
  if (frame->kind == VIDEO_FRAME_CUDA)
    return draw_cuda(renderer, frame);
  fprintf(stderr, "renderer: unsupported frame kind %d\n", frame->kind);
  return -1;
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

int renderer_gpu_info(struct Renderer *renderer, enum GpuKind *kind,
    char *render_node, size_t render_node_size)
{
  if (!renderer || !kind) {
    fprintf(stderr, "renderer: invalid GPU info arguments\n");
    return -1;
  }
  *kind = renderer->gpu_kind;
  if (render_node && render_node_size > 0)
    snprintf(render_node, render_node_size, "%s", renderer->render_node);
  return 0;
}

int renderer_set_aspect(struct Renderer *renderer, double video_aspect)
{
  if (!renderer || video_aspect <= 0.0) {
    fprintf(stderr, "renderer: invalid aspect\n");
    return -1;
  }
  renderer->video_aspect = video_aspect;
  return 0;
}

void renderer_destroy(struct Renderer *renderer)
{
  if (!renderer)
    return;

  if (renderer->display != EGL_NO_DISPLAY && renderer->context != EGL_NO_CONTEXT
      && renderer->window_surface != EGL_NO_SURFACE) {
    renderer_clear_current(renderer);
    if (renderer->cuda_y || renderer->cuda_uv) {
      if (renderer->cuda && renderer->cuda_context &&
          cuda_gl_push_context(renderer->cuda,
              renderer->cuda_context) == 0) {
        destroy_cuda_textures(renderer);
        cuda_gl_pop_context(renderer->cuda);
      } else {
        fprintf(stderr,
            "renderer: failed to enter CUDA context for texture cleanup\n");
      }
    }
    if (renderer->y_texture)
      glDeleteTextures(1, &renderer->y_texture);
    if (renderer->uv_texture)
      glDeleteTextures(1, &renderer->uv_texture);
  }

  free(renderer->staging);
  if (renderer->vbo)
    glDeleteBuffers(1, &renderer->vbo);
  if (renderer->dma_program)
    glDeleteProgram(renderer->dma_program);
  if (renderer->cpu_program)
    glDeleteProgram(renderer->cpu_program);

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

  if (renderer->cuda) {
    cuda_gl_destroy(renderer->cuda);
    renderer->cuda = NULL;
  }

  free(renderer);
}
