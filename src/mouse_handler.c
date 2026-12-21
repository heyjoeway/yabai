extern struct event_loop g_event_loop;
extern volatile bool __pending_gesture;
extern volatile uint64_t __last_gesture_time;
extern volatile int __mouse_drag_seq;

static inline uint8_t mouse_mod_from_cgflags(uint32_t cgflags)
{
    uint8_t flags = 0;

    if ((cgflags & kCGEventFlagMaskAlternate)   == kCGEventFlagMaskAlternate)   flags |= MOUSE_MOD_ALT;
    if ((cgflags & kCGEventFlagMaskShift)       == kCGEventFlagMaskShift)       flags |= MOUSE_MOD_SHIFT;
    if ((cgflags & kCGEventFlagMaskCommand)     == kCGEventFlagMaskCommand)     flags |= MOUSE_MOD_CMD;
    if ((cgflags & kCGEventFlagMaskControl)     == kCGEventFlagMaskControl)     flags |= MOUSE_MOD_CTRL;
    if ((cgflags & kCGEventFlagMaskSecondaryFn) == kCGEventFlagMaskSecondaryFn) flags |= MOUSE_MOD_FN;

    return flags;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wswitch"
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static MOUSE_HANDLER(mouse_handler)
{
    struct mouse_state *mouse_state = context;

    switch (type) {
    case kCGEventTapDisabledByTimeout:
    case kCGEventTapDisabledByUserInput: {
        CFMachPortRef handle = __atomic_load_n(&mouse_state->handle, __ATOMIC_RELAXED);
        if (handle) CGEventTapEnable(handle, true);
    } break;
    case kCGEventLeftMouseDown:
    case kCGEventRightMouseDown: {
        //
        // NOTE: right button pressed while a window is being dragged with the left one: never a
        // plain right-click (releasing it would end the drag). For a floating window, resize it
        // for as long as the right button is held; a native title-bar drag is ended for the app
        // (synthetic left-up) and yabai moves the window itself from then on.
        //
        // The left button is tracked here rather than asked from the HID system state, which
        // virtual HID drivers (Karabiner, LinearMouse) can leave out of date.
        //
        if (type == kCGEventRightMouseDown && mouse_state->left_down && mouse_state->window) {
            if (mouse_state->window_floating && !mouse_state->consume_mouse_click && !mouse_state->native_drag_taken) {
                CGEventRef up = CGEventCreateMouseEvent(NULL, kCGEventLeftMouseUp, CGEventGetLocation(event), kCGMouseButtonLeft);
                if (up) {
                    CGEventTapPostEvent(proxy, up);
                    CFRelease(up);
                }
                mouse_state->native_drag_taken = true;
            }
            mouse_state->rmb_active = true;
            event_loop_post(&g_event_loop, MOUSE_DOWN, (void *) CFRetain(event), MOUSE_RMB_DURING_DRAG);
            return NULL;
        }

        if (type == kCGEventLeftMouseDown) {
            mouse_state->left_down = true;
            mouse_state->native_drag_taken = false;
            mouse_state->rmb_active = false;
        }

        uint8_t mod = mouse_mod_from_cgflags(CGEventGetFlags(event));
        event_loop_post(&g_event_loop, MOUSE_DOWN, (void *) CFRetain(event), mod);

        if (mod == mouse_state->modifier) {
            mouse_state->consume_mouse_click = true;
            mouse_state->consumed_event = (CGEventRef) CFRetain(event);
            return NULL;
        }
    } break;
    case kCGEventLeftMouseUp:
    case kCGEventRightMouseUp: {
        if (type == kCGEventRightMouseUp && mouse_state->rmb_active) {
            mouse_state->rmb_active = false;
            event_loop_post(&g_event_loop, MOUSE_UP, (void *) CFRetain(event), MOUSE_RMB_DURING_DRAG);
            return NULL;
        }

        if (type == kCGEventLeftMouseUp) mouse_state->left_down = false;

        event_loop_post(&g_event_loop, MOUSE_UP, (void *) CFRetain(event), 0);

        if (type == kCGEventLeftMouseUp && mouse_state->native_drag_taken) {
            // the app already got its (synthetic) mouse-up when yabai took the drag over
            mouse_state->native_drag_taken = false;
            mouse_state->rmb_active = false;
            return NULL;
        }

        if (mouse_state->consume_mouse_click) {
            if (!mouse_state->drag_detected) {
                CGEventTapPostEvent(proxy, mouse_state->consumed_event);
                CGEventTapPostEvent(proxy, event);
            }

            mouse_state->drag_detected = false;
            mouse_state->consume_mouse_click = false;
            CFRelease(mouse_state->consumed_event);
            return NULL;
        }
    } break;
    case kCGEventLeftMouseDragged:
    case kCGEventRightMouseDragged: {
        mouse_state->drag_detected = true;
        int seq = __atomic_add_fetch(&__mouse_drag_seq, 1, __ATOMIC_ACQ_REL);
        event_loop_post(&g_event_loop, MOUSE_DRAGGED, (void *) CFRetain(event), seq);
        if (mouse_state->native_drag_taken) return NULL;
    } break;
    case kCGEventMouseMoved: {
        uint8_t mod = mouse_mod_from_cgflags(CGEventGetFlags(event));
        if (mod == mouse_state->modifier) return event;

        event_loop_post(&g_event_loop, MOUSE_MOVED, (void *) CFRetain(event), mod);
    } break;
    case /* kCGSEventDockControl */ 30: {
        int type = CGEventGetIntegerValueField(event, /* kCGEventGestureHIDType */ 110);
        if (type == /* kIOHIDEventTypeDockSwipe */ 23) {
            int motion = CGEventGetIntegerValueField(event, /* kCGEventGestureSwipeMotion */ 123);
            if (motion == /* kCGGestureMotionHorizontal */ 1) {
                int phase = CGEventGetIntegerValueField(event, /* kCGEventGesturePhase */ 132);
                if (phase == /* kCGSGesturePhaseBegan */ 1) {
                    __atomic_store_n(&__pending_gesture, true, __ATOMIC_RELEASE);
                } else if (phase == /* kCGSGesturePhaseEnded */ 4 || phase == /* kCGSGesturePhaseCancelled */ 8) {
                    __atomic_store_n(&__pending_gesture, false, __ATOMIC_RELEASE);
                    __atomic_store_n(&__last_gesture_time, read_os_timer(), __ATOMIC_RELEASE);
                }
            }
        }
    } break;
    }

    return event;
}
#pragma clang diagnostic pop

void mouse_window_info_populate(struct mouse_state *ms, struct mouse_window_info *info)
{
    CGRect frame = ms->resize_virtual ? ms->resize_frame : ms->window->frame;

    info->dx = frame.origin.x    - ms->window_frame.origin.x;
    info->dy = frame.origin.y    - ms->window_frame.origin.y;
    info->dw = frame.size.width  - ms->window_frame.size.width;
    info->dh = frame.size.height - ms->window_frame.size.height;

    info->changed_x = info->dx != 0.0f;
    info->changed_y = info->dy != 0.0f;
    info->changed_w = info->dw != 0.0f;
    info->changed_h = info->dh != 0.0f;

    info->changed_position = info->changed_x || info->changed_y;
    info->changed_size     = info->changed_w || info->changed_h;

    //
    // NOTE: a modifier move is driven by the cursor; with the scripting addition the window is
    // moved in the window server and the app may not report the new position (or may report it
    // late), so treat any cursor movement as a pure move.
    //
    if (ms->current_action == MOUSE_MODE_MOVE && ms->move_dragged) {
        info->changed_position = true;
        info->changed_size     = false;
    }
}

//
// NOTE: drop zones of a tile: a center square (stack) and a bar along the middle of each edge
// (split), laid out so none of them overlap, at any tile size. They are drawn while a drag is
// armed, and are also where a drop lands: a drop outside them does nothing.
//
// rects: [DROP_ZONE_STACK, DROP_ZONE_NORTH, DROP_ZONE_EAST, DROP_ZONE_SOUTH, DROP_ZONE_WEST]
//
static inline float drop_zone_clamp(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

void mouse_drop_zone_rects(CGRect area, CGRect rects[DROP_ZONE_COUNT])
{
    float w = area.size.width, h = area.size.height, s = fminf(w, h);

    float margin = drop_zone_clamp(0.05f * s, 10.0f, 28.0f);   // from the tile's edge
    float gap    = drop_zone_clamp(0.04f * s,  8.0f, 20.0f);   // between zones
    float bar    = drop_zone_clamp(0.12f * s, 28.0f, 72.0f);   // edge bar thickness
    float center = drop_zone_clamp(0.26f * s, 48.0f, 180.0f);  // center square side

    // the center square and two opposite bars must fit across the short side
    float room = 0.5f * s - margin - gap;
    if (bar + 0.5f * center > room) {
        float k = room > 0 ? room / (bar + 0.5f * center) : 0.0f;
        bar *= k;
        center *= k;
    }

    // bars stop short of the corners, so neighbouring bars never touch
    float h_len = fminf(drop_zone_clamp(0.36f * w, 64.0f, 360.0f), w - 2.0f * (margin + bar + gap));
    float v_len = fminf(drop_zone_clamp(0.36f * h, 64.0f, 360.0f), h - 2.0f * (margin + bar + gap));
    if (h_len < 0) h_len = 0;
    if (v_len < 0) v_len = 0;

    float cx = area.origin.x + 0.5f * w, cy = area.origin.y + 0.5f * h;
    float x0 = area.origin.x, y0 = area.origin.y, x1 = x0 + w, y1 = y0 + h;

    rects[DROP_ZONE_STACK] = CGRectMake(cx - 0.5f * center, cy - 0.5f * center, center, center);
    rects[DROP_ZONE_NORTH] = CGRectMake(cx - 0.5f * h_len, y0 + margin, h_len, bar);
    rects[DROP_ZONE_SOUTH] = CGRectMake(cx - 0.5f * h_len, y1 - margin - bar, h_len, bar);
    rects[DROP_ZONE_WEST]  = CGRectMake(x0 + margin, cy - 0.5f * v_len, bar, v_len);
    rects[DROP_ZONE_EAST]  = CGRectMake(x1 - margin - bar, cy - 0.5f * v_len, bar, v_len);
}

//
// NOTE: a zone takes the cursor a little outside its drawn edge (less than half the gap, so
// neighbouring zones still never overlap).
//
int mouse_drop_zone_at_point(CGRect area, CGPoint point)
{
    CGRect rects[DROP_ZONE_COUNT];
    mouse_drop_zone_rects(area, rects);
    float slop = 0.35f * drop_zone_clamp(0.04f * fminf(area.size.width, area.size.height), 8.0f, 20.0f);
    for (int i = 0; i < DROP_ZONE_COUNT; ++i) {
        if (rects[i].size.width <= 0 || rects[i].size.height <= 0) continue;
        if (CGRectContainsPoint(CGRectInset(rects[i], -slop, -slop), point)) return i;
    }
    return -1;
}

CGRect mouse_drop_zone_area(struct window *window)
{
    struct view *view = window_manager_find_managed_window(&g_window_manager, window);
    struct window_node *node = view ? view_find_window_node(view, window->id) : NULL;
    if (!node) return window->frame;
    struct area a = node->zoom ? node->zoom->area : node->area;
    return CGRectMake(a.x, a.y, a.w, a.h);
}

enum mouse_drop_action mouse_determine_drop_action(struct mouse_state *ms, struct window_node *src_node, struct window *dst_window, CGPoint point)
{
    //
    // NOTE: src_node is NULL when the dragged window is floating; treat it as a lone window.
    //
    int src_window_count = src_node ? src_node->window_count : 1;

    //
    // NOTE: mouse_drop_threshold: a tiled window dragged less than this far from where the
    // button went down shows and takes no drop zone, so a small accidental drag snaps back.
    //
    if (src_node && ms->drop_threshold > 0) {
        float dx = point.x - ms->down_location.x;
        float dy = point.y - ms->down_location.y;
        if (dx*dx + dy*dy < (float) ms->drop_threshold * (float) ms->drop_threshold) return MOUSE_DROP_ACTION_NONE;
    }

    switch (mouse_drop_zone_at_point(mouse_drop_zone_area(dst_window), point)) {
    case DROP_ZONE_STACK: {
        if (src_window_count == 1) {
            return ms->drop_action == MOUSE_MODE_STACK ? MOUSE_DROP_ACTION_STACK : MOUSE_DROP_ACTION_SWAP;
        } else if (window_node_contains_window(src_node, dst_window->id)) {
            //
            // NOTE: dropping a stacked window onto the center of its own stack does nothing;
            // only the edges split the stack.
            //
            return MOUSE_DROP_ACTION_NONE;
        } else {
            //
            // NOTE: a window taken out of a stack, dropped on the center of another window, moves
            // into that window's stack (swapping a whole stack for one window would be surprising).
            //
            return MOUSE_DROP_ACTION_STACK;
        }
    } break;
    case DROP_ZONE_NORTH: return MOUSE_DROP_ACTION_WARP_TOP;
    case DROP_ZONE_EAST:  return MOUSE_DROP_ACTION_WARP_RIGHT;
    case DROP_ZONE_SOUTH: return MOUSE_DROP_ACTION_WARP_BOTTOM;
    case DROP_ZONE_WEST:  return MOUSE_DROP_ACTION_WARP_LEFT;
    }

    return MOUSE_DROP_ACTION_NONE;
}

void mouse_drop_action_stack(struct window_manager *wm, struct view *src_view, struct window *src_window, struct view *dst_view, struct window *dst_window)
{
    space_manager_untile_window(src_view, src_window);
    window_manager_remove_managed_window(wm, src_window->id);

    struct window_node *dst_node = view_find_window_node(dst_view, dst_window->id);
    if (dst_node->window_count+1 < NODE_MAX_WINDOW_COUNT) {
        view_stack_window_node(dst_node, src_window);
        window_manager_add_managed_window(wm, src_window, dst_view);
        window_manager_adjust_layer(src_window, LAYER_BELOW);
        scripting_addition_order_window(src_window->id, 1, 0); // front: it is the stack's top window now

        if (g_space_manager.stack_tab_height > 0) {
            window_node_restack(dst_view, dst_node);
        } else if (dst_node->zoom) {
            window_manager_animate_window((struct window_capture) { src_window, dst_node->zoom->area.x, dst_node->zoom->area.y, dst_node->zoom->area.w, dst_node->zoom->area.h });
        } else {
            window_manager_animate_window((struct window_capture) { src_window, dst_node->area.x, dst_node->area.y, dst_node->area.w, dst_node->area.h });
        }
    }
}

void mouse_drop_action_swap(struct window_manager *wm, struct view *src_view, struct window_node *src_node, struct window *src_window, struct view *dst_view, struct window_node *dst_node, struct window *dst_window)
{
    if (window_node_contains_window(src_node, src_view->insertion_point)) {
        src_view->insertion_point = dst_window->id;
    } else if (window_node_contains_window(dst_node, dst_view->insertion_point)) {
        dst_view->insertion_point = src_window->id;
    }

    window_node_swap_window_list(src_node, dst_node);

    if (src_view->sid != dst_view->sid) {
        for (int i = 0; i < src_node->window_count; ++i) {
            window_manager_remove_managed_window(wm, src_node->window_list[i]);
            window_manager_add_managed_window(wm, window_manager_find_window(wm, src_node->window_list[i]), src_view);
        }

        for (int i = 0; i < dst_node->window_count; ++i) {
            window_manager_remove_managed_window(wm, dst_node->window_list[i]);
            window_manager_add_managed_window(wm, window_manager_find_window(wm, dst_node->window_list[i]), dst_view);
        }
    }

    struct window_capture *window_list = NULL;
    window_node_capture_windows(src_node, &window_list);
    window_node_capture_windows(dst_node, &window_list);
    window_manager_animate_window_list(window_list, ts_buf_len(window_list));
}

void mouse_drop_action_warp(struct window_manager *wm, struct view *src_view, struct window_node *src_node, struct window *src_window, struct view *dst_view, struct window_node *dst_node, struct window *dst_window, enum window_node_split split, enum window_node_child child)
{
    if ((src_node->parent && dst_node->parent) &&
        (src_node->parent == dst_node->parent) &&
        (src_node->window_count == 1)) {
        if (dst_node->parent->split == split) {
            mouse_drop_action_swap(wm, src_view, src_node, src_window, dst_view, dst_node, dst_window);
            return;
        } else {
            dst_node->parent->split = split;
            dst_node->parent->child = child;
        }
    } else {
        dst_node->split = split;
        dst_node->child = child;
    }

    struct window_node *src_node_rm = view_remove_window_node(src_view, src_window);
    window_manager_remove_managed_window(wm, src_window->id);
    window_manager_purify_window(wm, src_window);

    struct window_node *src_node_add = view_add_window_node_with_insertion_point(dst_view, src_window, dst_window->id);
    window_manager_add_managed_window(wm, src_window, dst_view);

    struct window_capture *window_list = NULL;

    if (src_node_rm) {
        window_node_capture_windows(src_node_rm, &window_list);
    }

    //
    // NOTE: src_node_rm is NULL when the window came out of a stack (no node was removed).
    // If the stack was the root, src_node_add->parent is also NULL; don't let NULL == NULL
    // skip the re-layout of the newly split node.
    //
    if (!src_node_rm || (src_node_rm != src_node_add && src_node_rm != src_node_add->parent)) {
        window_node_capture_windows(src_node_add, &window_list);
    }

    window_manager_animate_window_list(window_list, ts_buf_len(window_list));
}

bool mouse_window_can_tile_from_float(struct window *window)
{
    if (!window_check_flag(window, WINDOW_FLOAT))      return false;
    if (!window_manager_is_window_eligible(window))   return false;
    if (window_is_sticky(window->id))                 return false;
    if (window_check_flag(window, WINDOW_MINIMIZE))   return false;
    if (window->application->is_hidden)               return false;

    return (window_is_standard(window) && window_level_is_standard(window) && window_can_move(window)) || window_check_rule_flag(window, WINDOW_RULE_MANAGED);
}

//
// NOTE: tile a floating window by dropping it on a tiled window. The center joins that
// window's stack (regardless of mouse_drop_action); an edge splits beside it.
//
void mouse_drop_floating_window(struct window_manager *wm, struct view *dst_view, struct window_node *dst_node, struct window *src_window, struct window *dst_window, enum mouse_drop_action action)
{
    if (action == MOUSE_DROP_ACTION_NONE) return;

    if (action == MOUSE_DROP_ACTION_STACK || action == MOUSE_DROP_ACTION_SWAP) {
        if (dst_node->window_count+1 >= NODE_MAX_WINDOW_COUNT) return;

        window_clear_flag(src_window, WINDOW_FLOAT);
        view_stack_window_node(dst_node, src_window);
        window_manager_add_managed_window(wm, src_window, dst_view);
        window_manager_adjust_layer(src_window, LAYER_BELOW);
        scripting_addition_order_window(src_window->id, 1, 0); // front: it is the stack's top window now

        if (g_space_manager.stack_tab_height > 0) {
            window_node_restack(dst_view, dst_node);
        } else {
            struct area area = dst_node->zoom ? dst_node->zoom->area : dst_node->area;
            window_manager_animate_window((struct window_capture) { src_window, area.x, area.y, area.w, area.h });
        }
        return;
    }

    switch (action) {
    case MOUSE_DROP_ACTION_WARP_TOP:    { dst_node->split = SPLIT_X; dst_node->child = CHILD_FIRST;  } break;
    case MOUSE_DROP_ACTION_WARP_RIGHT:  { dst_node->split = SPLIT_Y; dst_node->child = CHILD_SECOND; } break;
    case MOUSE_DROP_ACTION_WARP_BOTTOM: { dst_node->split = SPLIT_X; dst_node->child = CHILD_SECOND; } break;
    case MOUSE_DROP_ACTION_WARP_LEFT:   { dst_node->split = SPLIT_Y; dst_node->child = CHILD_FIRST;  } break;
    default: return;
    }

    window_clear_flag(src_window, WINDOW_FLOAT);
    window_manager_adjust_layer(src_window, LAYER_BELOW);
    struct window_node *node = view_add_window_node_with_insertion_point(dst_view, src_window, dst_window->id);
    window_manager_add_managed_window(wm, src_window, dst_view);

    if (node) {
        struct window_capture *window_list = NULL;
        window_node_capture_windows(node, &window_list);
        window_manager_animate_window_list(window_list, ts_buf_len(window_list));
    }
}

//
// NOTE: "aero snap": the cursor touching the left/right/top edge of a display (with no other
// display beyond that edge) snaps the window there when dropped.
//
#define SNAP_EDGE_THRESHOLD 3.0f

//
// NOTE: SLSCopyBestManagedDisplayForPoint (display_manager_point_display_id) returns the
// *nearest* display even for points outside every display, so it can't tell us whether a
// screen edge has a neighbouring display. CGGetDisplaysWithPoint returns 0 displays there.
//
static bool point_is_on_a_display(CGPoint point)
{
    uint32_t count = 0;
    CGGetDisplaysWithPoint(point, 0, NULL, &count);
    return count > 0;
}

bool mouse_double_click_pending(struct mouse_state *ms, uint32_t wid)
{
    if (!ms->dblclick_wid || ms->dblclick_wid != wid) return false;
    float elapsed = (float) (read_os_timer() - ms->dblclick_time) / (float) read_os_freq();
    return elapsed <= 1.0f;
}

enum mouse_snap_zone mouse_determine_snap_zone(CGPoint point, struct view **dst_view, uint32_t *did)
{
    *did = display_manager_point_display_id(point);
    if (!*did) return MOUSE_SNAP_NONE;

    *dst_view = space_manager_find_view(&g_space_manager, display_space_id(*did));
    if (!*dst_view) return MOUSE_SNAP_NONE;

    CGRect b = CGDisplayBounds(*did);
    float left   = b.origin.x;
    float right  = b.origin.x + b.size.width - 1.0f;
    float top    = b.origin.y;

    enum mouse_snap_zone zone = MOUSE_SNAP_NONE;

    if (point.x <= left + SNAP_EDGE_THRESHOLD && !point_is_on_a_display((CGPoint) { left - 2.0f, point.y })) {
        zone = MOUSE_SNAP_LEFT;
    } else if (point.x >= right - SNAP_EDGE_THRESHOLD && !point_is_on_a_display((CGPoint) { right + 2.0f, point.y })) {
        zone = MOUSE_SNAP_RIGHT;
    } else if (point.y <= top + SNAP_EDGE_THRESHOLD && !point_is_on_a_display((CGPoint) { point.x, top - 2.0f })) {
        zone = MOUSE_SNAP_TOP;
    }

    if ((zone == MOUSE_SNAP_LEFT || zone == MOUSE_SNAP_RIGHT) && (*dst_view)->layout != VIEW_BSP) {
        zone = MOUSE_SNAP_NONE;
    }

    return zone;
}

//
// NOTE: the leaf with the most screen area (ties: more windows) that can take another window,
// ignoring a leaf that holds only exclude_wid (the window being dragged).
//
struct window_node *mouse_largest_stack(struct view *view, uint32_t exclude_wid)
{
    struct window_node *best = NULL;
    for (struct window_node *node = window_node_find_first_leaf(view->root); node; node = window_node_find_next_leaf(node)) {
        if (node->window_count == 0 || node->window_count+1 >= NODE_MAX_WINDOW_COUNT) continue;
        if (node->window_count == 1 && node->window_list[0] == exclude_wid)          continue;
        float node_area = node->area.w * node->area.h;
        float best_area = best ? best->area.w * best->area.h : 0.0f;
        if (!best || node_area > best_area || (node_area == best_area && node->window_count > best->window_count)) best = node;
    }
    return best;
}

void mouse_drop_snap(struct space_manager *sm, struct window_manager *wm, struct view *src_view, struct window *window, struct view *dst_view, uint32_t did, enum mouse_snap_zone zone)
{
    (void) sm; (void) did;

    if (zone == MOUSE_SNAP_TOP) {
        //
        // NOTE: "aero snap" top: join the largest stack (the leaf with the most screen area) in
        // the foreground. An empty layout gets the window as its root.
        //
        // The target is picked before untiling, matching the drag preview. Removing the window
        // can merge nodes, so remember another window of the target rather than the node.
        //
        struct window_node *target = mouse_largest_stack(dst_view, window->id);
        uint32_t target_wid = 0;
        for (int i = 0; target && i < target->window_count && !target_wid; ++i) {
            if (target->window_order[i] != window->id) target_wid = target->window_order[i];
        }

        if (src_view) {
            space_manager_untile_window(src_view, window);
            window_manager_remove_managed_window(wm, window->id);
            window_manager_purify_window(wm, window);
        } else {
            window_clear_flag(window, WINDOW_FLOAT);
        }

        window_manager_adjust_layer(window, LAYER_BELOW);

        struct window_node *best = target_wid ? view_find_window_node(dst_view, target_wid) : NULL;

        if (best) {
            view_stack_window_node(best, window);
            window_manager_add_managed_window(wm, window, dst_view);
            scripting_addition_order_window(window->id, 1, best->window_order[1]);

            if (g_space_manager.stack_tab_height > 0) {
                window_node_restack(dst_view, best);
            } else {
                struct area area = best->zoom ? best->zoom->area : best->area;
                window_manager_animate_window((struct window_capture) { window, area.x, area.y, area.w, area.h });
            }
        } else {
            view_add_window_node(dst_view, window);
            window_manager_add_managed_window(wm, window, dst_view);
            view_flush(dst_view);
        }

        if (wm->focused_window_id != window->id) {
            window_manager_focus_window_with_raise(&window->application->psn, window->id, window->ref);
        }
        return;
    }

    if (zone != MOUSE_SNAP_LEFT && zone != MOUSE_SNAP_RIGHT) return;

    if (src_view && src_view == dst_view && src_view->layout != VIEW_FLOAT) {
        //
        // NOTE: re-tiling on the same space: take the window out without flushing, so the other
        // windows go straight to their final place in the one flush below instead of first
        // growing into the space it left.
        //
        window_manager_adjust_layer(window, LAYER_NORMAL);
        view_remove_window_node(src_view, window);
        window_manager_remove_managed_window(wm, window->id);
        window_manager_purify_window(wm, window);
    } else if (src_view) {
        space_manager_untile_window(src_view, window);
        window_manager_remove_managed_window(wm, window->id);
        window_manager_purify_window(wm, window);
    } else {
        window_clear_flag(window, WINDOW_FLOAT);
    }

    window_manager_adjust_layer(window, LAYER_BELOW);
    view_add_window_node_at_root_side(dst_view, window, zone == MOUSE_SNAP_LEFT ? CHILD_FIRST : CHILD_SECOND);
    window_manager_add_managed_window(wm, window, dst_view);
    view_flush(dst_view);
}

void mouse_drop_no_target(struct space_manager *sm, struct window_manager *wm, struct view *src_view, struct view *dst_view, struct window *window, struct window_node *node)
{
    if (src_view->sid == dst_view->sid) {
        // back into its own place: no crossfade
        float crossfade = g_window_manager.window_animation_crossfade;
        g_window_manager.window_animation_crossfade = 0.0f;
        window_node_flush(node);
        g_window_manager.window_animation_crossfade = crossfade;
    } else {
        space_manager_untile_window(src_view, window);
        window_manager_remove_managed_window(wm, window->id);
        window_manager_purify_window(wm, window);

        struct view *view = space_manager_tile_window_on_space(sm, window, dst_view->sid);
        window_manager_add_managed_window(wm, window, view);
    }
}

void mouse_drop_try_adjust_bsp_grid(struct window_manager *wm, struct view *view, struct window *window, struct mouse_window_info *info)
{
    bool success = true;

    if (view->layout != VIEW_BSP) {
        success = false;
        goto end;
    }

    if (info->changed_position) {
        uint8_t direction = 0;
        if (info->changed_x) direction |= HANDLE_LEFT;
        if (info->changed_y) direction |= HANDLE_TOP;
        if (window_manager_resize_window_relative(wm, window, direction, info->dx, info->dy, true) == WINDOW_OP_ERROR_INVALID_DST_NODE) {
            success = false;
        }
    }

    if (info->changed_size) {
        uint8_t direction = 0;
        if (info->changed_w && !info->changed_x) direction |= HANDLE_RIGHT;
        if (info->changed_h && !info->changed_y) direction |= HANDLE_BOTTOM;
        if (window_manager_resize_window_relative(wm, window, direction, info->dw, info->dh, true) == WINDOW_OP_ERROR_INVALID_DST_NODE) {
            success = false;
        }
    }

end:
    if (!success) {
        struct window_node *node = view_find_window_node(view, window->id);
        if (node) window_node_flush(node);
    }
}

void mouse_state_init(struct mouse_state *state)
{
    state->modifier    = MOUSE_MOD_FN;
    state->action1     = MOUSE_MODE_MOVE;
    state->action2     = MOUSE_MODE_RESIZE;
    state->drop_action = MOUSE_MODE_SWAP;
    state->drop_float  = false;
    state->shake_cooldown = 1.0f;
}

bool mouse_handler_begin(struct mouse_state *mouse_state, uint32_t mask)
{
    if (mouse_state->handle) return true;

    mouse_state->handle = CGEventTapCreate(kCGHIDEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault, mask, mouse_handler, mouse_state);
    if (!mouse_state->handle) return false;

    if (!CGEventTapIsEnabled(mouse_state->handle)) {
        CFMachPortInvalidate(mouse_state->handle);
        CFRelease(mouse_state->handle);
        return false;
    }

    mouse_state->runloop_source = CFMachPortCreateRunLoopSource(NULL, mouse_state->handle, 0);
    CFRunLoopAddSource(CFRunLoopGetMain(), mouse_state->runloop_source, kCFRunLoopCommonModes);

    return true;
}

void mouse_handler_end(struct mouse_state *mouse_state)
{
    if (!mouse_state->handle) return;

    CGEventTapEnable(mouse_state->handle, false);
    CFMachPortInvalidate(mouse_state->handle);
    CFRunLoopRemoveSource(CFRunLoopGetMain(), mouse_state->runloop_source, kCFRunLoopCommonModes);
    CFRelease(mouse_state->runloop_source);
    CFRelease(mouse_state->handle);
    __atomic_store_n(&mouse_state->handle, NULL, __ATOMIC_RELEASE);
}
