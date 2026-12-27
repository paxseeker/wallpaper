#include "yuv.h"
#include <stdio.h>

static int near_value(float a, float b)
{
  float d = a - b;

  if (d < 0.0f)
    d = -d;
  return d < 0.002f;
}

static void apply(const float matrix[9], const float offset[3],
    float y, float u, float v, float rgb[3])
{
  float in[3] = { y, u, v };
  int r;

  for (r = 0; r < 3; r++) {
    rgb[r] = offset[r] + matrix[r * 3] * in[0] +
        matrix[r * 3 + 1] * in[1] + matrix[r * 3 + 2] * in[2];
  }
}

int main(void)
{
  float m[9];
  float o[3];
  float rgb[3];

  yuv_compute_matrix(VIDEO_COLOR_SPACE_BT709, VIDEO_COLOR_RANGE_LIMITED,
      m, o);
  apply(m, o, 16.0f / 255.0f, 128.0f / 255.0f, 128.0f / 255.0f, rgb);
  if (!near_value(rgb[0], 0.0f) || !near_value(rgb[1], 0.0f) ||
      !near_value(rgb[2], 0.0f)) {
    fprintf(stderr, "limited black failed: %f %f %f\n",
        rgb[0], rgb[1], rgb[2]);
    return 1;
  }

  apply(m, o, 235.0f / 255.0f, 128.0f / 255.0f, 128.0f / 255.0f, rgb);
  if (!near_value(rgb[0], 1.0f) || !near_value(rgb[1], 1.0f) ||
      !near_value(rgb[2], 1.0f)) {
    fprintf(stderr, "limited white failed: %f %f %f\n",
        rgb[0], rgb[1], rgb[2]);
    return 1;
  }

  yuv_compute_matrix(VIDEO_COLOR_SPACE_BT601, VIDEO_COLOR_RANGE_FULL, m, o);
  apply(m, o, 0.0f, 128.0f / 255.0f, 128.0f / 255.0f, rgb);
  if (!near_value(rgb[0], 0.0f) || !near_value(rgb[1], 0.0f) ||
      !near_value(rgb[2], 0.0f)) {
    fprintf(stderr, "full black failed: %f %f %f\n",
        rgb[0], rgb[1], rgb[2]);
    return 1;
  }
  apply(m, o, 1.0f, 128.0f / 255.0f, 128.0f / 255.0f, rgb);
  if (!near_value(rgb[0], 1.0f) || !near_value(rgb[1], 1.0f) ||
      !near_value(rgb[2], 1.0f)) {
    fprintf(stderr, "full white failed: %f %f %f\n",
        rgb[0], rgb[1], rgb[2]);
    return 1;
  }

  {
    float m601[9];
    float m709[9];
    float o601[3];
    float o709[3];

    yuv_compute_matrix(VIDEO_COLOR_SPACE_BT601, VIDEO_COLOR_RANGE_LIMITED,
        m601, o601);
    yuv_compute_matrix(VIDEO_COLOR_SPACE_BT709, VIDEO_COLOR_RANGE_LIMITED,
        m709, o709);
    if (near_value(m601[2], m709[2]) || near_value(m601[7], m709[7])) {
      fprintf(stderr, "BT.601 and BT.709 matrices should differ\n");
      return 1;
    }
  }

  printf("yuv tests passed\n");
  return 0;
}
