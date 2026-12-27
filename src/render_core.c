#include "render_core.h"
#include "output_surface.h"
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
typedef EGLBoolean (*DestroyImageKHRProc)(EGLDisplay display,
    EGLImageKHR image);
typedef void (*ImageTargetTextureProc)(GLenum target, void *image);
typedef EGLBoolean (*QueryDisplayAttribProc)(EGLDisplay display,
    EGLint attribute, EGLAttrib *value);
typedef const char *(*QueryDeviceStringProc)(EGLDeviceEXT device,
    EGLint name);

struct CoreOutput {
  struct wl_list link;
  struct OutputSurface *surface;
  struct wl_egl_window *egl_window;
  EGLSurface egl_surface;
  int width;
  int height;
};

struct RenderCore {
  struct wl_display *wl_display;
  EGLDisplay display;
  EGLContext context;
  EGLConfig config;
  struct wl_list outputs;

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

  enum GpuKind gpu_kind;
  char render_node[64];

  int frame_prepared;
  enum VideoFrameKind prepared_kind;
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

static struct CoreOutput *find_output(struct RenderCore *core,
    const struct OutputSurface *surface)
{
  struct CoreOutput *co;

  if (!core || !surface)
    return NULL;
  wl_list_for_each(co, &core->outputs, link) {
    if (co->surface == surface)
      return co;
  }
  return NULL;
}

static int ensure_current(struct RenderCore *core)
{
  struct CoreOutput *co;

  if (!core || core->display == EGL_NO_DISPLAY ||
      core->context == EGL_NO_CONTEXT)
    return -1;
  if (eglGetCurrentContext() == core->context &&
      eglGetCurrentSurface(EGL_DRAW) != EGL_NO_SURFACE)
    return 0;
  wl_list_for_each(co, &core->outputs, link) {
    if (co->egl_surface != EGL_NO_SURFACE &&
        eglMakeCurrent(core->display, co->egl_surface, co->egl_surface,
            core->context))
      return 0;
  }
  return -1;
}

static void clear_dmabuf(struct RenderCore *core)
{
  if (!core)
    return;
  if (core->current_texture) {
    if (ensure_current(core) == 0)
      glDeleteTextures(1, &core->current_texture);
    core->current_texture = 0;
  }
  if (core->current_image != EGL_NO_IMAGE_KHR &&
      core->destroy_image && core->display != EGL_NO_DISPLAY) {
    core->destroy_image(core->display, core->current_image);
  }
  core->current_image = EGL_NO_IMAGE_KHR;
}

static void destroy_cuda_textures(struct RenderCore *core)
{
  if (!core || !core->cuda)
    return;
  if (core->cuda_y)
    cuda_gl_texture_destroy(core->cuda, core->cuda_y);
  if (core->cuda_uv)
    cuda_gl_texture_destroy(core->cuda, core->cuda_uv);
  if (core->cuda_y_texture)
    glDeleteTextures(1, &core->cuda_y_texture);
  if (core->cuda_uv_texture)
    glDeleteTextures(1, &core->cuda_uv_texture);
  core->cuda_y = NULL;
  core->cuda_uv = NULL;
  core->cuda_y_texture = 0;
  core->cuda_uv_texture = 0;
  core->cuda_y_width = 0;
  core->cuda_y_height = 0;
  core->cuda_uv_width = 0;
  core->cuda_uv_height = 0;
  core->cuda_context = NULL;
}

static void render_core_detect_gpu(struct RenderCore *core)
{
  const char *egl_extensions = eglQueryString(core->display,
      EGL_EXTENSIONS);
  const char *gl_vendor = (const char *)glGetString(GL_VENDOR);
  const char *gl_renderer = (const char *)glGetString(GL_RENDERER);
  enum GpuKind kind = GPU_UNKNOWN;

  core->gpu_kind = GPU_UNKNOWN;
  core->render_node[0] = '\0';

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

      if (query_display(core->display, EGL_DEVICE_EXT, &attrib)) {
        device = (EGLDeviceEXT)(uintptr_t)attrib;
        if (device != EGL_NO_DEVICE_EXT) {
          if (has_extension(egl_extensions,
                  "EGL_EXT_device_drm_render_node")) {
            const char *node = query_device(device,
                EGL_DRM_RENDER_NODE_FILE_EXT);
            if (node && node[0]) {
              snprintf(core->render_node, sizeof(core->render_node), "%s",
                  node);
              kind = gpu_kind_from_device_path(core->render_node);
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

  core->gpu_kind = kind;
}

static struct CoreOutput *attach_core_output(struct RenderCore *core,
    struct OutputSurface *surface)
{
  struct CoreOutput *co;
  struct wl_surface *wl_surface;
  int width;
  int height;

  if (!core || !surface || !output_surface_is_configured(surface) ||
      output_surface_is_closed(surface)) {
    fprintf(stderr,
        "renderer: cannot attach an unconfigured or closed output surface\n");
    return NULL;
  }
  if (find_output(core, surface)) {
    fprintf(stderr, "renderer: output surface is already attached\n");
    return NULL;
  }
  wl_surface = output_surface_wl_surface(surface);
  width = output_surface_pixel_width(surface);
  height = output_surface_pixel_height(surface);
  if (!wl_surface || width <= 0 || height <= 0) {
    fprintf(stderr, "renderer: invalid output surface dimensions\n");
    return NULL;
  }

  co = calloc(1, sizeof(*co));
  if (!co) {
    fprintf(stderr, "renderer: out of memory\n");
    return NULL;
  }
  co->surface = surface;
  co->width = width;
  co->height = height;
  co->egl_window = wl_egl_window_create(wl_surface, width, height);
  if (!co->egl_window) {
    fprintf(stderr, "renderer: wl_egl_window_create failed\n");
    free(co);
    return NULL;
  }
  co->egl_surface = eglCreateWindowSurface(core->display, core->config,
      (EGLNativeWindowType)co->egl_window, NULL);
  if (co->egl_surface == EGL_NO_SURFACE) {
    fprintf(stderr, "renderer: eglCreateWindowSurface failed: 0x%x\n",
        eglGetError());
    wl_egl_window_destroy(co->egl_window);
    free(co);
    return NULL;
  }
  wl_list_insert(core->outputs.prev, &co->link);
  return co;
}

struct RenderCore *render_core_create(struct wl_display *display,
    struct OutputSurface *first_surface)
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

  struct RenderCore *core;
  struct CoreOutput *first_output;
  EGLint major = 0;
  EGLint minor = 0;
  EGLint config_count = 0;
  EGLConfig config = NULL;
  const char *egl_extensions;
  const char *gl_extensions;

  if (!display || !first_surface) {
    fprintf(stderr, "renderer: invalid arguments\n");
    return NULL;
  }

  core = calloc(1, sizeof(*core));
  if (!core) {
    fprintf(stderr, "renderer: out of memory\n");
    return NULL;
  }
  core->wl_display = display;
  core->display = EGL_NO_DISPLAY;
  core->context = EGL_NO_CONTEXT;
  core->current_image = EGL_NO_IMAGE_KHR;
  core->gpu_kind = GPU_UNKNOWN;
  wl_list_init(&core->outputs);

  core->display = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR,
      display, NULL);
  if (core->display == EGL_NO_DISPLAY) {
    fprintf(stderr, "renderer: eglGetPlatformDisplay failed: 0x%x\n",
        eglGetError());
    goto fail;
  }

  if (!eglInitialize(core->display, &major, &minor)) {
    fprintf(stderr, "renderer: eglInitialize failed: 0x%x\n",
        eglGetError());
    goto fail;
  }

  egl_extensions = eglQueryString(core->display, EGL_EXTENSIONS);
  if (!egl_extensions)
    egl_extensions = "";

  core->has_dma_import = has_extension(egl_extensions,
      "EGL_EXT_image_dma_buf_import");
  core->has_import_modifiers = has_extension(egl_extensions,
      "EGL_EXT_image_dma_buf_import_modifiers");

  core->create_image = (CreateImageKHRProc)
      eglGetProcAddress("eglCreateImageKHR");
  core->destroy_image = (DestroyImageKHRProc)
      eglGetProcAddress("eglDestroyImageKHR");
  core->image_target = (ImageTargetTextureProc)
      eglGetProcAddress("glEGLImageTargetTexture2DOES");
  if (!core->create_image || !core->destroy_image || !core->image_target)
    core->has_dma_import = 0;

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

    if (!eglChooseConfig(core->display, config_attribs, &config, 1,
            &config_count) || config_count < 1) {
      fprintf(stderr, "renderer: eglChooseConfig failed: 0x%x\n",
          eglGetError());
      goto fail;
    }
  }
  core->config = config;

  {
    EGLint context_attribs[] = {
      EGL_CONTEXT_CLIENT_VERSION, 2,
      EGL_NONE
    };

    core->context = eglCreateContext(core->display, config,
        EGL_NO_CONTEXT, context_attribs);
  }
  if (core->context == EGL_NO_CONTEXT) {
    fprintf(stderr, "renderer: eglCreateContext failed: 0x%x\n",
        eglGetError());
    goto fail;
  }

  first_output = attach_core_output(core, first_surface);
  if (!first_output)
    goto fail;
  if (!eglMakeCurrent(core->display, first_output->egl_surface,
          first_output->egl_surface, core->context)) {
    fprintf(stderr, "renderer: eglMakeCurrent failed: 0x%x\n",
        eglGetError());
    goto fail;
  }

  eglSwapInterval(core->display, 1);

  gl_extensions = (const char *)glGetString(GL_EXTENSIONS);
  if (!gl_extensions)
    gl_extensions = "";

  core->has_gl_external = has_extension(gl_extensions,
      "GL_OES_EGL_image") &&
      has_extension(gl_extensions, "GL_OES_EGL_image_external");
  core->has_unpack_subimage = has_extension(gl_extensions,
      "GL_EXT_unpack_subimage");
  render_core_detect_gpu(core);

  if (core->gpu_kind == GPU_NVIDIA) {
    core->cuda = cuda_gl_create();
    if (!core->cuda)
      fprintf(stderr,
          "renderer: CUDA-GL interop unavailable; using CPU NV12 fallback\n");
  }

  if (core->has_dma_import && core->has_gl_external) {
    core->dma_program = create_program(vertex_shader, dma_fragment_shader);
    if (!core->dma_program)
      goto fail;
    core->u_dma_tex = glGetUniformLocation(core->dma_program, "u_tex");
    core->u_dma_uv_scale = glGetUniformLocation(core->dma_program,
        "u_uv_scale");
    core->u_dma_uv_offset = glGetUniformLocation(core->dma_program,
        "u_uv_offset");
    if (core->u_dma_tex < 0 || core->u_dma_uv_scale < 0 ||
        core->u_dma_uv_offset < 0) {
      fprintf(stderr, "renderer: failed to find DMA-BUF shader uniforms\n");
      goto fail;
    }
  } else {
    fprintf(stderr,
        "renderer: DMA-BUF import unavailable; using CPU frame path\n");
  }

  core->cpu_program = create_program(vertex_shader, cpu_fragment_shader);
  if (!core->cpu_program)
    goto fail;
  core->u_cpu_y = glGetUniformLocation(core->cpu_program, "u_y_tex");
  core->u_cpu_uv = glGetUniformLocation(core->cpu_program, "u_uv_tex");
  core->u_cpu_matrix = glGetUniformLocation(core->cpu_program,
      "u_yuv_matrix");
  core->u_cpu_offset = glGetUniformLocation(core->cpu_program,
      "u_yuv_offset");
  core->u_cpu_uv_scale = glGetUniformLocation(core->cpu_program,
      "u_uv_scale");
  core->u_cpu_uv_offset = glGetUniformLocation(core->cpu_program,
      "u_uv_offset");
  if (core->u_cpu_y < 0 || core->u_cpu_uv < 0 ||
      core->u_cpu_matrix < 0 || core->u_cpu_offset < 0 ||
      core->u_cpu_uv_scale < 0 || core->u_cpu_uv_offset < 0) {
    fprintf(stderr, "renderer: failed to find CPU shader uniforms\n");
    goto fail;
  }

  glGenBuffers(1, &core->vbo);
  if (!core->vbo) {
    fprintf(stderr, "renderer: failed to create vertex buffer\n");
    goto fail;
  }
  glBindBuffer(GL_ARRAY_BUFFER, core->vbo);
  glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
  glBindBuffer(GL_ARRAY_BUFFER, 0);

  return core;

fail:
  render_core_destroy(core);
  return NULL;
}

int render_core_cuda_interop_available(struct RenderCore *core)
{
  return core && core->cuda && core->gpu_kind == GPU_NVIDIA;
}

int render_core_attach_output(struct RenderCore *core,
    struct OutputSurface *surface)
{
  return attach_core_output(core, surface) ? 0 : -1;
}

int render_core_is_last_output(struct RenderCore *core,
    struct OutputSurface *surface)
{
  struct CoreOutput *co;

  if (!core || !surface)
    return 0;
  co = find_output(core, surface);
  if (!co)
    return 0;
  return co->link.next == &core->outputs && co->link.prev == &core->outputs;
}

int render_core_resize_output(struct RenderCore *core,
    struct OutputSurface *surface, int width, int height)
{
  struct CoreOutput *co;

  if (!core || !surface || width <= 0 || height <= 0) {
    fprintf(stderr, "renderer: invalid resize arguments\n");
    return -1;
  }
  co = find_output(core, surface);
  if (!co) {
    fprintf(stderr, "renderer: output surface is not attached\n");
    return -1;
  }
  if (width == co->width && height == co->height)
    return 0;
  wl_egl_window_resize(co->egl_window, width, height, 0, 0);
  co->width = width;
  co->height = height;
  return 0;
}

void render_core_detach_output(struct RenderCore *core,
    struct OutputSurface *surface)
{
  struct CoreOutput *co;

  if (!core || !surface)
    return;
  co = find_output(core, surface);
  if (!co)
    return;
  if (core->display != EGL_NO_DISPLAY) {
    if (eglGetCurrentSurface(EGL_DRAW) == co->egl_surface)
      eglMakeCurrent(core->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
          EGL_NO_CONTEXT);
    if (co->egl_surface != EGL_NO_SURFACE)
      eglDestroySurface(core->display, co->egl_surface);
  }
  if (co->egl_window)
    wl_egl_window_destroy(co->egl_window);
  wl_list_remove(&co->link);
  free(co);
}

static int prepare_dmabuf(struct RenderCore *core,
    const struct VideoFrame *frame)
{
  EGLint attrs[64];
  int n = 0;
  int i;
  EGLImageKHR image;
  GLuint texture = 0;
  GLenum gl_error;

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

  if (!core || !frame) {
    fprintf(stderr, "renderer: invalid draw arguments\n");
    return -1;
  }
  if (!core->has_dma_import || !core->has_gl_external ||
      !core->create_image || !core->destroy_image ||
      !core->image_target || !core->dma_program) {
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
  if (ensure_current(core) != 0) {
    fprintf(stderr, "renderer: no current EGL context for DMA-BUF frame\n");
    return -1;
  }

  clear_dmabuf(core);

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

    if (core->has_import_modifiers) {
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

  image = core->create_image(core->display, EGL_NO_CONTEXT,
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
    core->destroy_image(core->display, image);
    return -1;
  }

  glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

  core->image_target(GL_TEXTURE_EXTERNAL_OES, image);
  gl_error = glGetError();
  if (gl_error != GL_NO_ERROR) {
    fprintf(stderr, "renderer: glEGLImageTargetTexture2DOES failed: 0x%x\n",
        gl_error);
    glDeleteTextures(1, &texture);
    core->destroy_image(core->display, image);
    return -1;
  }

  core->current_texture = texture;
  core->current_image = image;
  return 0;
}

static int ensure_cpu_textures(struct RenderCore *core, int width, int height)
{
  int uv_width = width / 2;
  int uv_height = height / 2;

  if (!core->y_texture || !core->uv_texture) {
    if (core->y_texture) {
      glDeleteTextures(1, &core->y_texture);
      core->y_texture = 0;
    }
    if (core->uv_texture) {
      glDeleteTextures(1, &core->uv_texture);
      core->uv_texture = 0;
    }
    glGenTextures(1, &core->y_texture);
    glGenTextures(1, &core->uv_texture);
    if (!core->y_texture || !core->uv_texture) {
      if (core->y_texture)
        glDeleteTextures(1, &core->y_texture);
      if (core->uv_texture)
        glDeleteTextures(1, &core->uv_texture);
      core->y_texture = 0;
      core->uv_texture = 0;
      fprintf(stderr, "renderer: failed to create CPU textures\n");
      return -1;
    }
    glBindTexture(GL_TEXTURE_2D, core->y_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, core->uv_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  }

  if (core->y_width != width || core->y_height != height) {
    glBindTexture(GL_TEXTURE_2D, core->y_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, width, height, 0,
        GL_LUMINANCE, GL_UNSIGNED_BYTE, NULL);
    core->y_width = width;
    core->y_height = height;
  }
  if (core->uv_width != uv_width || core->uv_height != uv_height) {
    glBindTexture(GL_TEXTURE_2D, core->uv_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE_ALPHA, uv_width, uv_height,
        0, GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, NULL);
    core->uv_width = uv_width;
    core->uv_height = uv_height;
  }
  return 0;
}

static int ensure_cuda_textures(struct RenderCore *core,
    const struct VideoFrame *frame)
{
  int width = frame->width;
  int height = frame->height;
  int uv_width = width / 2;
  int uv_height = height / 2;

  if (!core->cuda || !frame->u.cuda.cuda_context) {
    fprintf(stderr, "renderer: CUDA-GL not initialized for CUDA frame\n");
    return -1;
  }
  if (core->cuda_y &&
      core->cuda_context != frame->u.cuda.cuda_context) {
    fprintf(stderr,
        "renderer: CUDA context changed while CUDA textures are active\n");
    return -1;
  }
  if (core->cuda_y &&
      (core->cuda_y_width != width ||
       core->cuda_y_height != height ||
       core->cuda_uv_width != uv_width ||
       core->cuda_uv_height != uv_height))
    destroy_cuda_textures(core);

  if (core->cuda_y)
    return 0;

  core->cuda_context = frame->u.cuda.cuda_context;
  glGenTextures(1, &core->cuda_y_texture);
  glGenTextures(1, &core->cuda_uv_texture);
  if (!core->cuda_y_texture || !core->cuda_uv_texture) {
    fprintf(stderr, "renderer: failed to create CUDA GL textures\n");
    destroy_cuda_textures(core);
    return -1;
  }

  glBindTexture(GL_TEXTURE_2D, core->cuda_y_texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, width, height, 0,
      GL_LUMINANCE, GL_UNSIGNED_BYTE, NULL);

  glBindTexture(GL_TEXTURE_2D, core->cuda_uv_texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE_ALPHA, uv_width, uv_height, 0,
      GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, NULL);

  core->cuda_y = cuda_gl_texture_create(core->cuda,
      core->cuda_y_texture);
  core->cuda_uv = cuda_gl_texture_create(core->cuda,
      core->cuda_uv_texture);
  if (!core->cuda_y || !core->cuda_uv) {
    fprintf(stderr, "renderer: failed to register CUDA GL textures\n");
    destroy_cuda_textures(core);
    return -1;
  }

  core->cuda_y_width = width;
  core->cuda_y_height = height;
  core->cuda_uv_width = uv_width;
  core->cuda_uv_height = uv_height;
  return 0;
}

static int ensure_staging(struct RenderCore *core, size_t size)
{
  uint8_t *staging;

  if (core->staging_size >= size)
    return 0;
  staging = realloc(core->staging, size);
  if (!staging) {
    fprintf(stderr, "renderer: out of memory for staging buffer\n");
    return -1;
  }
  core->staging = staging;
  core->staging_size = size;
  return 0;
}

static int upload_cpu_plane(struct RenderCore *core, GLuint texture,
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

  if (core->has_unpack_subimage) {
    glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, row_length);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, format,
        GL_UNSIGNED_BYTE, data);
    glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 0);
    return 0;
  }

  if (ensure_staging(core, (size_t)width * height * row_bytes) != 0)
    return -1;
  for (int y = 0; y < height; y++) {
    memcpy(core->staging + (size_t)y * width * row_bytes,
        data + (size_t)y * linesize, (size_t)width * row_bytes);
  }
  glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, format,
      GL_UNSIGNED_BYTE, core->staging);
  return 0;
}

static int prepare_cpu(struct RenderCore *core,
    const struct VideoFrame *frame)
{
  if (!core || !frame || frame->kind != VIDEO_FRAME_CPU_NV12 ||
      frame->width <= 0 || frame->height <= 0 ||
      !frame->u.cpu.data[0] || !frame->u.cpu.data[1] ||
      frame->u.cpu.linesize[0] <= 0 || frame->u.cpu.linesize[1] <= 0) {
    fprintf(stderr, "renderer: invalid CPU NV12 frame\n");
    return -1;
  }
  if (ensure_current(core) != 0) {
    fprintf(stderr, "renderer: no current EGL context for CPU frame\n");
    return -1;
  }

  if (ensure_cpu_textures(core, frame->width, frame->height) != 0)
    return -1;

  clear_dmabuf(core);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  if (upload_cpu_plane(core, core->y_texture,
          frame->width, frame->height, GL_LUMINANCE,
          frame->u.cpu.data[0], frame->u.cpu.linesize[0], 1) != 0)
    return -1;
  if (upload_cpu_plane(core, core->uv_texture,
          frame->width / 2, frame->height / 2, GL_LUMINANCE_ALPHA,
          frame->u.cpu.data[1], frame->u.cpu.linesize[1], 2) != 0)
    return -1;
  return 0;
}

static int prepare_cuda(struct RenderCore *core,
    const struct VideoFrame *frame)
{
  int rc;

  if (!core || !frame || frame->kind != VIDEO_FRAME_CUDA ||
      frame->width <= 0 || frame->height <= 0 ||
      (frame->width % 2) != 0 || (frame->height % 2) != 0 ||
      !frame->u.cuda.data[0] || !frame->u.cuda.data[1] ||
      frame->u.cuda.linesize[0] <= 0 || frame->u.cuda.linesize[1] <= 0 ||
      !frame->u.cuda.cuda_context) {
    fprintf(stderr, "renderer: invalid CUDA NV12 frame\n");
    return -1;
  }
  if (!core->cuda) {
    fprintf(stderr, "renderer: CUDA-GL interop is unavailable\n");
    return -1;
  }
  if (ensure_current(core) != 0) {
    fprintf(stderr, "renderer: no current EGL context for CUDA frame\n");
    return -1;
  }
  if (cuda_gl_push_context(core->cuda,
          frame->u.cuda.cuda_context) != 0) {
    fprintf(stderr, "renderer: failed to enter CUDA context\n");
    return -1;
  }

  rc = ensure_cuda_textures(core, frame);
  if (rc == 0) {
    rc = cuda_gl_copy_texture(core->cuda, core->cuda_y,
        (const void *)(uintptr_t)frame->u.cuda.data[0],
        frame->u.cuda.linesize[0], frame->width, frame->height);
    if (rc == 0)
      rc = cuda_gl_copy_texture(core->cuda, core->cuda_uv,
          (const void *)(uintptr_t)frame->u.cuda.data[1],
          frame->u.cuda.linesize[1], frame->width, frame->height / 2);
  }
  cuda_gl_pop_context(core->cuda);
  if (rc != 0) {
    fprintf(stderr, "renderer: CUDA-GL texture copy failed\n");
    return -1;
  }

  clear_dmabuf(core);
  return 0;
}

int render_core_prepare_frame(struct RenderCore *core,
    const struct VideoFrame *frame)
{
  int rc;

  if (!core || !frame) {
    fprintf(stderr, "renderer: invalid prepare arguments\n");
    return -1;
  }
  if (core->frame_prepared)
    render_core_clear_frame(core);

  if (frame->kind == VIDEO_FRAME_DMABUF)
    rc = prepare_dmabuf(core, frame);
  else if (frame->kind == VIDEO_FRAME_CPU_NV12)
    rc = prepare_cpu(core, frame);
  else if (frame->kind == VIDEO_FRAME_CUDA)
    rc = prepare_cuda(core, frame);
  else {
    fprintf(stderr, "renderer: unsupported frame kind %d\n", frame->kind);
    return -1;
  }
  if (rc != 0)
    return -1;
  core->frame_prepared = 1;
  core->prepared_kind = frame->kind;
  return 0;
}

void render_core_clear_frame(struct RenderCore *core)
{
  if (!core)
    return;
  clear_dmabuf(core);
  core->frame_prepared = 0;
}

static int draw_prepared_dmabuf(struct RenderCore *core,
    struct OutputSurface *surface, struct CoreOutput *co)
{
  struct CoverTransform transform;
  double surface_aspect;
  GLenum gl_error;

  if (!core->current_texture) {
    fprintf(stderr, "renderer: no prepared DMA-BUF texture\n");
    return -1;
  }
  surface_aspect = (double)co->width / (double)co->height;
  cover_compute(output_surface_aspect(surface), surface_aspect, &transform);

  glViewport(0, 0, co->width, co->height);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);

  glUseProgram(core->dma_program);
  glUniform2f(core->u_dma_uv_scale, transform.scale_x,
      transform.scale_y);
  glUniform2f(core->u_dma_uv_offset, transform.offset_x,
      transform.offset_y);
  glUniform1i(core->u_dma_tex, 0);

  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, core->current_texture);

  glBindBuffer(GL_ARRAY_BUFFER, core->vbo);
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
    return -1;
  }
  return 0;
}

static int draw_yuv_textures(struct RenderCore *core,
    struct OutputSurface *surface, struct CoreOutput *co,
    const struct VideoFrame *frame, GLuint y_texture, GLuint uv_texture)
{
  struct CoverTransform transform;
  float matrix[9];
  float offset[3];
  double surface_aspect;
  GLenum gl_error;

  if (!y_texture || !uv_texture) {
    fprintf(stderr, "renderer: no prepared YUV textures\n");
    return -1;
  }
  surface_aspect = (double)co->width / (double)co->height;
  cover_compute(output_surface_aspect(surface), surface_aspect, &transform);
  yuv_compute_matrix(frame->colorspace, frame->color_range, matrix, offset);

  glViewport(0, 0, co->width, co->height);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);

  glUseProgram(core->cpu_program);
  glUniform2f(core->u_cpu_uv_scale, transform.scale_x, transform.scale_y);
  glUniform2f(core->u_cpu_uv_offset, transform.offset_x, transform.offset_y);
  glUniform1i(core->u_cpu_y, 0);
  glUniform1i(core->u_cpu_uv, 1);
  glUniformMatrix3fv(core->u_cpu_matrix, 1, GL_TRUE, matrix);
  glUniform3fv(core->u_cpu_offset, 1, offset);

  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, y_texture);
  glActiveTexture(GL_TEXTURE1);
  glBindTexture(GL_TEXTURE_2D, uv_texture);

  glBindBuffer(GL_ARRAY_BUFFER, core->vbo);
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

int render_core_draw(struct RenderCore *core, struct OutputSurface *surface,
    const struct VideoFrame *frame)
{
  struct CoreOutput *co;
  int width;
  int height;

  if (!core || !surface || !frame) {
    fprintf(stderr, "renderer: invalid draw arguments\n");
    return -1;
  }
  if (!core->frame_prepared || core->prepared_kind != frame->kind) {
    fprintf(stderr, "renderer: frame has not been prepared\n");
    return -1;
  }
  co = find_output(core, surface);
  if (!co) {
    fprintf(stderr, "renderer: output surface is not attached\n");
    return -1;
  }
  width = output_surface_pixel_width(surface);
  height = output_surface_pixel_height(surface);
  if (width <= 0 || height <= 0) {
    fprintf(stderr, "renderer: invalid output surface dimensions\n");
    return -1;
  }
  if (width != co->width || height != co->height) {
    if (render_core_resize_output(core, surface, width, height) != 0)
      return -1;
  }
  if (!eglMakeCurrent(core->display, co->egl_surface, co->egl_surface,
          core->context)) {
    fprintf(stderr, "renderer: eglMakeCurrent failed: 0x%x\n",
        eglGetError());
    return -1;
  }
  if (core->prepared_kind == VIDEO_FRAME_DMABUF)
    return draw_prepared_dmabuf(core, surface, co);
  if (core->prepared_kind == VIDEO_FRAME_CPU_NV12)
    return draw_yuv_textures(core, surface, co, frame, core->y_texture,
        core->uv_texture);
  if (core->prepared_kind == VIDEO_FRAME_CUDA)
    return draw_yuv_textures(core, surface, co, frame,
        core->cuda_y_texture, core->cuda_uv_texture);
  fprintf(stderr, "renderer: unsupported prepared frame kind %d\n",
      core->prepared_kind);
  return -1;
}

int render_core_present(struct RenderCore *core,
    struct OutputSurface *surface)
{
  struct CoreOutput *co;

  if (!core || !surface) {
    fprintf(stderr, "renderer: invalid present arguments\n");
    return -1;
  }
  co = find_output(core, surface);
  if (!co || co->egl_surface == EGL_NO_SURFACE) {
    fprintf(stderr, "renderer: invalid present state\n");
    return -1;
  }
  if (!eglSwapBuffers(core->display, co->egl_surface)) {
    fprintf(stderr, "renderer: eglSwapBuffers failed: 0x%x\n",
        eglGetError());
    return -1;
  }
  if (wl_display_flush(core->wl_display) < 0 && errno != EAGAIN) {
    fprintf(stderr, "renderer: wl_display_flush failed: %s\n",
        strerror(errno));
    return -1;
  }
  return 0;
}

int render_core_gpu_info(struct RenderCore *core, enum GpuKind *kind,
    char *render_node, size_t render_node_size)
{
  if (!core || !kind) {
    fprintf(stderr, "renderer: invalid GPU info arguments\n");
    return -1;
  }
  *kind = core->gpu_kind;
  if (render_node && render_node_size > 0)
    snprintf(render_node, render_node_size, "%s", core->render_node);
  return 0;
}

void render_core_destroy(struct RenderCore *core)
{
  struct CoreOutput *co;
  struct CoreOutput *tmp;
  int have_current;

  if (!core)
    return;

  if (core->display != EGL_NO_DISPLAY && core->context != EGL_NO_CONTEXT) {
    have_current = ensure_current(core) == 0;
    if (have_current) {
      clear_dmabuf(core);
      if (core->cuda_y || core->cuda_uv) {
        if (core->cuda && core->cuda_context &&
            cuda_gl_push_context(core->cuda, core->cuda_context) == 0) {
          destroy_cuda_textures(core);
          cuda_gl_pop_context(core->cuda);
        } else {
          fprintf(stderr,
              "renderer: failed to enter CUDA context for texture cleanup\n");
        }
      }
      if (core->y_texture)
        glDeleteTextures(1, &core->y_texture);
      if (core->uv_texture)
        glDeleteTextures(1, &core->uv_texture);
      core->y_texture = 0;
      core->uv_texture = 0;
      if (core->vbo)
        glDeleteBuffers(1, &core->vbo);
      if (core->dma_program)
        glDeleteProgram(core->dma_program);
      if (core->cpu_program)
        glDeleteProgram(core->cpu_program);
      core->vbo = 0;
      core->dma_program = 0;
      core->cpu_program = 0;
    } else {
      if (core->current_image != EGL_NO_IMAGE_KHR &&
          core->destroy_image)
        core->destroy_image(core->display, core->current_image);
      core->current_image = EGL_NO_IMAGE_KHR;
      core->current_texture = 0;
      fprintf(stderr,
          "renderer: failed to make EGL context current for cleanup\n");
    }
    eglMakeCurrent(core->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
        EGL_NO_CONTEXT);
  }

  wl_list_for_each_safe(co, tmp, &core->outputs, link) {
    wl_list_remove(&co->link);
    if (core->display != EGL_NO_DISPLAY &&
        co->egl_surface != EGL_NO_SURFACE)
      eglDestroySurface(core->display, co->egl_surface);
    if (co->egl_window)
      wl_egl_window_destroy(co->egl_window);
    free(co);
  }

  if (core->display != EGL_NO_DISPLAY) {
    if (core->context != EGL_NO_CONTEXT)
      eglDestroyContext(core->display, core->context);
    eglTerminate(core->display);
  }
  if (core->cuda) {
    cuda_gl_destroy(core->cuda);
    core->cuda = NULL;
  }
  free(core->staging);
  free(core);
}
