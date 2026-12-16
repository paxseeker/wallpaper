#ifndef _COVER_H
#define _COVER_H

struct CoverTransform {
  float scale_x;
  float scale_y;
  float offset_x;
  float offset_y;
};

void cover_compute(double video_aspect, double surface_aspect,
    struct CoverTransform *out);

#endif
