#include "yuv.h"
#include <assert.h>
#include <math.h>

static int close_enough(float a, float b)
{
  return fabsf(a - b) < 0.0001f;
}

int main(void)
{
  float m[9];
  float o[3];

  yuv_color_matrix(VIDEO_COLOR_SPACE_BT601, m);
  assert(close_enough(m[0], 1.0f));
  assert(close_enough(m[2], 1.402f));
  assert(close_enough(m[4], -0.344136f));
  assert(close_enough(m[5], -0.714136f));
  assert(close_enough(m[7], 1.772f));

  yuv_color_matrix(VIDEO_COLOR_SPACE_BT709, m);
  assert(close_enough(m[0], 1.0f));
  assert(close_enough(m[2], 1.5748f));
  assert(close_enough(m[7], 1.8556f));

  yuv_color_offset(VIDEO_COLOR_RANGE_LIMITED, o);
  assert(close_enough(o[0], 16.0f / 255.0f));
  assert(close_enough(o[1], 0.5f));
  assert(close_enough(o[2], 0.5f));

  yuv_color_offset(VIDEO_COLOR_RANGE_FULL, o);
  assert(close_enough(o[0], 0.0f));
  assert(close_enough(o[1], 0.5f));
  assert(close_enough(o[2], 0.5f));

  return 0;
}
