#ifndef _CUDA_GL_H
#define _CUDA_GL_H

struct CudaGl;
struct CudaGlTexture;

struct CudaGl *cuda_gl_create(void);
void cuda_gl_destroy(struct CudaGl *cuda);
int cuda_gl_push_context(struct CudaGl *cuda, void *context);
void cuda_gl_pop_context(struct CudaGl *cuda);
struct CudaGlTexture *cuda_gl_texture_create(struct CudaGl *cuda,
    unsigned int texture);
void cuda_gl_texture_destroy(struct CudaGl *cuda,
    struct CudaGlTexture *texture);
int cuda_gl_copy_texture(struct CudaGl *cuda, struct CudaGlTexture *texture,
    const void *data, int pitch, int row_bytes, int height);

#endif
