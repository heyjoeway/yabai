extern int g_connection;
extern struct display_manager g_display_manager;
extern struct space_manager g_space_manager;
extern struct window_manager g_window_manager;
extern struct mouse_state g_mouse_state;
extern struct event_loop g_event_loop;

#define INSERT_FEEDBACK_WIDTH 2
#define INSERT_FEEDBACK_RADIUS 9
void insert_feedback_show(struct window_node *node)
{
    CFTypeRef frame_region;
    CGRect frame = {{node->area.x, node->area.y},{node->area.w, node->area.h}};
    CGSNewRegionWithRect(&frame, &frame_region);
    frame.origin.x = 0; frame.origin.y = 0;

    if (!node->feedback_window.id) {
        uint64_t tags = (1ULL << 1) | (1ULL << 9);
        CFTypeRef empty_region = CGRegionCreateEmptyRegion();
        SLSNewWindowWithOpaqueShapeAndContext(g_connection, 2, frame_region, empty_region, 13, &tags, 0, 0, 64, &node->feedback_window.id, NULL);
        CFRelease(empty_region);

        sls_window_disable_shadow(node->feedback_window.id);
        SLSSetWindowResolution(g_connection, node->feedback_window.id, 1.0f);
        SLSSetWindowOpacity(g_connection, node->feedback_window.id, 0);
        SLSSetWindowLevel(g_connection, node->feedback_window.id, window_level(node->window_order[0]));
        SLSSetWindowSubLevel(g_connection, node->feedback_window.id, window_sub_level(node->window_order[0]));
        node->feedback_window.context = SLWindowContextCreate(g_connection, node->feedback_window.id, 0);
        CGContextSetLineWidth(node->feedback_window.context, INSERT_FEEDBACK_WIDTH);
        CGContextSetRGBFillColor(node->feedback_window.context,
                                   g_window_manager.insert_feedback_color.r,
                                   g_window_manager.insert_feedback_color.g,
                                   g_window_manager.insert_feedback_color.b,
                                   g_window_manager.insert_feedback_color.a*0.25f);
        CGContextSetRGBStrokeColor(node->feedback_window.context,
                                   g_window_manager.insert_feedback_color.r,
                                   g_window_manager.insert_feedback_color.g,
                                   g_window_manager.insert_feedback_color.b,
                                   g_window_manager.insert_feedback_color.a);
        SLSDisableUpdate(g_connection);
        CGContextClearRect(node->feedback_window.context, frame);
        CGContextFlush(node->feedback_window.context);
        SLSReenableUpdate(g_connection);
        SLSOrderWindow(g_connection, node->feedback_window.id, 1, node->window_order[0]);
        table_add(&g_window_manager.insert_feedback, &node->window_order[0], node);
        if (!workspace_is_macos_sequoia() && !workspace_is_macos_tahoe() && !workspace_is_macos_goldengate()) {
            update_window_notifications();
        }
    }

    CGFloat clip_x, clip_y, clip_w, clip_h;
    CGFloat midx = CGRectGetMidX(frame);
    CGFloat midy = CGRectGetMidY(frame);

    switch (node->insert_dir) {
    case DIR_NORTH: {
        clip_x = -0.5f * INSERT_FEEDBACK_WIDTH;
        clip_y = midy - 0.5f * INSERT_FEEDBACK_WIDTH;
        clip_w = INSERT_FEEDBACK_WIDTH;
        clip_h = INSERT_FEEDBACK_WIDTH;
    } break;
    case DIR_EAST: {
        clip_x = midx - 0.5f * INSERT_FEEDBACK_WIDTH;
        clip_y = -0.5f * INSERT_FEEDBACK_WIDTH;
        clip_w = INSERT_FEEDBACK_WIDTH;
        clip_h = INSERT_FEEDBACK_WIDTH;
    } break;
    case DIR_SOUTH: {
        clip_x = -0.5f * INSERT_FEEDBACK_WIDTH;
        clip_y = -0.5f * INSERT_FEEDBACK_WIDTH;
        clip_w = INSERT_FEEDBACK_WIDTH;
        clip_h = -midy + INSERT_FEEDBACK_WIDTH;
    } break;
    case DIR_WEST: {
        clip_x = -0.5f * INSERT_FEEDBACK_WIDTH;
        clip_y = -0.5f * INSERT_FEEDBACK_WIDTH;
        clip_w = -midx + INSERT_FEEDBACK_WIDTH;
        clip_h = INSERT_FEEDBACK_WIDTH;
    } break;
    case STACK: {
        clip_x = -0.5f * INSERT_FEEDBACK_WIDTH;
        clip_y = -0.5f * INSERT_FEEDBACK_WIDTH;
        clip_w = INSERT_FEEDBACK_WIDTH;
        clip_h = INSERT_FEEDBACK_WIDTH;
    } break;
    }

    CGRect rect = (CGRect) {{ 0.5f*INSERT_FEEDBACK_WIDTH, 0.5f*INSERT_FEEDBACK_WIDTH }, { frame.size.width - INSERT_FEEDBACK_WIDTH, frame.size.height - INSERT_FEEDBACK_WIDTH }};
    CGRect fill = CGRectInset(rect, 0.5f*INSERT_FEEDBACK_WIDTH, 0.5f*INSERT_FEEDBACK_WIDTH);
    CGRect clip = { { rect.origin.x + clip_x, rect.origin.y + clip_y }, { rect.size.width + clip_w, rect.size.height + clip_h } };
    CGPathRef path = CGPathCreateWithRoundedRect(rect, cgrect_clamp_x_radius(rect, INSERT_FEEDBACK_RADIUS), cgrect_clamp_y_radius(rect, INSERT_FEEDBACK_RADIUS), NULL);

    SLSDisableUpdate(g_connection);
    SLSSetWindowShape(g_connection, node->feedback_window.id, 0.0f, 0.0f, frame_region);
    CGContextClearRect(node->feedback_window.context, frame);
    CGContextClipToRect(node->feedback_window.context, clip);
    CGContextFillRect(node->feedback_window.context, fill);
    CGContextAddPath(node->feedback_window.context, path);
    CGContextStrokePath(node->feedback_window.context);
    CGContextResetClip(node->feedback_window.context);
    CGContextFlush(node->feedback_window.context);
    SLSReenableUpdate(g_connection);
    CGPathRelease(path);
    CFRelease(frame_region);
}

void insert_feedback_destroy(struct window_node *node)
{
    if (node->feedback_window.id) {
        table_remove(&g_window_manager.insert_feedback, &node->window_order[0]);

        if (!workspace_is_macos_sequoia() && !workspace_is_macos_tahoe() && !workspace_is_macos_goldengate()) {
            update_window_notifications();
        }

        SLSOrderWindow(g_connection, node->feedback_window.id, 0, 0);
        CGContextRelease(node->feedback_window.context);
        SLSReleaseWindow(g_connection, node->feedback_window.id);
        memset(&node->feedback_window, 0, sizeof(struct feedback_window));
    }
}

static inline struct area area_from_cgrect(CGRect rect)
{
    return (struct area) { rect.origin.x, rect.origin.y, rect.size.width, rect.size.height };
}

static inline CGPoint area_max_point(struct area area)
{
    return (CGPoint) { area.x + area.w - 1, area.y + area.h - 1 };
}

static inline enum window_node_child window_node_get_child(struct window_node *node)
{
    return node->child != CHILD_NONE ? node->child : g_space_manager.window_placement;
}

static inline enum window_node_split window_node_get_split(struct view *view, struct window_node *node)
{
    if (node->split != SPLIT_NONE) return node->split;

    if (view->split_type != SPLIT_NONE) {
        if (view->split_type != SPLIT_AUTO) {
            return view->split_type;
        }
    } else if (g_space_manager.split_type != SPLIT_AUTO) {
        return g_space_manager.split_type;
    }

    return node->area.w >= node->area.h ? SPLIT_Y : SPLIT_X;
}

static inline float window_node_get_ratio(struct window_node *node)
{
    return in_range_ii(node->ratio, 0.1f, 0.9f) ? node->ratio : g_space_manager.split_ratio;
}

static inline int window_node_get_gap(struct view *view)
{
    return view_check_flag(view, VIEW_ENABLE_GAP) ? view->window_gap : 0;
}

static void area_make_pair(enum window_node_split split, int gap, float ratio, struct area *parent_area, struct area *left_area, struct area *right_area)
{
    if (split == SPLIT_Y) {
        *left_area  = *parent_area;
        *right_area = *parent_area;

        float left_width  = (parent_area->w - gap) * ratio;
        float right_width = (parent_area->w - gap) * (1 - ratio);

        left_area->w   = (int)left_width;
        right_area->w  = (int)right_width;
        right_area->x += (int)(left_width + 0.5f) + gap;
    } else {
        *left_area  = *parent_area;
        *right_area = *parent_area;

        float left_width  = (parent_area->h - gap) * ratio;
        float right_width = (parent_area->h - gap) * (1 - ratio);

        left_area->h   = (int)left_width;
        right_area->h  = (int)right_width;
        right_area->y += (int)(left_width + 0.5f) + gap;
    }
}

//
// NOTE: minimum window sizes. macOS doesn't expose an app's minimum size, so yabai learns it
// (window->min_w/min_h) when an app refuses a smaller frame. A node's minimum is what its
// windows need: for a stack, the largest window minimum plus that window's tab inset; for a
// split, the two sides plus the gap along the split, the larger side across it.
//
int window_node_stack_inset(struct window_node *node, uint32_t wid, int height);
int window_node_stack_tabs_height(struct window_node *node, int height);

struct node_min_size { int w, h; };

static struct node_min_size window_node_min_size(struct view *view, struct window_node *node)
{
    struct node_min_size r = { 0, 0 };

    if (!node->left && !node->right) {
        for (int i = 0; i < node->window_count; ++i) {
            struct window *window = window_manager_find_window(&g_window_manager, node->window_list[i]);
            if (!window) continue;

            int mw = (int) ceilf(window->min_w);
            int mh = (int) ceilf(window->min_h);
            if (mh > 0) mh += window_node_stack_tabs_height(node, 1 << 20);
            if (mw > r.w) r.w = mw;
            if (mh > r.h) r.h = mh;
        }
        return r;
    }

    struct node_min_size a = window_node_min_size(view, node->left);
    struct node_min_size b = window_node_min_size(view, node->right);
    int gap = window_node_get_gap(view);
    enum window_node_split split = node->split != SPLIT_NONE ? node->split : window_node_get_split(view, node);

    if (split == SPLIT_Y) {
        r.w = (a.w || b.w) ? a.w + b.w + gap : 0;
        r.h = max(a.h, b.h);
    } else {
        r.w = max(a.w, b.w);
        r.h = (a.h || b.h) ? a.h + b.h + gap : 0;
    }

    return r;
}

static void area_make_pair_for_node(struct view *view, struct window_node *node)
{
    enum window_node_split split = window_node_get_split(view, node);
    float ratio = window_node_get_ratio(node);
    int gap     = window_node_get_gap(view);

    area_make_pair(split, gap, ratio, &node->area, &node->left->area, &node->right->area);

    node->split = split;
    node->ratio = ratio;

    //
    // NOTE: move the split so both sides get at least their minimum size, if they can both fit.
    // (If they can't, MIN_SIZE_CHECK floats windows until they do.)
    //
    struct node_min_size a = window_node_min_size(view, node->left);
    struct node_min_size b = window_node_min_size(view, node->right);
    bool horizontal = split == SPLIT_Y;
    int avail  = (horizontal ? node->area.w : node->area.h) - gap;
    int a_min  = horizontal ? a.w : a.h;
    int b_min  = horizontal ? b.w : b.h;
    int a_size = horizontal ? node->left->area.w : node->left->area.h;
    int b_size = horizontal ? node->right->area.w : node->right->area.h;

    if (avail > 0 && a_min + b_min <= avail && (a_size < a_min || b_size < b_min)) {
        int left_size = a_size < a_min ? a_min : avail - b_min;
        float new_ratio = (float) left_size / (float) avail;
        if (in_range_ii(new_ratio, 0.1f, 0.9f)) node->ratio = new_ratio;

        if (horizontal) {
            node->left->area.w  = left_size;
            node->right->area.x = node->left->area.x + left_size + gap;
            node->right->area.w = avail - left_size;
        } else {
            node->left->area.h  = left_size;
            node->right->area.y = node->left->area.y + left_size + gap;
            node->right->area.h = avail - left_size;
        }
    }
}

//
// NOTE: the window to float when the view's windows can't all get their minimum size: the one
// with the largest minimum along the overflowing axis. NULL when everything fits.
//
struct window *view_min_size_overflow_window(struct view *view)
{
    if (view->layout != VIEW_BSP || !view->root) return NULL;

    //
    // NOTE: a tiling area this small means the screen size was misread for a moment (e.g. a
    // bogus Dock rect), not that the windows don't fit; floating them would be permanent.
    //
    if (view->root->area.w < 200 || view->root->area.h < 200) return NULL;

    struct node_min_size r = window_node_min_size(view, view->root);
    bool over_w = r.w > view->root->area.w;
    bool over_h = r.h > view->root->area.h;
    if (!over_w && !over_h) return NULL;

    struct window *best = NULL;
    float best_min = 0.0f;
    for (struct window_node *node = window_node_find_first_leaf(view->root); node; node = window_node_find_next_leaf(node)) {
        for (int i = 0; i < node->window_count; ++i) {
            struct window *window = window_manager_find_window(&g_window_manager, node->window_list[i]);
            if (!window) continue;
            float m = over_w ? window->min_w : window->min_h;
            if (!best || m > best_min) { best = window; best_min = m; }
        }
    }

    return best_min > 0.0f ? best : NULL;
}

static inline bool window_node_is_occupied(struct window_node *node)
{
    return node->window_count != 0;
}

static inline bool window_node_is_intermediate(struct window_node *node)
{
    return node->parent != NULL;
}

static inline bool window_node_is_leaf(struct window_node *node)
{
    return node->left == NULL && node->right == NULL;
}

static inline bool window_node_is_left_child(struct window_node *node)
{
    return node->parent && node->parent->left == node;
}

static inline bool window_node_is_right_child(struct window_node *node)
{
    return node->parent && node->parent->right == node;
}

static void window_node_equalize(struct window_node *node, uint32_t axis_flag)
{
    if (node->left)  window_node_equalize(node->left, axis_flag);
    if (node->right) window_node_equalize(node->right, axis_flag);

    if ((axis_flag & SPLIT_Y) && node->split == SPLIT_Y) {
        node->ratio = g_space_manager.split_ratio;
    }

    if ((axis_flag & SPLIT_X) && node->split == SPLIT_X) {
        node->ratio = g_space_manager.split_ratio;
    }
}

static inline struct balance_node balance_node_add(struct balance_node a, struct balance_node b)
{
    return (struct balance_node) { a.y_count + b.y_count, a.x_count + b.x_count, };
}

static struct balance_node window_node_balance(struct window_node *node, uint32_t axis_flag)
{
    if (window_node_is_leaf(node)) {
        return (struct balance_node) {
            node->parent ? node->parent->split == SPLIT_Y : 0,
            node->parent ? node->parent->split == SPLIT_X : 0
        };
    }

    struct balance_node left_leafs  = window_node_balance(node->left, axis_flag);
    struct balance_node right_leafs = window_node_balance(node->right, axis_flag);
    struct balance_node total_leafs = balance_node_add(left_leafs, right_leafs);

    if (axis_flag & SPLIT_Y) {
        if (node->split == SPLIT_Y) {
            node->ratio = (float) left_leafs.y_count / total_leafs.y_count;
            --total_leafs.y_count;
        }
    }

    if (axis_flag & SPLIT_X) {
        if (node->split == SPLIT_X) {
            node->ratio = (float) left_leafs.x_count / total_leafs.x_count;
            --total_leafs.x_count;
        }
    }

    if (node->parent) {
        total_leafs.y_count += node->parent->split == SPLIT_Y;
        total_leafs.x_count += node->parent->split == SPLIT_X;
    }

    return total_leafs;
}

static void window_node_split(struct view *view, struct window_node *node, struct window *window)
{
    struct window_node *left = malloc(sizeof(struct window_node));
    memset(left, 0, sizeof(struct window_node));

    struct window_node *right = malloc(sizeof(struct window_node));
    memset(right, 0, sizeof(struct window_node));

    struct window_node *zoom = !g_space_manager.window_zoom_persist
                             ? NULL
                             : !node->zoom
                             ? NULL
                             : node->zoom == node->parent
                             ? node
                             : view->root;

    if (window_node_get_child(node) == CHILD_SECOND) {
        memcpy(left->window_list, node->window_list, sizeof(uint32_t) * node->window_count);
        memcpy(left->window_order, node->window_order, sizeof(uint32_t) * node->window_count);
        left->window_count = node->window_count;
        left->zoom = zoom;

        right->window_list[0] = window->id;
        right->window_order[0] = window->id;
        right->window_count = 1;
    } else {
        memcpy(right->window_list, node->window_list, sizeof(uint32_t) * node->window_count);
        memcpy(right->window_order, node->window_order, sizeof(uint32_t) * node->window_count);
        right->window_count = node->window_count;
        right->zoom = zoom;

        left->window_list[0] = window->id;
        left->window_order[0] = window->id;
        left->window_count = 1;
    }

    left->parent  = node;
    right->parent = node;

    node->window_count = 0;
    node->left  = left;
    node->right = right;
    node->zoom  = NULL;

    area_make_pair_for_node(view, node);
}

void window_node_update(struct view *view, struct window_node *node)
{
    if (window_node_is_leaf(node)) {
        if (node->insert_dir) insert_feedback_show(node);
    } else {
        area_make_pair_for_node(view, node);
        window_node_update(view, node->left);
        window_node_update(view, node->right);
    }
}

static void window_node_destroy(struct window_node *node)
{
    if (node->left)  window_node_destroy(node->left);
    if (node->right) window_node_destroy(node->right);

    for (int i = 0; i < node->window_count; ++i) {
        window_manager_remove_managed_window(&g_window_manager, node->window_list[i]);
    }

    insert_feedback_destroy(node);
    free(node);
}

//
// NOTE: live resize. Given the window's frame at mouse-down (start) and now, find which edges
// moved and set the split ratio of the fence on each moved edge so the split line follows the
// window's edge. Returns false (and changes nothing) if a moved edge has no fence, i.e. it is
// the edge of the screen/space; the caller floats the window in that case.
//
struct window_node *window_node_fence(struct window_node *node, int dir);

bool view_live_resize_node(struct view *view, struct window_node *node, uint32_t wid, CGRect start, CGRect now, uint8_t handles, bool apply)
{
    //
    // NOTE: only follow the edges the user actually grabbed (handles). Apps that snap their size
    // to a step (terminals) or report position before size can make the *other* edges jitter
    // during a resize; those must not count as moved. With no handles known, fall back to
    // detecting movement with a tolerance.
    //
    float tol = handles ? 1.0f : 16.0f;
    bool left   = (!handles || (handles & HANDLE_LEFT))   && fabsf((float) (now.origin.x - start.origin.x)) >= tol;
    bool right  = (!handles || (handles & HANDLE_RIGHT))  && fabsf((float) (CGRectGetMaxX(now) - CGRectGetMaxX(start))) >= tol;
    bool top    = (!handles || (handles & HANDLE_TOP))    && fabsf((float) (now.origin.y - start.origin.y)) >= tol;
    bool bottom = (!handles || (handles & HANDLE_BOTTOM)) && fabsf((float) (CGRectGetMaxY(now) - CGRectGetMaxY(start))) >= tol;

    struct window_node *w = left   ? window_node_fence(node, DIR_WEST)  : NULL;
    struct window_node *e = right  ? window_node_fence(node, DIR_EAST)  : NULL;
    struct window_node *n = top    ? window_node_fence(node, DIR_NORTH) : NULL;
    struct window_node *s = bottom ? window_node_fence(node, DIR_SOUTH) : NULL;

    debug("%s: wid %d start {%.0f,%.0f %.0fx%.0f} now {%.0f,%.0f %.0fx%.0f} area {%.0f,%.0f %.0fx%.0f} edges L%d R%d T%d B%d fences W%d E%d N%d S%d\n", __FUNCTION__,
          node->window_count ? node->window_list[0] : 0,
          start.origin.x, start.origin.y, start.size.width, start.size.height,
          now.origin.x, now.origin.y, now.size.width, now.size.height,
          node->area.x, node->area.y, node->area.w, node->area.h,
          left, right, top, bottom, w != NULL, e != NULL, n != NULL, s != NULL);

    if ((left && !w) || (right && !e) || (top && !n) || (bottom && !s)) return false;
    if (!apply) return true;

    int gap = window_node_get_gap(view);

    if (e) e->ratio = clampf_range((float) (CGRectGetMaxX(now)        - e->area.x) / (float) (e->area.w - gap), 0.1f, 0.9f);
    if (w) w->ratio = clampf_range((float) (now.origin.x - gap        - w->area.x) / (float) (w->area.w - gap), 0.1f, 0.9f);
    if (s) s->ratio = clampf_range((float) (CGRectGetMaxY(now)        - s->area.y) / (float) (s->area.h - gap), 0.1f, 0.9f);
    // a stacked window's top sits lower by its tab inset; the split line is above that
    float inset = (float) window_node_stack_inset(node, wid, node->area.h);
    if (n) n->ratio = clampf_range((float) (now.origin.y - inset - gap - n->area.y) / (float) (n->area.h - gap), 0.1f, 0.9f);

    view_update(view);
    return true;
}

//
// NOTE: flush every window in the view except the one being dragged, so we don't fight the
// user's live resize of it.
//
void view_flush_except(struct view *view, uint32_t wid)
{
    if (!space_is_visible(view->sid)) {
        view_set_flag(view, VIEW_IS_DIRTY);
        return;
    }

    struct window_capture *all = NULL;
    window_node_capture_windows(view->root, &all);

    //
    // NOTE: set frames directly instead of animating; animating every step of a live resize
    // would lag behind the mouse. The final flush on mouse-up animates.
    //
    for (int i = 0; i < ts_buf_len(all); ++i) {
        if (all[i].window->id != wid) {
            window_manager_set_window_frame(all[i].window, all[i].x, all[i].y, all[i].w, all[i].h);
        }
    }
}

static void window_node_clear_zoom(struct window_node *node)
{
    node->zoom = NULL;

    if (!window_node_is_leaf(node)) {
        window_node_clear_zoom(node->left);
        window_node_clear_zoom(node->right);
    }
}

//
// NOTE: "file cabinet" stacks. Within a stack, every window shares the bottom edge, but its top
// is pushed down one tab height for each window that was used less recently than it. The least
// recently used window is full height at the back; the most recent is the shortest, in front,
// so every older window's title bar shows above it like a tab.
//
static inline bool window_id_is_ordered_in(uint32_t wid)
{
    uint8_t ordered_in = 0;
    SLSWindowIsOrderedIn(g_connection, wid, &ordered_in);
    return ordered_in;
}

//
// NOTE: rank of wid among the stack's on-screen windows (0 = most recent, in front), how many are
// on screen, and the tab height after shrinking it so the front window keeps at least half the
// stack's height. Returns false when the stack shows no tabs.
//
static bool window_node_stack_metrics(struct window_node *node, uint32_t wid, int height, int *rank_out, int *count_out, int *tab_out)
{
    int tab = g_space_manager.stack_tab_height;
    if (tab <= 0 || node->window_count < 2) return false;

    //
    // NOTE: only windows that are on screen get a tab. Apps that "close" to the menu bar
    // (Discord, ...) just order their window out; it stays in the stack but takes no tab.
    //
    int n = 0, rank = -1;
    for (int r = 0; r < node->window_count; ++r) {
        uint32_t id = node->window_order[r];
        if (!window_id_is_ordered_in(id)) continue;
        if (id == wid) rank = n;
        ++n;
    }

    if (n < 2) return false;

    if (tab * (n - 1) > height / 2) tab = (height / 2) / (n - 1);

    *rank_out = rank;
    *count_out = n;
    *tab_out = tab;
    return true;
}

int window_node_stack_inset(struct window_node *node, uint32_t wid, int height)
{
    int rank, n, tab;
    if (!window_node_stack_metrics(node, wid, height, &rank, &n, &tab) || rank < 0) return 0;
    return (n - 1 - rank) * tab;
}

//
// NOTE: total height of the tab strip above the front window; every stacked window is that much
// shorter than the stack.
//
int window_node_stack_tabs_height(struct window_node *node, int height)
{
    int rank, n, tab;
    if (!window_node_stack_metrics(node, 0, height, &rank, &n, &tab)) return 0;
    return (n - 1) * tab;
}

//
// NOTE: every window in a stack has the front window's size; only its top differs (one tab lower
// for each more recent window), so its title bar shows above the newer ones and the rest of it is
// hidden behind them. Switching windows then only moves them; nothing is resized until a window
// joins or leaves the stack. (A window the app has ordered out keeps the full area.)
//
struct area window_node_window_area(struct window_node *node, uint32_t wid)
{
    struct area area = node->zoom ? node->zoom->area : node->area;
    int rank, n, tab;
    if (window_node_stack_metrics(node, wid, area.h, &rank, &n, &tab) && rank >= 0) {
        area.y += (n - 1 - rank) * tab;
        area.h -= (n - 1) * tab;
    }
    return area;
}

void window_node_capture_windows(struct window_node *node, struct window_capture **window_list)
{
    if (window_node_is_leaf(node)) {
        bool tabbed = g_space_manager.stack_tab_height > 0 && node->window_count > 1;
        for (int i = 0; i < node->window_count; ++i) {
            struct window *window = window_manager_find_window(&g_window_manager, node->window_list[i]);

            //
            // NOTE: a window its app has hidden (ordered out) stays in the stack but must not be
            // moved or animated: an animation would snapshot it and put it on screen briefly.
            //
            if (window && tabbed && !window_id_is_ordered_in(window->id)) continue;

            if (window) {
                struct area area = window_node_window_area(node, window->id);
                ts_buf_push(*window_list, ((struct window_capture) { .window = window, .x = area.x, .y = area.y, .w = area.w, .h = area.h }));
            }
        }
    } else {
        window_node_capture_windows(node->left, window_list);
        window_node_capture_windows(node->right, window_list);
    }
}

void window_node_flush(struct window_node *node)
{
    struct window_capture *window_list = NULL;
    window_node_capture_windows(node, &window_list);
    if (window_list) window_manager_animate_window_list(window_list, ts_buf_len(window_list));
}

//
// NOTE: re-flow a file-cabinet stack after its recency order changed: move only the windows whose
// frame is off, then order them front-to-back by recency (needs the scripting addition).
//
void window_node_restack(struct view *view, struct window_node *node)
{
    if (!node || node->window_count < 1) return;

    if (!space_is_visible(view->sid)) {
        view_set_flag(view, VIEW_IS_DIRTY);
        return;
    }

    struct window_capture *all = NULL;
    window_node_capture_windows(node, &all);

    struct window_capture *changed = NULL;
    for (int i = 0; i < ts_buf_len(all); ++i) {
        CGRect f = all[i].window->frame;
        if (AX_DIFF(f.origin.x, all[i].x) || AX_DIFF(f.origin.y, all[i].y) ||
            AX_DIFF(f.size.width, all[i].w) || AX_DIFF(f.size.height, all[i].h)) {
            ts_buf_push(changed, all[i]);
        }
    }

    //
    // NOTE: switching tabs in a stack looks better without window_animation_crossfade.
    //
    if (changed) {
        float crossfade = g_window_manager.window_animation_crossfade;
        g_window_manager.window_animation_crossfade = 0.0f;
        window_manager_animate_window_list(changed, ts_buf_len(changed));
        g_window_manager.window_animation_crossfade = crossfade;
    }

    //
    // NOTE: if the window under the mouse is being re-flowed (e.g. its tab was just clicked and
    // focus changed while the button is still down), rebase the drag's starting frame so this
    // move isn't mistaken for the user moving or resizing it.
    //
    for (int i = 0; i < ts_buf_len(all); ++i) {
        if (all[i].window == g_mouse_state.window) {
            g_mouse_state.window_frame = CGRectMake(all[i].x, all[i].y, all[i].w, all[i].h);
        }
    }

    //
    // NOTE: order only windows that are on screen. Ordering a window the app has hidden (ordered
    // out) puts it back on screen as an unresponsive ghost.
    //
    uint32_t visible[NODE_MAX_WINDOW_COUNT];
    int visible_count = 0;
    for (int i = 0; i < node->window_count; ++i) {
        if (window_id_is_ordered_in(node->window_order[i])) visible[visible_count++] = node->window_order[i];
    }

    for (int i = visible_count - 2; i >= 0; --i) {
        scripting_addition_order_window(visible[i], 1, visible[i+1]);
    }
}

bool window_node_contains_window(struct window_node *node, uint32_t window_id)
{
    for (int i = 0; i < node->window_count; ++i) {
        if (node->window_list[i] == window_id) return true;
    }

    return false;
}

int window_node_index_of_window(struct window_node *node, uint32_t window_id)
{
    for (int i = 0; i < node->window_count; ++i) {
        if (node->window_list[i] == window_id) return i;
    }

    return 0;
}

void window_node_swap_window_list(struct window_node *a_node, struct window_node *b_node)
{
    uint32_t tmp_window_list[NODE_MAX_WINDOW_COUNT];
    uint32_t tmp_window_order[NODE_MAX_WINDOW_COUNT];
    uint32_t tmp_window_count;

    memcpy(tmp_window_list, a_node->window_list, sizeof(uint32_t) * a_node->window_count);
    memcpy(tmp_window_order, a_node->window_order, sizeof(uint32_t) * a_node->window_count);
    tmp_window_count = a_node->window_count;

    memcpy(a_node->window_list, b_node->window_list, sizeof(uint32_t) * b_node->window_count);
    memcpy(a_node->window_order, b_node->window_order, sizeof(uint32_t) * b_node->window_count);
    a_node->window_count = b_node->window_count;

    memcpy(b_node->window_list, tmp_window_list, sizeof(uint32_t) * tmp_window_count);
    memcpy(b_node->window_order, tmp_window_order, sizeof(uint32_t) * tmp_window_count);
    b_node->window_count = tmp_window_count;

    a_node->zoom = NULL;
    b_node->zoom = NULL;
}

struct window_node *window_node_find_first_leaf(struct window_node *root)
{
    struct window_node *node = root;
    while (!window_node_is_leaf(node)) {
        node = node->left;
    }
    return node;
}

struct window_node *window_node_find_last_leaf(struct window_node *root)
{
    struct window_node *node = root;
    while (!window_node_is_leaf(node)) {
        node = node->right;
    }
    return node;
}

struct window_node *window_node_find_prev_leaf(struct window_node *node)
{
    if (!node->parent) return NULL;

    if (window_node_is_left_child(node)) {
        return window_node_find_prev_leaf(node->parent);
    }

    if (window_node_is_leaf(node->parent->left)) {
        return node->parent->left;
    }

    return window_node_find_last_leaf(node->parent->left->right);
}

struct window_node *window_node_find_next_leaf(struct window_node *node)
{
    if (!node->parent) return NULL;

    if (window_node_is_right_child(node)) {
        return window_node_find_next_leaf(node->parent);
    }

    if (window_node_is_leaf(node->parent->right)) {
        return node->parent->right;
    }

    return window_node_find_first_leaf(node->parent->right->left);
}

void window_node_rotate(struct window_node *node, int degrees)
{
    if ((degrees ==  90 && node->split == SPLIT_Y) ||
        (degrees == 270 && node->split == SPLIT_X) ||
        (degrees == 180)) {
        struct window_node *temp = node->left;
        node->left  = node->right;
        node->right = temp;
        node->ratio = 1 - node->ratio;
    }

    if (degrees != 180) {
        if (node->split == SPLIT_X) {
            node->split = SPLIT_Y;
        } else if (node->split == SPLIT_Y) {
            node->split = SPLIT_X;
        }
    }

    if (!window_node_is_leaf(node)) {
        window_node_rotate(node->left, degrees);
        window_node_rotate(node->right, degrees);
    }
}

struct window_node *window_node_mirror(struct window_node *node, enum window_node_split axis)
{
    if (!window_node_is_leaf(node)) {
        struct window_node *left = window_node_mirror(node->left, axis);
        struct window_node *right = window_node_mirror(node->right, axis);

        if (node->split == axis) {
            node->left = right;
            node->right = left;
        }
    }

    return node;
}

struct window_node *window_node_fence(struct window_node *node, int dir)
{
    if (!node) return NULL;

    for (struct window_node *parent = node->parent; parent; parent = parent->parent) {
        if ((dir == DIR_NORTH && parent->split == SPLIT_X && parent->area.y < node->area.y) ||
            (dir == DIR_WEST  && parent->split == SPLIT_Y && parent->area.x < node->area.x) ||
            (dir == DIR_SOUTH && parent->split == SPLIT_X && (parent->area.y + parent->area.h) > (node->area.y + node->area.h)) ||
            (dir == DIR_EAST  && parent->split == SPLIT_Y && (parent->area.x + parent->area.w) > (node->area.x + node->area.w))) {
                return parent;
        }
    }

    return NULL;
}

struct window_node *view_find_min_depth_leaf_node(struct window_node *node)
{
    struct window_node *list[256] = { node };

    for (int i = 0, j = 0; i < 256; ++i) {
        if (window_node_is_leaf(list[i])) {
            return list[i];
        }

        list[++j] = list[i]->left;
        list[++j] = list[i]->right;
    }

    return NULL;
}

static inline bool area_is_in_direction(struct area *r1, CGPoint r1_max, struct area *r2, CGPoint r2_max, int direction)
{
    if (direction == DIR_NORTH && r1_max.y <= r2->y) return false;
    if (direction == DIR_EAST  && r2_max.x <= r1->x) return false;
    if (direction == DIR_SOUTH && r2_max.y <= r1->y) return false;
    if (direction == DIR_WEST  && r1_max.x <= r2->x) return false;

    if (direction == DIR_NORTH || direction == DIR_SOUTH) {
        return ((r2_max.x >  r1->x && r2_max.x <= r1_max.x) ||
                (r2->x    <  r1->x && r2_max.x >  r1_max.x) ||
                (r2->x    >= r1->x && r2->x    <  r1_max.x));
    }

    if (direction == DIR_EAST || direction == DIR_WEST) {
        return ((r2_max.y >  r1->y && r2_max.y <= r1_max.y) ||
                (r2->y    <  r1->y && r2_max.y >  r1_max.y) ||
                (r2->y    >= r1->y && r2->y    <  r1_max.y));
    }

    return false;
}

static inline int area_distance_in_direction(struct area *r1, CGPoint r1_max, struct area *r2, CGPoint r2_max, int direction)
{
    switch (direction) {
    case DIR_NORTH: {
        return r2_max.y > r1->y ? r2_max.y - r1->y : r1->y - r2_max.y;
    } break;
    case DIR_EAST: {
        return r2->x < r1_max.x ? r1_max.x - r2->x : r2->x - r1_max.x;
    } break;
    case DIR_SOUTH: {
        return r2->y < r1_max.y ? r1_max.y - r2->y : r2->y - r1_max.y;
    } break;
    case DIR_WEST: {
        return r2_max.x > r1->x ? r2_max.x - r1->x : r1->x - r2_max.x;
    } break;
    }

    return INT_MAX;
}

struct window_node *view_find_window_node_in_direction(struct view *view, struct window_node *source, int direction)
{
    int window_count;
    uint32_t *window_list = space_window_list(view->sid, &window_count, false);
    if (!window_list) return NULL;

    int best_distance = INT_MAX;
    int best_rank = INT_MAX;
    struct window_node *best_node = NULL;
    CGPoint source_area_max = area_max_point(source->area);

    for (struct window_node *target = window_node_find_first_leaf(view->root); target; target = window_node_find_next_leaf(target)) {
        if (source == target) continue;

        CGPoint target_area_max = area_max_point(target->area);
        if (area_is_in_direction(&source->area, source_area_max, &target->area, target_area_max, direction)) {
            int distance = area_distance_in_direction(&source->area, source_area_max, &target->area, target_area_max, direction);
            int rank = window_manager_find_rank_of_window_in_list(target->window_order[0], window_list, window_count);
            if ((distance < best_distance) || (distance == best_distance && rank < best_rank)) {
                best_node = target;
                best_distance = distance;
                best_rank = rank;
            }
        }
    }

    return best_node;
}

struct window_node *view_find_window_node(struct view *view, uint32_t window_id)
{
    for (struct window_node *node = window_node_find_first_leaf(view->root); node; node = window_node_find_next_leaf(node)) {
        if (window_node_contains_window(node, window_id)) return node;
    }

    return NULL;
}

struct window_node *view_remove_window_node(struct view *view, struct window *window)
{
    struct window_node *node = view_find_window_node(view, window->id);
    if (!node) return NULL;

    if (node->window_count > 1) {
        bool removed_entry = false;
        bool removed_order = false;

        for (int i = 0; i < node->window_count; ++i) {
            if (!removed_entry && node->window_list[i] == window->id) {
                memmove(node->window_list + i, node->window_list + i + 1, sizeof(uint32_t) * (node->window_count - i - 1));
                removed_entry = true;
            }

            if (!removed_order && node->window_order[i] == window->id) {
                memmove(node->window_order + i, node->window_order + i + 1, sizeof(uint32_t) * (node->window_count - i - 1));
                removed_order = true;
            }
        }

        assert(removed_entry);
        assert(removed_order);
        --node->window_count;

        if (view->insertion_point == window->id) {
            view->insertion_point = node->window_order[0];
        }

        if (g_space_manager.stack_tab_height > 0) window_node_restack(view, node);

        return NULL;
    }

    if (node == view->root) {
        view->insertion_point = 0;
        insert_feedback_destroy(node);
        memset(node, 0, sizeof(struct window_node));
        view_update(view);
        return NULL;
    }

    struct window_node *parent = node->parent;
    struct window_node *child  = window_node_is_right_child(node)
                               ? parent->left
                               : parent->right;


    memcpy(parent->window_list, child->window_list, sizeof(uint32_t) * child->window_count);
    memcpy(parent->window_order, child->window_order, sizeof(uint32_t) * child->window_count);
    parent->window_count = child->window_count;

    parent->left      = NULL;
    parent->right     = NULL;
    parent->zoom      = !g_space_manager.window_zoom_persist
                      ? NULL
                      : !child->zoom
                      ? NULL
                      : child->zoom == parent
                      ? parent->parent
                      : view->root;

    if (child->insert_dir) {
        parent->feedback_window = child->feedback_window;
        parent->insert_dir      = child->insert_dir;
        parent->split           = child->split;
        parent->child           = child->child;
        insert_feedback_show(parent);
    }

    if (window_node_is_intermediate(child) && !window_node_is_leaf(child)) {
        parent->left          = child->left;
        parent->left->parent  = parent;
        parent->left->zoom    = !g_space_manager.window_zoom_persist
                              ? NULL
                              : !child->left->zoom
                              ? NULL
                              : child->left->zoom == child
                              ? parent
                              : view->root;

        parent->right         = child->right;
        parent->right->parent = parent;
        parent->right->zoom   = !g_space_manager.window_zoom_persist
                              ? NULL
                              : !child->right->zoom
                              ? NULL
                              : child->right->zoom == child
                              ? parent
                              : view->root;

        if (!g_space_manager.window_zoom_persist) {
            window_node_clear_zoom(parent);
        }

        window_node_update(view, parent);
    }

    insert_feedback_destroy(node);
    free(child);
    free(node);

    if (view->auto_balance != SPLIT_NONE) {
        window_node_balance(view->root, view->auto_balance);
        view_update(view);
        return view->root;
    }

    return parent;
}

void view_stack_window_node(struct window_node *node, struct window *window)
{
    int insert_index = node->window_count;

    for (int i = 0; i < node->window_count; ++i) {
        if (node->window_list[i] == node->window_order[0]) {
            insert_index = i+1;
            break;
        }
    }

    if (insert_index < node->window_count) {
        memmove(node->window_list + insert_index + 1, node->window_list + insert_index, sizeof(uint32_t) * (node->window_count - insert_index));
    }

    node->window_list[insert_index] = window->id;
    memmove(node->window_order + 1, node->window_order, sizeof(uint32_t) * node->window_count);
    node->window_order[0] = window->id;
    ++node->window_count;
}

//
// NOTE: "aero snap" left/right: split the whole layout in half. The existing tree moves to one
// side and the window takes the other. An empty space just gets the window as its root.
//
struct window_node *view_add_window_node_at_root_side(struct view *view, struct window *window, enum window_node_child child)
{
    struct window_node *root = view->root;

    insert_feedback_destroy(root);
    root->insert_dir = 0;

    if (!window_node_is_occupied(root) && window_node_is_leaf(root)) {
        root->window_list[0] = window->id;
        root->window_order[0] = window->id;
        root->window_count = 1;
        window_node_update(view, root);
        return root;
    }

    struct window_node *old = malloc(sizeof(struct window_node));
    memcpy(old, root, sizeof(struct window_node));
    memset(&old->feedback_window, 0, sizeof(old->feedback_window));
    old->parent = root;
    if (old->left)  old->left->parent  = old;
    if (old->right) old->right->parent = old;
    window_node_clear_zoom(old);

    struct window_node *leaf = malloc(sizeof(struct window_node));
    memset(leaf, 0, sizeof(struct window_node));
    leaf->window_list[0] = window->id;
    leaf->window_order[0] = window->id;
    leaf->window_count = 1;
    leaf->parent = root;

    memset(root->window_list, 0, sizeof(root->window_list));
    memset(root->window_order, 0, sizeof(root->window_order));
    root->window_count = 0;
    root->zoom   = NULL;
    root->split  = SPLIT_Y;
    root->ratio  = 0.5f;
    root->child  = child;
    root->left   = child == CHILD_FIRST ? leaf : old;
    root->right  = child == CHILD_FIRST ? old  : leaf;

    window_node_update(view, root);
    return leaf;
}

//
// NOTE: "return to your stack". When a stacked window leaves the layout because its app was
// hidden or it was minimized, remember its stack-mates. When it comes back, put it back into
// that stack (as the front tab) if one of them is still tiled, instead of splitting a new tile.
//
#define STACK_MEMORY_SIZE    64
#define STACK_MEMORY_ANCHORS 8

static struct {
    uint32_t wid;
    uint32_t anchors[STACK_MEMORY_ANCHORS];
} g_stack_memory[STACK_MEMORY_SIZE];
static int g_stack_memory_next;

void stack_memory_remember(struct view *view, struct window *window)
{
    struct window_node *node = view_find_window_node(view, window->id);
    if (!node || node->window_count < 2) return;

    int slot = -1;
    for (int i = 0; i < STACK_MEMORY_SIZE; ++i) {
        if (g_stack_memory[i].wid == window->id) { slot = i; break; }
    }
    if (slot < 0) {
        slot = g_stack_memory_next;
        g_stack_memory_next = (g_stack_memory_next + 1) % STACK_MEMORY_SIZE;
    }

    memset(&g_stack_memory[slot], 0, sizeof(g_stack_memory[slot]));
    g_stack_memory[slot].wid = window->id;

    int n = 0;
    for (int i = 0; i < node->window_count && n < STACK_MEMORY_ANCHORS; ++i) {
        if (node->window_order[i] != window->id) g_stack_memory[slot].anchors[n++] = node->window_order[i];
    }
}

//
// Returns the stack node the window should return to (and forgets the entry), or NULL.
//
struct window_node *stack_memory_recall(struct view *view, struct window *window)
{
    for (int i = 0; i < STACK_MEMORY_SIZE; ++i) {
        if (g_stack_memory[i].wid != window->id) continue;

        struct window_node *result = NULL;
        for (int j = 0; j < STACK_MEMORY_ANCHORS && !result; ++j) {
            uint32_t anchor_id = g_stack_memory[i].anchors[j];
            if (!anchor_id) break;

            struct window *anchor = window_manager_find_window(&g_window_manager, anchor_id);
            if (!anchor || window_manager_find_managed_window(&g_window_manager, anchor) != view) continue;

            struct window_node *node = view_find_window_node(view, anchor_id);
            if (node && node->window_count + 1 < NODE_MAX_WINDOW_COUNT) result = node;
        }

        memset(&g_stack_memory[i], 0, sizeof(g_stack_memory[i]));

        //
        // NOTE: the window usually isn't on screen yet when it is put back into its stack, so the
        // stack can't lay it out right away (hidden windows are skipped). Re-flow it again once it
        // has appeared.
        //
        if (result) {
            uint32_t wid = window->id;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 0.15f * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
                event_loop_post(&g_event_loop, STACK_REFLOW, (void *)(intptr_t) wid, 0);
            });
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 0.50f * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
                event_loop_post(&g_event_loop, STACK_REFLOW, (void *)(intptr_t) wid, 0);
            });
        }

        return result;
    }

    return NULL;
}

struct window_node *view_add_window_node_with_insertion_point(struct view *view, struct window *window, uint32_t insertion_point)
{
    if (!window_node_is_occupied(view->root) &&
        window_node_is_leaf(view->root)) {
        view->root->window_list[0] = window->id;
        view->root->window_order[0] = window->id;
        view->root->window_count = 1;
        return view->root;
    } else if (view->layout == VIEW_BSP) {
        uint32_t prev_insertion_point = 0;
        struct window_node *leaf = NULL;

        if (insertion_point) {
            prev_insertion_point = view->insertion_point;
            view->insertion_point = insertion_point;
        }

        if (view->insertion_point) {
            leaf = view_find_window_node(view, view->insertion_point);
            view->insertion_point = prev_insertion_point;

            if (leaf) {
                bool do_stack = leaf->insert_dir == STACK;

                leaf->insert_dir = 0;
                insert_feedback_destroy(leaf);

                if (do_stack) {
                    view_stack_window_node(leaf, window);
                    return leaf;
                }
            }
        }

        if (!leaf) {
            if (g_space_manager.window_insertion_point == INSERT_FOCUSED) {
                leaf = view_find_window_node(view, g_window_manager.focused_window_id);
            } else if (g_space_manager.window_insertion_point == INSERT_FIRST) {
                leaf = window_node_find_first_leaf(view->root);
            } else if (g_space_manager.window_insertion_point == INSERT_LAST) {
                leaf = window_node_find_last_leaf(view->root);
            }

            if (!leaf) leaf = view_find_min_depth_leaf_node(view->root);
        }

        window_node_split(view, leaf, window);

        if (view->auto_balance != SPLIT_NONE) {
            window_node_balance(view->root, view->auto_balance);
            view_update(view);
            return view->root;
        }

        return leaf;
    } else if (view->layout == VIEW_STACK) {
        view_stack_window_node(view->root, window);
        return view->root;
    }

    return NULL;
}

struct window_node *view_add_window_node(struct view *view, struct window *window)
{
    return view_add_window_node_with_insertion_point(view, window, 0);
}

uint32_t *view_find_window_list(struct view *view, int *window_count)
{
    *window_count = 0;

    int capacity = 13;
    uint32_t *window_list = ts_alloc_list(uint32_t, capacity);

    for (struct window_node *node = window_node_find_first_leaf(view->root); node; node = window_node_find_next_leaf(node)) {
        if (*window_count + node->window_count >= capacity) {
            ts_expand(window_list, sizeof(uint32_t) * capacity, sizeof(uint32_t) * capacity);
            capacity *= 2;
        }

        for (int i = 0; i < node->window_count; ++i) {
            window_list[(*window_count)++] = node->window_list[i];
        }
    }

    return window_list;
}

bool view_is_invalid(struct view *view)
{
    return !view_check_flag(view, VIEW_IS_VALID);
}

bool view_is_dirty(struct view *view)
{
    return view_check_flag(view, VIEW_IS_DIRTY);
}

void view_flush(struct view *view)
{
    if (view_min_size_overflow_window(view)) {
        event_loop_post(&g_event_loop, MIN_SIZE_CHECK, (void *)(intptr_t) view->sid, 0);
    }

    if (space_is_visible(view->sid)) {
        window_node_flush(view->root);
        view_clear_flag(view, VIEW_IS_DIRTY);
    } else {
        view_set_flag(view, VIEW_IS_DIRTY);
    }
}

void view_serialize(FILE *rsp, struct view *view, uint64_t flags)
{
    TIME_FUNCTION;

    if (flags == 0x0) flags |= ~flags;

    bool did_output = false;
    fprintf(rsp, "{\n");

    if (flags & SPACE_PROPERTY_ID) {
        fprintf(rsp, "\t\"id\":%lld", view->sid);
        did_output = true;
    }

    if (flags & SPACE_PROPERTY_UUID) {
        if (did_output) fprintf(rsp, ",\n");

        char *uuid = ts_cfstring_copy(view->uuid);
        fprintf(rsp, "\t\"uuid\":\"%s\"", uuid ? uuid : "<unknown>");
        did_output = true;
    }

    if (flags & SPACE_PROPERTY_INDEX) {
        if (did_output) fprintf(rsp, ",\n");

        fprintf(rsp, "\t\"index\":%d", space_manager_mission_control_index(view->sid));
        did_output = true;
    }

    if (flags & SPACE_PROPERTY_LABEL) {
        if (did_output) fprintf(rsp, ",\n");

        struct space_label *space_label = space_manager_get_label_for_space(&g_space_manager, view->sid);
        fprintf(rsp, "\t\"label\":\"%s\"", space_label ? space_label->label : "");
        did_output = true;
    }

    if (flags & SPACE_PROPERTY_TYPE) {
        if (did_output) fprintf(rsp, ",\n");

        fprintf(rsp, "\t\"type\":\"%s\"", view_type_str[view->layout]);
        did_output = true;
    }

    if (flags & SPACE_PROPERTY_DISPLAY) {
        if (did_output) fprintf(rsp, ",\n");

        fprintf(rsp, "\t\"display\":%d", display_manager_display_id_arrangement(space_display_id(view->sid)));
        did_output = true;
    }

    if (flags & SPACE_PROPERTY_WINDOWS) {
        if (did_output) fprintf(rsp, ",\n");

        int window_count = 0;
        uint32_t *window_list = space_window_list(view->sid, &window_count, true);

        fprintf(rsp, "\t\"windows\":[");
        for (int i = 0; i < window_count; ++i) {
            if (i < window_count - 1) {
                fprintf(rsp, "%d, ", window_list[i]);
            } else {
                fprintf(rsp, "%d", window_list[i]);
            }
        }
        fprintf(rsp, "]");
        did_output = true;
    }

    if (flags & SPACE_PROPERTY_FIRST_WINDOW) {
        if (did_output) fprintf(rsp, ",\n");

        struct window_node *first_leaf = window_node_find_first_leaf(view->root);
        fprintf(rsp, "\t\"first-window\":%d", first_leaf ? first_leaf->window_order[0] : 0);
        did_output = true;
    }

    if (flags & SPACE_PROPERTY_LAST_WINDOW) {
        if (did_output) fprintf(rsp, ",\n");

        struct window_node *last_leaf = window_node_find_last_leaf(view->root);
        fprintf(rsp, "\t\"last-window\":%d", last_leaf ? last_leaf->window_order[0] : 0);
        did_output = true;
    }

    if (flags & SPACE_PROPERTY_HAS_FOCUS) {
        if (did_output) fprintf(rsp, ",\n");

        fprintf(rsp, "\t\"has-focus\":%s", json_bool(view->sid == g_space_manager.current_space_id));
        did_output = true;
    }

    if (flags & SPACE_PROPERTY_IS_VISIBLE) {
        if (did_output) fprintf(rsp, ",\n");

        fprintf(rsp, "\t\"is-visible\":%s", json_bool(space_is_visible(view->sid)));
        did_output = true;
    }

    if (flags & SPACE_PROPERTY_IS_FULLSCREEN) {
        if (did_output) fprintf(rsp, ",\n");

        fprintf(rsp, "\t\"is-native-fullscreen\":%s", json_bool(space_is_fullscreen(view->sid)));
    }

    fprintf(rsp, "\n}");
}

void view_update(struct view *view)
{
    uint32_t did = space_display_id(view->sid);
    CGRect frame = display_bounds_constrained(did, false);
    view->root->area = area_from_cgrect(frame);

    if (view_check_flag(view, VIEW_ENABLE_PADDING)) {
        view->root->area.x += view->left_padding;
        view->root->area.w -= (view->left_padding + view->right_padding);
        view->root->area.y += view->top_padding;
        view->root->area.h -= (view->top_padding + view->bottom_padding);
    }

    window_node_update(view, view->root);
    view_set_flag(view, VIEW_IS_VALID);
    view_set_flag(view, VIEW_IS_DIRTY);
}

struct view *view_create(uint64_t sid)
{
    struct view *view = malloc(sizeof(struct view));
    memset(view, 0, sizeof(struct view));

    view->root = malloc(sizeof(struct window_node));
    memset(view->root, 0, sizeof(struct window_node));

    view->sid = sid;
    view->uuid = SLSSpaceCopyName(g_connection, sid);

    view_set_flag(view, VIEW_ENABLE_PADDING);
    view_set_flag(view, VIEW_ENABLE_GAP);

    if (space_is_user(view->sid)) {
        if (!view_check_flag(view, VIEW_LAYOUT))         view->layout         = g_space_manager.layout;
        if (!view_check_flag(view, VIEW_TOP_PADDING))    view->top_padding    = g_space_manager.top_padding;
        if (!view_check_flag(view, VIEW_BOTTOM_PADDING)) view->bottom_padding = g_space_manager.bottom_padding;
        if (!view_check_flag(view, VIEW_LEFT_PADDING))   view->left_padding   = g_space_manager.left_padding;
        if (!view_check_flag(view, VIEW_RIGHT_PADDING))  view->right_padding  = g_space_manager.right_padding;
        if (!view_check_flag(view, VIEW_WINDOW_GAP))     view->window_gap     = g_space_manager.window_gap;
        if (!view_check_flag(view, VIEW_AUTO_BALANCE))   view->auto_balance   = g_space_manager.auto_balance;
        if (!view_check_flag(view, VIEW_SPLIT_TYPE))     view->split_type     = g_space_manager.split_type;
        view_update(view);
    } else {
        view->layout = VIEW_FLOAT;
    }

    return view;
}

void view_clear(struct view *view)
{
    if (view->root) {
        if (view->root->left)  window_node_destroy(view->root->left);
        if (view->root->right) window_node_destroy(view->root->right);

        for (int i = 0; i < view->root->window_count; ++i) {
            window_manager_remove_managed_window(&g_window_manager, view->root->window_list[i]);
        }

        insert_feedback_destroy(view->root);
        memset(view->root, 0, sizeof(struct window_node));
        view_update(view);
    }
}

void view_destroy(struct view *view)
{
    if (view->root) {
        window_node_destroy(view->root);
    }

    if (view->uuid) {
        CFRelease(view->uuid);
    }
}
