#include "yuv.h"

void yuv_compute_matrix(enum VideoColorSpace colorspace,
    enum VideoColorRange range, float matrix[9], float offset[3])
{
  static const float bt601[9] = {
    1.0f, 0.0f, 1.402f,
    1.0f, -0.344136f, -0.714136f,
    1.0f, 1.772f, 0.0f
  };
  static const float bt709[9] = {
    1.0f, 0.0f, 1.5748f,
    1.0f, -0.1873f, -0.4681f,
    1.0f, 1.8556f, 0.0f
  };
  const float *m = colorspace == VIDEO_COLOR_SPACE_BT601 ? bt601 : bt709;
  float y_scale = range == VIDEO_COLOR_RANGE_LIMITED ? 255.0f / 219.0f : 1.0f;
  float uv_scale = range == VIDEO_COLOR_RANGE_LIMITED ? 255.0f / 224.0f : 1.0f;
  float y_offset = range == VIDEO_COLOR_RANGE_LIMITED ? -16.0f / 219.0f : 0.0f;
  float uv_offset = range == VIDEO_COLOR_RANGE_LIMITED
      ? -128.0f / 224.0f : -128.0f / 255.0f;
  int r;

  for (r = 0; r < 3; r++) {
    matrix[r * 3] = m[r * 3] * y_scale;
    matrix[r * 3 + 1] = m[r * 3 + 1] * uv_scale;
    matrix[r * 3 + 2] = m[r * 3 + 2] * uv_scale;
    offset[r] = m[r * 3] * y_offset +
        m[r * 3 + 1] * uv_offset +
        m[r * 3 + 2] * uv_offset;
  }
}
