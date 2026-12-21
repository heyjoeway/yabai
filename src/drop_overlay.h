#ifndef DROP_OVERLAY_H
#define DROP_OVERLAY_H

//
// NOTE: on-screen drop zones and the "aero snap" preview shown while a window is dragged.
// All drawing and animation happens on a private queue with its own window-server connection;
// these calls only hand it a copy of the state and return.
//
#define DROP_OVERLAY_MAX_ZONES 128

struct drop_overlay_anchor
{
    uint32_t rel_wid;   // overlay windows are ordered just below this window (the dragged one)
    int level;
    int sub_level;
    struct rgba_color color;
};

void drop_overlay_set_zones(CGRect *rects, int count, struct drop_overlay_anchor anchor);
void drop_overlay_hide_zones(void);
void drop_overlay_set_hover(int index);
void drop_overlay_set_snap(CGRect rect, struct drop_overlay_anchor anchor);
void drop_overlay_hide_snap(void);
void drop_overlay_prewarm(int count);

#endif
