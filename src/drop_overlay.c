//
// NOTE: drop zones are small rounded rectangles, each in its own overlay window: white at 20%
// while idle, the insert_feedback_color when the cursor is over one. The zones fade in and out
// together (window alpha); a zone's highlight is a color crossfade (it is redrawn while it
// changes). The snap preview is one window that animates its frame and alpha.
//
// Everything below runs on g_drop_overlay.queue only.
//

#define DROP_OVERLAY_FADE_IN    0.25f
#define DROP_OVERLAY_FADE_OUT   0.10f
#define DROP_OVERLAY_HOVER_IN   0.12f
#define DROP_OVERLAY_HOVER_OUT  0.10f
#define DROP_OVERLAY_MOVE       0.25f
#define DROP_OVERLAY_RADIUS     12.0f
#define DROP_OVERLAY_IDLE_ALPHA 0.20f
#define DROP_OVERLAY_STROKE     2.0f
#define DROP_OVERLAY_SNAP_START 0.92f   // the preview grows in from this scale

struct drop_overlay_anim
{
    float from, to;
    uint64_t start;
    float duration;
};

struct drop_overlay_zone
{
    uint32_t wid;
    CGContextRef context;
    CGRect rect;
    struct drop_overlay_anim hover;
    float drawn_hover;
};

static struct
{
    dispatch_queue_t queue;
    dispatch_source_t timer;
    bool timer_running;
    int cid;
    struct rgba_color color;

    struct drop_overlay_zone zones[DROP_OVERLAY_MAX_ZONES];
    int zone_count;     // zones in use (the first zone_count of the pool)
    int pool_count;     // windows created so far; kept (ordered out) for the next drag
    struct drop_overlay_anim visibility;
    float drawn_visibility;

    uint32_t snap_wid;
    CGContextRef snap_context;
    bool snap_active;
    CGRect snap_from, snap_to, snap_drawn;
    uint64_t snap_move_start;
    struct drop_overlay_anim snap_alpha;
    float snap_drawn_alpha;
} g_drop_overlay;

static inline float drop_overlay_ease_out_circ(float t)
{
    return sqrtf(1.0f - (t - 1.0f) * (t - 1.0f));
}

static inline float drop_overlay_progress(uint64_t start, float duration, uint64_t now)
{
    if (duration <= 0.0f) return 1.0f;
    float t = (float) (now - start) / (float) read_os_freq() / duration;
    return t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
}

static inline float drop_overlay_anim_value(struct drop_overlay_anim *a, uint64_t now)
{
    float t = drop_overlay_progress(a->start, a->duration, now);
    return a->from + (a->to - a->from) * drop_overlay_ease_out_circ(t);
}

static inline bool drop_overlay_anim_done(struct drop_overlay_anim *a, uint64_t now)
{
    return drop_overlay_progress(a->start, a->duration, now) >= 1.0f;
}

static inline void drop_overlay_anim_to(struct drop_overlay_anim *a, float to, float duration, uint64_t now)
{
    if (a->to == to) return; // already there or on its way
    float current = drop_overlay_anim_value(a, now);
    *a = (struct drop_overlay_anim) { current, to, now, duration };
}

static inline CGRect drop_overlay_rect_lerp(CGRect a, CGRect b, float t)
{
    return (CGRect) {
        { a.origin.x + (b.origin.x - a.origin.x) * t, a.origin.y + (b.origin.y - a.origin.y) * t },
        { a.size.width + (b.size.width - a.size.width) * t, a.size.height + (b.size.height - a.size.height) * t }
    };
}

static uint32_t drop_overlay_window_create(CGRect frame, const struct drop_overlay_anchor *anchor, CGContextRef *context)
{
    CFTypeRef region;
    CGSNewRegionWithRect(&frame, &region);
    CFTypeRef empty = CGRegionCreateEmptyRegion();

    uint32_t wid = 0;
    uint64_t tags = (1ULL << 1) | (1ULL << 9);
    SLSNewWindowWithOpaqueShapeAndContext(g_drop_overlay.cid, 2, region, empty, 13, &tags, 0, 0, 64, &wid, NULL);
    CFRelease(empty);
    CFRelease(region);
    if (!wid) return 0;

    sls_window_disable_shadow(wid);
    SLSSetWindowResolution(g_drop_overlay.cid, wid, 2.0f);
    SLSSetWindowOpacity(g_drop_overlay.cid, wid, 0);
    SLSSetWindowAlpha(g_drop_overlay.cid, wid, 0.0f);
    SLSSetWindowLevel(g_drop_overlay.cid, wid, anchor->level);
    SLSSetWindowSubLevel(g_drop_overlay.cid, wid, anchor->sub_level);
    *context = SLWindowContextCreate(g_drop_overlay.cid, wid, 0);
    SLSOrderWindow(g_drop_overlay.cid, wid, anchor->rel_wid ? -1 : 1, anchor->rel_wid);
    return wid;
}

//
// NOTE: creating windows makes the window server work hard enough to hitch a drag, so overlay
// windows are kept between drags and moved into place instead.
//
static void drop_overlay_window_place(uint32_t wid, CGRect frame, const struct drop_overlay_anchor *anchor)
{
    CFTypeRef region;
    CGSNewRegionWithRect(&frame, &region);
    SLSSetWindowShape(g_drop_overlay.cid, wid, 0.0f, 0.0f, region);
    CFRelease(region);
    SLSSetWindowAlpha(g_drop_overlay.cid, wid, 0.0f);
    SLSSetWindowLevel(g_drop_overlay.cid, wid, anchor->level);
    SLSSetWindowSubLevel(g_drop_overlay.cid, wid, anchor->sub_level);
    SLSOrderWindow(g_drop_overlay.cid, wid, anchor->rel_wid ? -1 : 1, anchor->rel_wid);
}

static void drop_overlay_draw_rounded(CGContextRef context, CGSize size, float r, float g, float b, float fill_alpha, float stroke_alpha)
{
    CGRect bounds = { {0, 0}, size };
    CGContextClearRect(context, bounds);

    CGRect rect = CGRectInset(bounds, 0.5f * DROP_OVERLAY_STROKE, 0.5f * DROP_OVERLAY_STROKE);
    if (rect.size.width <= 0 || rect.size.height <= 0) return;

    float radius = fminf(DROP_OVERLAY_RADIUS, 0.5f * fminf(rect.size.width, rect.size.height));
    CGPathRef path = CGPathCreateWithRoundedRect(rect, radius, radius, NULL);

    CGContextSetRGBFillColor(context, r, g, b, fill_alpha);
    CGContextAddPath(context, path);
    CGContextFillPath(context);

    if (stroke_alpha > 0.0f) {
        CGContextSetLineWidth(context, DROP_OVERLAY_STROKE);
        CGContextSetRGBStrokeColor(context, r, g, b, stroke_alpha);
        CGContextAddPath(context, path);
        CGContextStrokePath(context);
    }

    CGContextFlush(context);
    CGPathRelease(path);
}

static void drop_overlay_draw_zone(struct drop_overlay_zone *zone, float h)
{
    struct rgba_color c = g_drop_overlay.color;
    float r = 1.0f + (c.r - 1.0f) * h;
    float g = 1.0f + (c.g - 1.0f) * h;
    float b = 1.0f + (c.b - 1.0f) * h;
    float fill = DROP_OVERLAY_IDLE_ALPHA + (0.25f * c.a - DROP_OVERLAY_IDLE_ALPHA) * h;
    drop_overlay_draw_rounded(zone->context, zone->rect.size, r, g, b, fill, c.a * h);
    zone->drawn_hover = h;
}

static void drop_overlay_draw_snap(CGRect rect)
{
    CFTypeRef region;
    CGSNewRegionWithRect(&rect, &region);
    SLSSetWindowShape(g_drop_overlay.cid, g_drop_overlay.snap_wid, 0.0f, 0.0f, region);
    CFRelease(region);

    struct rgba_color c = g_drop_overlay.color;
    drop_overlay_draw_rounded(g_drop_overlay.snap_context, rect.size, c.r, c.g, c.b, 0.25f * c.a, c.a);
    g_drop_overlay.snap_drawn = rect;
}

static void drop_overlay_destroy_zones(void)
{
    for (int i = 0; i < g_drop_overlay.zone_count; ++i) {
        SLSSetWindowAlpha(g_drop_overlay.cid, g_drop_overlay.zones[i].wid, 0.0f);
        SLSOrderWindow(g_drop_overlay.cid, g_drop_overlay.zones[i].wid, 0, 0);
    }
    g_drop_overlay.zone_count = 0;
}

//
// NOTE: one animation frame. Returns true while anything is still animating.
//
static bool drop_overlay_tick(void)
{
    uint64_t now = read_os_timer();
    bool busy = false;

    SLSDisableUpdate(g_drop_overlay.cid);

    if (g_drop_overlay.zone_count) {
        float v = drop_overlay_anim_value(&g_drop_overlay.visibility, now);
        bool fading = !drop_overlay_anim_done(&g_drop_overlay.visibility, now);

        if (!fading && g_drop_overlay.visibility.to == 0.0f) {
            drop_overlay_destroy_zones();
        } else {
            busy |= fading;

            for (int i = 0; i < g_drop_overlay.zone_count; ++i) {
                struct drop_overlay_zone *zone = &g_drop_overlay.zones[i];
                float h = drop_overlay_anim_value(&zone->hover, now);
                if (fabsf(h - zone->drawn_hover) > 0.001f) drop_overlay_draw_zone(zone, h);
                busy |= !drop_overlay_anim_done(&zone->hover, now);
                if (v != g_drop_overlay.drawn_visibility) SLSSetWindowAlpha(g_drop_overlay.cid, zone->wid, v);
            }
            g_drop_overlay.drawn_visibility = v;
        }
    }

    if (g_drop_overlay.snap_active) {
        float a = drop_overlay_anim_value(&g_drop_overlay.snap_alpha, now);
        bool fading = !drop_overlay_anim_done(&g_drop_overlay.snap_alpha, now);

        if (!fading && g_drop_overlay.snap_alpha.to == 0.0f) {
            SLSSetWindowAlpha(g_drop_overlay.cid, g_drop_overlay.snap_wid, 0.0f);
            SLSOrderWindow(g_drop_overlay.cid, g_drop_overlay.snap_wid, 0, 0);
            g_drop_overlay.snap_active = false;
        } else {
            float t = drop_overlay_progress(g_drop_overlay.snap_move_start, DROP_OVERLAY_MOVE, now);
            CGRect rect = drop_overlay_rect_lerp(g_drop_overlay.snap_from, g_drop_overlay.snap_to, drop_overlay_ease_out_circ(t));
            rect = CGRectIntegral(rect);
            if (!CGRectEqualToRect(rect, g_drop_overlay.snap_drawn)) drop_overlay_draw_snap(rect);
            if (a != g_drop_overlay.snap_drawn_alpha) {
                SLSSetWindowAlpha(g_drop_overlay.cid, g_drop_overlay.snap_wid, a);
                g_drop_overlay.snap_drawn_alpha = a;
            }
            busy |= fading || t < 1.0f;
        }
    }

    SLSReenableUpdate(g_drop_overlay.cid);
    return busy;
}

static void drop_overlay_kick(void)
{
    if (!drop_overlay_tick()) return;
    if (!g_drop_overlay.timer_running) {
        g_drop_overlay.timer_running = true;
        dispatch_resume(g_drop_overlay.timer);
    }
}

static void drop_overlay_init_once(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        g_drop_overlay.queue = dispatch_queue_create("yabai.drop-overlay", DISPATCH_QUEUE_SERIAL);
        dispatch_set_target_queue(g_drop_overlay.queue, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
        SLSNewConnection(0, &g_drop_overlay.cid);

        g_drop_overlay.timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, g_drop_overlay.queue);
        dispatch_source_set_timer(g_drop_overlay.timer, DISPATCH_TIME_NOW, NSEC_PER_SEC / 120, NSEC_PER_MSEC);
        dispatch_source_set_event_handler(g_drop_overlay.timer, ^{
            if (!drop_overlay_tick() && g_drop_overlay.timer_running) {
                g_drop_overlay.timer_running = false;
                dispatch_suspend(g_drop_overlay.timer);
            }
        });
    });
}

void drop_overlay_set_zones(CGRect *rects, int count, struct drop_overlay_anchor anchor)
{
    drop_overlay_init_once();
    if (count > DROP_OVERLAY_MAX_ZONES) count = DROP_OVERLAY_MAX_ZONES;

    CGRect *copy = malloc(sizeof(CGRect) * (count ? count : 1));
    memcpy(copy, rects, sizeof(CGRect) * count);

    dispatch_async(g_drop_overlay.queue, ^{
        uint64_t now = read_os_timer();
        float v = g_drop_overlay.zone_count ? drop_overlay_anim_value(&g_drop_overlay.visibility, now) : 0.0f;
        drop_overlay_destroy_zones();
        g_drop_overlay.color = anchor.color;

        for (int i = 0; i < count; ++i) {
            CGRect rect = CGRectIntegral(copy[i]);
            int n = g_drop_overlay.zone_count;
            struct drop_overlay_zone *zone = &g_drop_overlay.zones[n];

            if (n < g_drop_overlay.pool_count) {
                drop_overlay_window_place(zone->wid, rect, &anchor);
            } else {
                memset(zone, 0, sizeof(*zone));
                zone->wid = drop_overlay_window_create(rect, &anchor, &zone->context);
                if (!zone->wid) break;
                ++g_drop_overlay.pool_count;
            }

            zone->rect = rect;
            zone->hover = (struct drop_overlay_anim) { 0.0f, 0.0f, now, 0.0f };
            drop_overlay_draw_zone(zone, 0.0f);
            SLSSetWindowAlpha(g_drop_overlay.cid, zone->wid, v);
            ++g_drop_overlay.zone_count;
        }
        free(copy);

        g_drop_overlay.visibility = (struct drop_overlay_anim) { v, 1.0f, now, DROP_OVERLAY_FADE_IN };
        g_drop_overlay.drawn_visibility = v;
        drop_overlay_kick();
    });
}

void drop_overlay_hide_zones(void)
{
    drop_overlay_init_once();
    dispatch_async(g_drop_overlay.queue, ^{
        if (!g_drop_overlay.zone_count) return;
        uint64_t now = read_os_timer();
        drop_overlay_anim_to(&g_drop_overlay.visibility, 0.0f, DROP_OVERLAY_FADE_OUT, now);
        for (int i = 0; i < g_drop_overlay.zone_count; ++i) {
            drop_overlay_anim_to(&g_drop_overlay.zones[i].hover, 0.0f, DROP_OVERLAY_HOVER_OUT, now);
        }
        drop_overlay_kick();
    });
}

void drop_overlay_set_hover(int index)
{
    drop_overlay_init_once();
    dispatch_async(g_drop_overlay.queue, ^{
        uint64_t now = read_os_timer();
        for (int i = 0; i < g_drop_overlay.zone_count; ++i) {
            bool on = i == index;
            drop_overlay_anim_to(&g_drop_overlay.zones[i].hover, on ? 1.0f : 0.0f, on ? DROP_OVERLAY_HOVER_IN : DROP_OVERLAY_HOVER_OUT, now);
        }
        drop_overlay_kick();
    });
}

void drop_overlay_set_snap(CGRect rect, struct drop_overlay_anchor anchor)
{
    drop_overlay_init_once();
    dispatch_async(g_drop_overlay.queue, ^{
        uint64_t now = read_os_timer();
        CGRect target = CGRectIntegral(rect);
        g_drop_overlay.color = anchor.color;

        bool shown = g_drop_overlay.snap_active && g_drop_overlay.snap_alpha.to > 0.0f;

        if (!g_drop_overlay.snap_active) {
            float s = DROP_OVERLAY_SNAP_START;
            CGRect start = {
                { target.origin.x + 0.5f * (1.0f - s) * target.size.width, target.origin.y + 0.5f * (1.0f - s) * target.size.height },
                { s * target.size.width, s * target.size.height }
            };
            if (g_drop_overlay.snap_wid) {
                drop_overlay_window_place(g_drop_overlay.snap_wid, start, &anchor);
            } else {
                g_drop_overlay.snap_wid = drop_overlay_window_create(start, &anchor, &g_drop_overlay.snap_context);
                if (!g_drop_overlay.snap_wid) return;
            }
            g_drop_overlay.snap_active = true;
            g_drop_overlay.snap_drawn = CGRectNull;
            g_drop_overlay.snap_drawn_alpha = -1.0f;
            g_drop_overlay.snap_alpha = (struct drop_overlay_anim) { 0.0f, 0.0f, now, 0.0f };
            g_drop_overlay.snap_from = start;
            g_drop_overlay.snap_to = target;
            g_drop_overlay.snap_move_start = now;
        } else if (!shown || !CGRectEqualToRect(target, g_drop_overlay.snap_to)) {
            g_drop_overlay.snap_from = g_drop_overlay.snap_drawn;
            g_drop_overlay.snap_to = target;
            g_drop_overlay.snap_move_start = now;
        }

        drop_overlay_anim_to(&g_drop_overlay.snap_alpha, 1.0f, DROP_OVERLAY_FADE_IN, now);
        drop_overlay_kick();
    });
}

void drop_overlay_hide_snap(void)
{
    drop_overlay_init_once();
    dispatch_async(g_drop_overlay.queue, ^{
        if (!g_drop_overlay.snap_active) return;
        drop_overlay_anim_to(&g_drop_overlay.snap_alpha, 0.0f, DROP_OVERLAY_FADE_OUT, read_os_timer());
        drop_overlay_kick();
    });
}

//
// NOTE: create the overlay windows ahead of time (ordered out), so even the first drag does not
// pay for creating them.
//
void drop_overlay_prewarm(int count)
{
    drop_overlay_init_once();
    if (count > DROP_OVERLAY_MAX_ZONES) count = DROP_OVERLAY_MAX_ZONES;

    dispatch_async(g_drop_overlay.queue, ^{
        struct drop_overlay_anchor anchor = { 0 };
        CGRect rect = { { 0, 0 }, { 8, 8 } };

        for (int i = g_drop_overlay.pool_count; i < count; ++i) {
            struct drop_overlay_zone *zone = &g_drop_overlay.zones[i];
            memset(zone, 0, sizeof(*zone));
            zone->wid = drop_overlay_window_create(rect, &anchor, &zone->context);
            if (!zone->wid) break;
            SLSOrderWindow(g_drop_overlay.cid, zone->wid, 0, 0);
            ++g_drop_overlay.pool_count;
        }

        if (!g_drop_overlay.snap_wid) {
            g_drop_overlay.snap_wid = drop_overlay_window_create(rect, &anchor, &g_drop_overlay.snap_context);
            if (g_drop_overlay.snap_wid) SLSOrderWindow(g_drop_overlay.cid, g_drop_overlay.snap_wid, 0, 0);
        }
    });
}
