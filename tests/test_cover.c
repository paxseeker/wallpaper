#include "cover.h"
#include <assert.h>
#include <stdio.h>

static int near_value(float a, float b)
{
  float d = a - b;
  if (d < 0.0f) d = -d;
  return d < 0.0001f;
}

int main(void)
{
  struct CoverTransform t;

  cover_compute(16.0 / 9.0, 16.0 / 9.0, &t);
  assert(near_value(t.scale_x, 1.0f));
  assert(near_value(t.scale_y, 1.0f));
  assert(near_value(t.offset_x, 0.0f));
  assert(near_value(t.offset_y, 0.0f));

  cover_compute(16.0 / 9.0, 4.0 / 3.0, &t);
  assert(near_value(t.scale_x, 0.75f));
  assert(near_value(t.scale_y, 1.0f));
  assert(near_value(t.offset_x, 0.125f));
  assert(near_value(t.offset_y, 0.0f));

  cover_compute(4.0 / 3.0, 16.0 / 9.0, &t);
  assert(near_value(t.scale_x, 1.0f));
  assert(near_value(t.scale_y, 0.75f));
  assert(near_value(t.offset_x, 0.0f));
  assert(near_value(t.offset_y, 0.125f));

  cover_compute(0.0, 16.0 / 9.0, &t);
  assert(near_value(t.scale_x, 1.0f));
  assert(near_value(t.scale_y, 1.0f));
  assert(near_value(t.offset_x, 0.0f));
  assert(near_value(t.offset_y, 0.0f));

  printf("cover tests passed\n");
  return 0;
}
