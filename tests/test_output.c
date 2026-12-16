#include "output.h"
#include <assert.h>
#include <stdint.h>

int main(void)
{
  struct OutputVertor v;
  assert(output_vertor_init(&v) == 0);

  struct wl_output *fake = (struct wl_output *)(uintptr_t)1;
  assert(output_add(&v, fake) == 0);
  assert(v.count == 1);

  struct Output *out;
  out = wl_container_of(v.output_list.next, out, link);
  assert(out->output == fake);
  assert(out->name == NULL);
  assert(out->width == 0);
  assert(out->height == 0);
  assert(out->global_name == 0);
  assert(out->scale == 0);

  assert(output_remove(&v, fake) == 0);
  assert(v.count == 0);
  assert(output_remove(&v, fake) == -1);

  assert(output_add(&v, fake) == 0);
  output_vertor_destory(&v);
  assert(v.count == 0);

  return 0;
}
