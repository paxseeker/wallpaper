#include "cover.h"

void cover_compute(double video_aspect, double surface_aspect,
    struct CoverTransform *out)
{
  if (!out) return;

  out->scale_x = 1.0f;
  out->scale_y = 1.0f;
  out->offset_x = 0.0f;
  out->offset_y = 0.0f;

  if (video_aspect <= 0.0 || surface_aspect <= 0.0)
    return;

  if (video_aspect > surface_aspect) {
    float sx = (float)(surface_aspect / video_aspect);
    out->scale_x = sx;
    out->offset_x = (1.0f - sx) * 0.5f;
  } else if (video_aspect < surface_aspect) {
    float sy = (float)(video_aspect / surface_aspect);
    out->scale_y = sy;
    out->offset_y = (1.0f - sy) * 0.5f;
  }
}
