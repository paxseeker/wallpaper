#ifndef YUV_H
#define YUV_H

#include "video.h"

void yuv_color_matrix(enum VideoColorSpace space, float matrix[9]);
void yuv_color_offset(enum VideoColorRange range, float offset[3]);

#endif
