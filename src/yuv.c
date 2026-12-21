#include "yuv.h"

void yuv_color_matrix(enum VideoColorSpace space, float matrix[9])
{
  if (space == VIDEO_COLOR_SPACE_BT709) {
    const float kr = 0.2126f;
    const float kb = 0.0722f;
    const float kg = 1.0f - kr - kb;
    const float rv = 2.0f * (1.0f - kr);
    const float bu = 2.0f * (1.0f - kb);
    const float gu = bu * kb / kg;
    const float gv = rv * kr / kg;

    matrix[0] = 1.0f;
    matrix[1] = 0.0f;
    matrix[2] = rv;
    matrix[3] = 1.0f;
    matrix[4] = -gu;
    matrix[5] = -gv;
    matrix[6] = 1.0f;
    matrix[7] = bu;
    matrix[8] = 0.0f;
    return;
  }

  matrix[0] = 1.0f;
  matrix[1] = 0.0f;
  matrix[2] = 1.402f;
  matrix[3] = 1.0f;
  matrix[4] = -0.344136f;
  matrix[5] = -0.714136f;
  matrix[6] = 1.0f;
  matrix[7] = 1.772f;
  matrix[8] = 0.0f;
}

void yuv_color_offset(enum VideoColorRange range, float offset[3])
{
  if (range == VIDEO_COLOR_RANGE_FULL) {
    offset[0] = 0.0f;
    offset[1] = 0.5f;
    offset[2] = 0.5f;
    return;
  }

  offset[0] = 16.0f / 255.0f;
  offset[1] = 0.5f;
  offset[2] = 0.5f;
}
