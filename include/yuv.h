#ifndef _YUV_H
#define _YUV_H

#include "video.h"

void yuv_compute_matrix(enum VideoColorSpace colorspace,
    enum VideoColorRange range, float matrix[9], float offset[3]);

#endif
