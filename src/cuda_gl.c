#include "cuda_gl.h"

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int CUresult;
typedef struct CUctx_st *CUcontext;
typedef struct CUarray_st *CUarray;
typedef struct CUgraphicsResource_st *CUgraphicsResource;
typedef unsigned long long CUdeviceptr;
typedef int CUmemorytype;

#define CUDA_SUCCESS 0
#define CU_MEMORYTYPE_DEVICE 0x02
#define CU_MEMORYTYPE_ARRAY 0x03
#define CUDA_GL_TEXTURE_2D 0x0DE1

typedef struct {
  size_t srcXInBytes;
  size_t srcY;
  CUmemorytype srcMemoryType;
  const void *srcHost;
  CUdeviceptr srcDevice;
  CUarray srcArray;
  size_t srcPitch;
  size_t dstXInBytes;
  size_t dstY;
  CUmemorytype dstMemoryType;
  void *dstHost;
  CUdeviceptr dstDevice;
  CUarray dstArray;
  size_t dstPitch;
  size_t WidthInBytes;
  size_t Height;
} CUDA_MEMCPY2D;

struct CudaGlApi {
  CUresult (*ctx_push)(CUcontext);
  CUresult (*ctx_pop)(CUcontext *);
  CUresult (*gl_register_image)(CUgraphicsResource *, unsigned int,
      unsigned int, unsigned int);
  CUresult (*unregister_resource)(CUgraphicsResource);
  CUresult (*map_resources)(unsigned int, CUgraphicsResource *, void *);
  CUresult (*unmap_resources)(unsigned int, CUgraphicsResource *, void *);
  CUresult (*get_mapped_array)(CUarray *, CUgraphicsResource,
      unsigned int, unsigned int);
  CUresult (*memcpy2d)(const CUDA_MEMCPY2D *);
};

struct CudaGl {
  void *lib;
  struct CudaGlApi api;
};

struct CudaGlTexture {
  CUgraphicsResource resource;
};

static int load_api(struct CudaGl *cuda)
{
  static const char *paths[] = {
    "libcuda.so.1",
    "/run/opengl-driver/lib/libcuda.so.1",
    "/usr/lib/x86_64-linux-gnu/libcuda.so.1",
    "/usr/lib64/libcuda.so.1"
  };
  size_t i;

  for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
    cuda->lib = dlopen(paths[i], RTLD_NOW | RTLD_LOCAL);
    if (cuda->lib)
      break;
  }
  if (!cuda->lib) {
    const char *error = dlerror();

    fprintf(stderr, "cuda_gl: failed to load libcuda: %s\n",
        error ? error : "unknown error");
    return -1;
  }

#define LOAD_SYMBOL(name, field) \
  do { \
    void *symbol = dlsym(cuda->lib, (name)); \
    if (!symbol) { \
      fprintf(stderr, "cuda_gl: missing CUDA symbol %s\n", (name)); \
      dlclose(cuda->lib); \
      cuda->lib = NULL; \
      return -1; \
    } \
    memcpy(&cuda->api.field, &symbol, sizeof(symbol)); \
  } while (0)

  LOAD_SYMBOL("cuCtxPushCurrent", ctx_push);
  LOAD_SYMBOL("cuCtxPopCurrent", ctx_pop);
  LOAD_SYMBOL("cuGraphicsGLRegisterImage", gl_register_image);
  LOAD_SYMBOL("cuGraphicsUnregisterResource", unregister_resource);
  LOAD_SYMBOL("cuGraphicsMapResources", map_resources);
  LOAD_SYMBOL("cuGraphicsUnmapResources", unmap_resources);
  LOAD_SYMBOL("cuGraphicsSubResourceGetMappedArray", get_mapped_array);
  LOAD_SYMBOL("cuMemcpy2D_v2", memcpy2d);

#undef LOAD_SYMBOL

  return 0;
}

struct CudaGl *cuda_gl_create(void)
{
  struct CudaGl *cuda = calloc(1, sizeof(*cuda));

  if (!cuda) {
    fprintf(stderr, "cuda_gl: out of memory\n");
    return NULL;
  }
  if (load_api(cuda) != 0) {
    free(cuda);
    return NULL;
  }
  return cuda;
}

void cuda_gl_destroy(struct CudaGl *cuda)
{
  if (!cuda)
    return;
  if (cuda->lib)
    dlclose(cuda->lib);
  free(cuda);
}

int cuda_gl_push_context(struct CudaGl *cuda, void *context)
{
  CUresult result;

  if (!cuda || !cuda->lib || !context)
    return -1;
  result = cuda->api.ctx_push((CUcontext)context);
  if (result != CUDA_SUCCESS) {
    fprintf(stderr, "cuda_gl: cuCtxPushCurrent failed: %d\n", result);
    return -1;
  }
  return 0;
}

void cuda_gl_pop_context(struct CudaGl *cuda)
{
  CUcontext popped = NULL;
  CUresult result;

  if (!cuda || !cuda->lib)
    return;
  result = cuda->api.ctx_pop(&popped);
  if (result != CUDA_SUCCESS)
    fprintf(stderr, "cuda_gl: cuCtxPopCurrent failed: %d\n", result);
}

struct CudaGlTexture *cuda_gl_texture_create(struct CudaGl *cuda,
    unsigned int texture)
{
  struct CudaGlTexture *result;
  CUresult status;

  if (!cuda || !cuda->lib || !texture)
    return NULL;

  result = calloc(1, sizeof(*result));
  if (!result) {
    fprintf(stderr, "cuda_gl: out of memory\n");
    return NULL;
  }
  status = cuda->api.gl_register_image(&result->resource, texture,
      CUDA_GL_TEXTURE_2D, 0);
  if (status != CUDA_SUCCESS) {
    fprintf(stderr, "cuda_gl: cuGraphicsGLRegisterImage failed: %d\n",
        status);
    free(result);
    return NULL;
  }
  return result;
}

void cuda_gl_texture_destroy(struct CudaGl *cuda,
    struct CudaGlTexture *texture)
{
  CUresult status;

  if (!cuda || !cuda->lib || !texture)
    return;
  if (texture->resource) {
    status = cuda->api.unregister_resource(texture->resource);
    if (status != CUDA_SUCCESS)
      fprintf(stderr, "cuda_gl: cuGraphicsUnregisterResource failed: %d\n",
          status);
  }
  free(texture);
}

int cuda_gl_copy_texture(struct CudaGl *cuda, struct CudaGlTexture *texture,
    const void *data, int pitch, int row_bytes, int height)
{
  CUgraphicsResource resource;
  CUarray array = NULL;
  CUDA_MEMCPY2D copy;
  CUresult status;
  CUresult unmap_status;

  if (!cuda || !cuda->lib || !texture || !texture->resource ||
      !data || pitch <= 0 || row_bytes <= 0 || height <= 0 ||
      pitch < row_bytes) {
    fprintf(stderr, "cuda_gl: invalid CUDA texture copy arguments\n");
    return -1;
  }

  resource = texture->resource;
  status = cuda->api.map_resources(1, &resource, NULL);
  if (status != CUDA_SUCCESS) {
    fprintf(stderr, "cuda_gl: cuGraphicsMapResources failed: %d\n", status);
    return -1;
  }

  status = cuda->api.get_mapped_array(&array, resource, 0, 0);
  if (status == CUDA_SUCCESS && !array) {
    fprintf(stderr, "cuda_gl: mapped array is NULL\n");
    status = -1;
  }
  if (status == CUDA_SUCCESS) {
    memset(&copy, 0, sizeof(copy));
    copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    copy.srcDevice = (CUdeviceptr)(uintptr_t)data;
    copy.srcPitch = (size_t)pitch;
    copy.dstMemoryType = CU_MEMORYTYPE_ARRAY;
    copy.dstArray = array;
    copy.WidthInBytes = (size_t)row_bytes;
    copy.Height = (size_t)height;
    status = cuda->api.memcpy2d(&copy);
    if (status != CUDA_SUCCESS)
      fprintf(stderr, "cuda_gl: cuMemcpy2D_v2 failed: %d\n", status);
  } else if (status != -1) {
    fprintf(stderr,
        "cuda_gl: cuGraphicsSubResourceGetMappedArray failed: %d\n", status);
  }

  unmap_status = cuda->api.unmap_resources(1, &resource, NULL);
  if (unmap_status != CUDA_SUCCESS) {
    fprintf(stderr, "cuda_gl: cuGraphicsUnmapResources failed: %d\n",
        unmap_status);
    return -1;
  }
  return status == CUDA_SUCCESS ? 0 : -1;
}
