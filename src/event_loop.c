extern struct event_loop g_event_loop;
extern struct process_manager g_process_manager;
extern struct display_manager g_display_manager;
extern struct space_manager g_space_manager;
extern struct window_manager g_window_manager;
extern struct mouse_state g_mouse_state;
extern enum mission_control_mode g_mission_control_mode;
extern uint64_t g_mission_control_sid;
extern int g_connection;
extern void *g_workspace_context;
extern int g_layer_below_window_level;
volatile bool __pending_window_focus;
volatile bool __pending_gesture;
volatile bool __pending_synthesized_gesture;
volatile uint64_t __last_gesture_time;
volatile uint64_t __last_cmd_tab_time;
volatile int __mouse_drag_seq;

static void update_window_notifications(void)
{
    int window_count = 0;
    uint32_t window_list[1024] = {0};

    if (workspace_is_macos_sequoia() || workspace_is_macos_tahoe() || workspace_is_macos_goldengate()) {
        // NOTE(asmvik): Subscribe to all windows because of window_destroyed (and ordered) notifications
        table_for (struct window *window, g_window_manager.window, {
            window_list[window_count++] = window->id;
        })
    } else {
        // NOTE(asmvik): Subscribe to windows that have a feedback_border because of window_ordered notifications
        table_for (struct window_node *node, g_window_manager.insert_feedback, {
            window_list[window_count++] = node->window_order[0];
        })
    }

    SLSRequestNotificationsForWindows(g_connection, window_list, window_count);
}

static void window_did_receive_focus(struct window_manager *wm, struct mouse_state *ms, struct window *window)
{
    struct window *focused_window = window_manager_find_window(wm, wm->focused_window_id);
    if (focused_window && focused_window != window && window_space(focused_window->id) == window_space(window->id)) {
        window_manager_set_window_opacity(wm, focused_window, g_window_manager.normal_window_opacity);
    }

    window_manager_set_window_opacity(wm, window, wm->active_window_opacity);

    if (wm->focused_window_id != window->id) {
        if (ms->ffm_window_id != window->id) {
            window_manager_center_mouse(wm, window);
        }

        wm->last_window_id = wm->focused_window_id;
    }

    wm->focused_window_id = window->id;
    wm->focused_window_psn = window->application->psn;
    ms->ffm_window_id = 0;

    struct view *view = window_manager_find_managed_window(&g_window_manager, window);
    if (!view) return;

    window_manager_stack_covering_windows(wm, view, window);

    struct window_node *node = view_find_window_node(view, window->id);
    if (node->window_count <= 1) return;

    for (int i = 0; i < node->window_count; ++i) {
        if (node->window_order[i] != window->id) continue;

        memmove(node->window_order + 1, node->window_order, sizeof(uint32_t) * i);
        node->window_order[0] = window->id;

        break;
    }

    if (g_space_manager.stack_tab_height > 0) window_node_restack(view, node);
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
// apps that size in steps (terminal cells) may overshoot a little; that is not a minimum
#define MIN_SIZE_SLACK 24

static EVENT_HANDLER(APPLICATION_LAUNCHED)
{
    struct process *process = context;

    if (__atomic_load_n(&process->terminated, __ATOMIC_RELAXED)) {
        debug("%s: %s (%d) terminated during launch\n", __FUNCTION__, process->name, process->pid);
        window_manager_remove_lost_front_switched_event(&g_window_manager, process->pid);
        return;
    }

    if (!__atomic_load_n(&process->ns_application, __ATOMIC_RELAXED)) {
        debug("%s: %s (%d) missing ns_application. fetching..\n", __FUNCTION__, process->name, process->pid);
        __atomic_store_n(&process->ns_application, workspace_application_create_running_ns_application(process), __ATOMIC_RELEASE);

        if (!__atomic_load_n(&process->ns_application, __ATOMIC_RELAXED)) {
            debug("%s: %s (%d) unable to fetch ns_application..\n", __FUNCTION__, process->name, process->pid);

            __block ProcessSerialNumber psn = process->psn;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 0.1f * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
                struct process *_process = process_manager_find_process(&g_process_manager, &psn);
                if (_process) event_loop_post(&g_event_loop, APPLICATION_LAUNCHED, _process, 0);
            });

            return;
        }
    }

    if (!workspace_application_is_finished_launching(process)) {
        debug("%s: %s (%d) is not finished launching, subscribing to finishedLaunching changes\n", __FUNCTION__, process->name, process->pid);
        workspace_application_observe_finished_launching(g_workspace_context, process);

        //
        // NOTE(asmvik): Do this again in case of race-conditions between the previous check and key-value observation subscription.
        // Not actually sure if this can happen in practice..
        //

        if (workspace_application_is_finished_launching(process)) {
            @try {
                NSRunningApplication *application = __atomic_load_n(&process->ns_application, __ATOMIC_RELAXED);
                if (application && [application observationInfo]) {
                    [application removeObserver:g_workspace_context forKeyPath:@"finishedLaunching" context:process];
                }
            } @catch (NSException * __unused exception) {}
        } else { return; }
    }

    if (!workspace_application_is_observable(process)) {
        debug("%s: %s (%d) is not observable, subscribing to activationPolicy changes\n", __FUNCTION__, process->name, process->pid);
        workspace_application_observe_activation_policy(g_workspace_context, process);

        //
        // NOTE(asmvik): Do this again in case of race-conditions between the previous check and key-value observation subscription.
        // Not actually sure if this can happen in practice..
        //

        if (workspace_application_is_observable(process)) {
            @try {
                NSRunningApplication *application = __atomic_load_n(&process->ns_application, __ATOMIC_RELAXED);
                if (application && [application observationInfo]) {
                    [application removeObserver:g_workspace_context forKeyPath:@"activationPolicy" context:process];
                }
            } @catch (NSException * __unused exception) {}
        } else { return; }
    }

    //
    // NOTE(asmvik): If we somehow receive a duplicate launched event due to the subscription-timing-mess above,
    // simply ignore the event..
    //

    struct application *application = window_manager_find_application(&g_window_manager, process->pid);
    if (application) { return; } else { application = application_create(process); }

    if (!application_observe(application)) {
        bool ax_retry = application->ax_retry;

        application_unobserve(application);
        application_destroy(application);
        debug("%s: could not observe notifications for %s (%d) (%d)\n", __FUNCTION__, process->name, process->pid, ax_retry);

        if (ax_retry) {
            __block ProcessSerialNumber psn = process->psn;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 0.1f * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
                struct process *_process = process_manager_find_process(&g_process_manager, &psn);
                if (_process) event_loop_post(&g_event_loop, APPLICATION_LAUNCHED, _process, 0);
            });
        }

        return;
    }

    if (window_manager_find_lost_front_switched_event(&g_window_manager, process->pid)) {
        event_loop_post(&g_event_loop, APPLICATION_FRONT_SWITCHED, process, 0);
        window_manager_remove_lost_front_switched_event(&g_window_manager, process->pid);
    }

    debug("%s: %s (%d)\n", __FUNCTION__, process->name, process->pid);
    window_manager_add_application(&g_window_manager, application);
    event_signal_push(SIGNAL_APPLICATION_LAUNCHED, application);

    int window_count;
    struct window **window_list = window_manager_add_application_windows(&g_space_manager, &g_window_manager, application, &window_count);
    uint32_t prev_window_id = g_window_manager.focused_window_id;

    uint64_t sid;
    bool default_origin = g_window_manager.window_origin_mode == WINDOW_ORIGIN_DEFAULT;

    if (!default_origin) {
        if (g_window_manager.window_origin_mode == WINDOW_ORIGIN_FOCUSED) {
            sid = g_space_manager.current_space_id;
        } else /* if (g_window_manager.window_origin_mode == WINDOW_ORIGIN_CURSOR) */ {
            sid = space_manager_cursor_space();
        }
    }

    int view_count = 0;
    struct view **view_list = ts_alloc_list(struct view *, window_count);

    for (int i = 0; i < window_count; ++i) {
        struct window *window = window_list[i];

        if (window_manager_should_manage_window(window) && !window_manager_find_managed_window(&g_window_manager, window)) {
            if (default_origin) sid = window_space(window->id);

            struct view *view = space_manager_find_view(&g_space_manager, sid);
            if (view->layout != VIEW_FLOAT) {
                //
                // @cleanup
                //
                // :AXBatching
                //
                // NOTE(asmvik): Batch all operations and mark the view as dirty so that we can perform a single flush,
                // making sure that each window is only moved and resized a single time, when the final layout has been computed.
                // This is necessary to make sure that we do not call the AX API for each modification to the tree.
                //

                window_manager_adjust_layer(window, LAYER_BELOW);
                view_add_window_node_with_insertion_point(view, window, prev_window_id);
                window_manager_add_managed_window(&g_window_manager, window, view);

                view_set_flag(view, VIEW_IS_DIRTY);
                view_list[view_count++] = view;

                prev_window_id = window->id;
            }
        }

        if (window_manager_is_window_eligible(window)) {
            event_signal_push(SIGNAL_WINDOW_CREATED, window);
        }
    }

    //
    // @cleanup
    //
    // :AXBatching
    //
    // NOTE(asmvik): Flush previously batched operations if the view is marked as dirty.
    // This is necessary to make sure that we do not call the AX API for each modification to the tree.
    //

    for (int i = 0; i < view_count; ++i) {
        struct view *view = view_list[i];
        if (!space_is_visible(view->sid)) continue;
        if (!view_is_dirty(view))         continue;

        window_node_flush(view->root);
        view_clear_flag(view, VIEW_IS_DIRTY);
    }

    if (workspace_is_macos_sequoia() || workspace_is_macos_tahoe() || workspace_is_macos_goldengate()) {
        update_window_notifications();
    }
}

static EVENT_HANDLER(APPLICATION_TERMINATED)
{
    struct process *process = context;
    struct application *application = window_manager_find_application(&g_window_manager, process->pid);

    if (!application) {
        debug("%s: %s (%d) (not observed)\n", __FUNCTION__, process->name, process->pid);
        goto out;
    }

    debug("%s: %s (%d)\n", __FUNCTION__, process->name, process->pid);
    event_signal_push(SIGNAL_APPLICATION_TERMINATED, application);
    window_manager_remove_application(&g_window_manager, application->pid);

    for (int i = 0; i < buf_len(g_window_manager.applications_to_refresh); ++i) {
        if (application == g_window_manager.applications_to_refresh[i]) {
            buf_del(g_window_manager.applications_to_refresh, i);
            break;
        }
    }

    int window_count;
    struct window **window_list = window_manager_find_application_windows(&g_window_manager, application, &window_count);

    int view_count = 0;
    struct view **view_list = ts_alloc_list(struct view *, window_count);

    for (int i = 0; i < window_count; ++i) {
        struct window *window = window_list[i];

        if (!__sync_bool_compare_and_swap(&window->id_ptr, &window->id, NULL)) {
            window->application = NULL;
            continue;
        }

        struct view *view = window_manager_find_managed_window(&g_window_manager, window);
        if (view) {

            //
            // @cleanup
            //
            // :AXBatching
            //
            // NOTE(asmvik): Batch all operations and mark the view as dirty so that we can perform a single flush,
            // making sure that each window is only moved and resized a single time, when the final layout has been computed.
            // This is necessary to make sure that we do not call the AX API for each modification to the tree.
            //

            view_remove_window_node(view, window);
            window_manager_remove_managed_window(&g_window_manager, window->id);

            view_set_flag(view, VIEW_IS_DIRTY);
            view_list[view_count++] = view;
        }

        if (g_mouse_state.window == window) g_mouse_state.window = NULL;
        if (g_mouse_state.ffm_window_id == window->id) g_mouse_state.ffm_window_id = 0;

        if (window->is_eligible) {
            event_signal_push(SIGNAL_WINDOW_DESTROYED, window);
        }

        window_manager_remove_scratchpad_for_window(&g_window_manager, window, false);
        window_manager_remove_window(&g_window_manager, window->id);
        window_unobserve(window);
        window_destroy(window);
    }

    application_unobserve(application);
    application_destroy(application);

    //
    // @cleanup
    //
    // :AXBatching
    //
    // NOTE(asmvik): Flush previously batched operations if the view is marked as dirty.
    // This is necessary to make sure that we do not call the AX API for each modification to the tree.
    //

    for (int i = 0; i < view_count; ++i) {
        struct view *view = view_list[i];
        if (!space_is_visible(view->sid)) continue;
        if (!view_is_dirty(view))         continue;

        window_node_flush(view->root);
        view_clear_flag(view, VIEW_IS_DIRTY);
    }

    if (workspace_is_macos_sequoia() || workspace_is_macos_tahoe() || workspace_is_macos_goldengate()) {
        update_window_notifications();
    }

out:
    process_destroy(process);
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static EVENT_HANDLER(APPLICATION_FRONT_SWITCHED)
{
    struct process *process = context;
    struct application *application = window_manager_find_application(&g_window_manager, process->pid);

    if (!application) {
        window_manager_add_lost_front_switched_event(&g_window_manager, process->pid);
        return;
    }

    if (g_space_manager.skip_window_focus_animation) {
        uint64_t psn_sid = process_manager_active_space_for_psn(application->connection);

        uint64_t last_cmd_tab_time = __atomic_load_n(&__last_cmd_tab_time, __ATOMIC_RELAXED);
        float dt = ((float) read_os_timer() - last_cmd_tab_time) * (1000.0f / (float)read_os_freq());
        if (dt > 1500.0f) {
            CFTypeRef dummy = NULL;
            AXUIElementCopyAttributeValue(application->ref, CFSTR("__fence"), &dummy);
        }

        if (__atomic_load_n(&__pending_window_focus, __ATOMIC_RELAXED) == false) {
            if (psn_sid && !space_is_visible(psn_sid)) {
                SLSSpaceSetFrontPSN(g_connection, psn_sid, process->psn);
                space_manager_focus_space_using_gesture(space_display_id(psn_sid), psn_sid);
            }
        }
    }

    struct application *deactivated_application = window_manager_find_application(&g_window_manager, g_process_manager.front_pid);
    if (deactivated_application) event_signal_push(SIGNAL_APPLICATION_DEACTIVATED, deactivated_application);

    debug("%s: %s (%d)\n", __FUNCTION__, process->name, process->pid);
    event_signal_push(SIGNAL_APPLICATION_ACTIVATED, application);
    g_process_manager.switch_event_time = GetCurrentEventTime();
    g_process_manager.last_front_pid = g_process_manager.front_pid;
    g_process_manager.front_pid = process->pid;
    event_signal_push(SIGNAL_APPLICATION_FRONT_SWITCHED, NULL);

    for (int i = 0; i < buf_len(g_window_manager.applications_to_refresh); ++i) {
        if (application == g_window_manager.applications_to_refresh[i]) {
            debug("%s: %s has windows that are not yet resolved\n", __FUNCTION__, application->name);
            window_manager_add_existing_application_windows(&g_space_manager, &g_window_manager, application, i);
            break;
        }
    }

    uint32_t application_focused_window_id = application_focused_window(application);
    if (!application_focused_window_id) {
        struct window *focused_window = window_manager_find_window(&g_window_manager, g_window_manager.focused_window_id);
        if (focused_window) {
            window_manager_set_window_opacity(&g_window_manager, focused_window, g_window_manager.normal_window_opacity);
        }

        g_window_manager.last_window_id = g_window_manager.focused_window_id;
        g_window_manager.focused_window_id = 0;
        g_window_manager.focused_window_psn = application->psn;
        g_mouse_state.ffm_window_id = 0;
        return;
    }

    struct window *window = window_manager_find_window(&g_window_manager, application_focused_window_id);
    if (!window) {
        struct window *focused_window = window_manager_find_window(&g_window_manager, g_window_manager.focused_window_id);
        if (focused_window) {
            window_manager_set_window_opacity(&g_window_manager, focused_window, g_window_manager.normal_window_opacity);
        }

        window_manager_add_lost_focused_event(&g_window_manager, application_focused_window_id);
        return;
    }

    window_did_receive_focus(&g_window_manager, &g_mouse_state, window);
    event_signal_push(SIGNAL_WINDOW_FOCUSED, window);
    __atomic_store_n(&__pending_window_focus, false, __ATOMIC_RELEASE);
}
#pragma clang diagnostic pop

static EVENT_HANDLER(APPLICATION_VISIBLE)
{
    struct application *application = window_manager_find_application(&g_window_manager, (pid_t)(intptr_t) context);
    if (!application) return;

    debug("%s: %s\n", __FUNCTION__, application->name);
    application->is_hidden = false;

    int window_count;
    struct window **window_list = window_manager_find_application_windows(&g_window_manager, application, &window_count);
    uint32_t prev_window_id = g_window_manager.last_window_id;

    int view_count = 0;
    struct view **view_list = ts_alloc_list(struct view *, window_count);

    for (int i = 0; i < window_count; ++i) {
        struct window *window = window_list[i];

        if (window_manager_should_manage_window(window) && !window_manager_find_managed_window(&g_window_manager, window)) {
            struct view *view = space_manager_find_view(&g_space_manager, window_space(window->id));
            if (view->layout == VIEW_FLOAT) continue;

            //
            // @cleanup
            //
            // :AXBatching
            //
            // NOTE(asmvik): Batch all operations and mark the view as dirty so that we can perform a single flush,
            // making sure that each window is only moved and resized a single time, when the final layout has been computed.
            // This is necessary to make sure that we do not call the AX API for each modification to the tree.
            //

            window_manager_adjust_layer(window, LAYER_BELOW);
            struct window_node *stack = stack_memory_recall(view, window);
            if (stack) {
                view_stack_window_node(stack, window);
            } else {
                view_add_window_node_with_insertion_point(view, window, prev_window_id);
            }
            window_manager_add_managed_window(&g_window_manager, window, view);

            view_set_flag(view, VIEW_IS_DIRTY);
            view_list[view_count++] = view;

            prev_window_id = window->id;
        }
    }

    //
    // @cleanup
    //
    // :AXBatching
    //
    // NOTE(asmvik): Flush previously batched operations if the view is marked as dirty.
    // This is necessary to make sure that we do not call the AX API for each modification to the tree.
    //

    for (int i = 0; i < view_count; ++i) {
        struct view *view = view_list[i];
        if (!space_is_visible(view->sid)) continue;
        if (!view_is_dirty(view))         continue;

        window_node_flush(view->root);
        view_clear_flag(view, VIEW_IS_DIRTY);
    }

    event_signal_push(SIGNAL_APPLICATION_VISIBLE, application);
}

static EVENT_HANDLER(APPLICATION_HIDDEN)
{
    struct application *application = window_manager_find_application(&g_window_manager, (pid_t)(intptr_t) context);
    if (!application) return;

    debug("%s: %s\n", __FUNCTION__, application->name);
    application->is_hidden = true;

    int window_count;
    struct window **window_list = window_manager_find_application_windows(&g_window_manager, application, &window_count);

    int view_count = 0;
    struct view **view_list = ts_alloc_list(struct view *, window_count);

    for (int i = 0; i < window_count; ++i) {
        struct window *window = window_list[i];

        struct view *view = window_manager_find_managed_window(&g_window_manager, window);
        if (view) {

            //
            // @cleanup
            //
            // :AXBatching
            //
            // NOTE(asmvik): Batch all operations and mark the view as dirty so that we can perform a single flush,
            // making sure that each window is only moved and resized a single time, when the final layout has been computed.
            // This is necessary to make sure that we do not call the AX API for each modification to the tree.
            //

            stack_memory_remember(view, window);
            window_manager_adjust_layer(window, LAYER_NORMAL);
            view_remove_window_node(view, window);
            window_manager_remove_managed_window(&g_window_manager, window->id);
            window_manager_purify_window(&g_window_manager, window);

            view_set_flag(view, VIEW_IS_DIRTY);
            view_list[view_count++] = view;
        }
    }

    //
    // @cleanup
    //
    // :AXBatching
    //
    // NOTE(asmvik): Flush previously batched operations if the view is marked as dirty.
    // This is necessary to make sure that we do not call the AX API for each modification to the tree.
    //

    for (int i = 0; i < view_count; ++i) {
        struct view *view = view_list[i];
        if (!space_is_visible(view->sid)) continue;
        if (!view_is_dirty(view))         continue;

        window_node_flush(view->root);
        view_clear_flag(view, VIEW_IS_DIRTY);
    }

    event_signal_push(SIGNAL_APPLICATION_HIDDEN, application);
}

//
// NOTE: where a new window that starts floating goes:
//  - a new native tab (Finder, Terminal, ...) is a new window at the exact frame of the window it
//    was opened from; when that window is tiled, stack the tab with it, so switching tabs swaps
//    windows within the stack instead of floating one of them.
//  - stack_large_new_windows: a window opened at least that fraction of the screen wide and tall
//    joins the largest stack (most screen area) on its space, or becomes the only tile of an
//    empty layout.
//
static void window_place_new_floating_window(struct window *window)
{
    if (!window->is_root || !window->is_eligible)                              return;
    if (window_manager_find_managed_window(&g_window_manager, window))          return;
    if (window->application->is_hidden || window_check_flag(window, WINDOW_MINIMIZE)) return;
    if (window_check_flag(window, WINDOW_FULLSCREEN) || window_is_sticky(window->id)) return;
    if (!window_is_standard(window) || !window_level_is_standard(window))       return;

    uint64_t sid = window_space(window->id);
    struct view *view = space_manager_find_view(&g_space_manager, sid);
    if (!view || view->layout != VIEW_BSP) return;

    struct window_node *target = NULL;

    struct window *origin = window_manager_find_window(&g_window_manager, g_window_manager.focused_window_id);
    if (origin && origin != window && origin->application == window->application &&
        window_manager_find_managed_window(&g_window_manager, origin) == view &&
        fabs(origin->frame.origin.x - window->frame.origin.x) <= 4.0 &&
        fabs(origin->frame.origin.y - window->frame.origin.y) <= 4.0 &&
        fabs(origin->frame.size.width  - window->frame.size.width)  <= 4.0 &&
        fabs(origin->frame.size.height - window->frame.size.height) <= 4.0) {
        target = view_find_window_node(view, origin->id);
        debug("%s: window %d looks like a new tab of %d, stacking it there\n", __FUNCTION__, window->id, origin->id);
    }

    float fraction = g_window_manager.stack_large_new_windows;
    if (!target && fraction > 0.0f && !window_manager_grid_is_popup(window)) {
        CGRect bounds = display_bounds_constrained(window_display_id(window->id), false);
        if (window->frame.size.width  >= fraction * bounds.size.width &&
            window->frame.size.height >= fraction * bounds.size.height) {
            target = mouse_largest_stack(view, 0);
            if (!target && view->root && !view->root->left && !view->root->right && view->root->window_count == 0) {
                debug("%s: large new window %d becomes the only tile\n", __FUNCTION__, window->id);
                window_clear_flag(window, WINDOW_FLOAT);
                window_manager_adjust_layer(window, LAYER_BELOW);
                view_add_window_node(view, window);
                window_manager_add_managed_window(&g_window_manager, window, view);
                view_flush(view);
                return;
            }
            if (target) debug("%s: large new window %d joins the largest stack\n", __FUNCTION__, window->id);
        }
    }

    if (!target || target->window_count + 1 >= NODE_MAX_WINDOW_COUNT) return;

    window_clear_flag(window, WINDOW_FLOAT);
    window_manager_adjust_layer(window, LAYER_BELOW);
    view_stack_window_node(target, window);
    window_manager_add_managed_window(&g_window_manager, window, view);
    window_node_restack(view, target);
}

static EVENT_HANDLER(WINDOW_CREATED)
{
    uint32_t window_id = ax_window_id(context);
    if (!window_id) { CFRelease(context); return; }

    struct window *existing_window = window_manager_find_window(&g_window_manager, window_id);
    if (existing_window) { CFRelease(context); return; }

    pid_t window_pid = ax_window_pid(context);
    if (!window_pid) { CFRelease(context); return; }

    struct application *application = window_manager_find_application(&g_window_manager, window_pid);
    if (!application) { CFRelease(context); return; }

    struct window *window = window_manager_create_and_add_window(&g_space_manager, &g_window_manager, application, context, window_id, true);
    if (!window) return;

    int rule_len = buf_len(g_window_manager.rules);
    for (int i = 0; i < rule_len; ++i) {
        if (rule_check_flag(&g_window_manager.rules[i], RULE_ONE_SHOT_REMOVE)) {
            rule_destroy(&g_window_manager.rules[i]);
            if (buf_del(g_window_manager.rules, i)) {
                --i;
                --rule_len;
            }
        }
    }

    if (window_manager_should_manage_window(window) && !window_manager_find_managed_window(&g_window_manager, window)) {
        uint64_t sid;

        if (g_window_manager.window_origin_mode == WINDOW_ORIGIN_DEFAULT) {
            sid = window_space(window->id);
        } else if (g_window_manager.window_origin_mode == WINDOW_ORIGIN_FOCUSED) {
            sid = g_space_manager.current_space_id;
        } else /* if (g_window_manager.window_origin_mode == WINDOW_ORIGIN_CURSOR) */ {
            sid = space_manager_cursor_space();
        }

        struct view *view = space_manager_tile_window_on_space(&g_space_manager, window, sid);
        window_manager_add_managed_window(&g_window_manager, window, view);
    } else {
        window_place_new_floating_window(window);
    }

    if (window_manager_is_window_eligible(window)) {
        event_signal_push(SIGNAL_WINDOW_CREATED, window);
    }

    if (workspace_is_macos_sequoia() || workspace_is_macos_tahoe() || workspace_is_macos_goldengate()) {
        update_window_notifications();
    }
}

static EVENT_HANDLER(WINDOW_DESTROYED)
{
    struct window *window = context;
    if (!window || window->id == 0) {
        debug("%s: window has already been destroyed, ignoring event..\n", __FUNCTION__);
        return;
    }

    debug("%s: %s %d\n", __FUNCTION__, window->application ? window->application->name : "<unknown>", window->id);

    struct view *view = window_manager_find_managed_window(&g_window_manager, window);
    if (view) {
        space_manager_untile_window(view, window);
        window_manager_remove_managed_window(&g_window_manager, window->id);
    }

    if (g_mouse_state.window == window) g_mouse_state.window = NULL;
    if (g_mouse_state.ffm_window_id == window->id) g_mouse_state.ffm_window_id = 0;

    if (window->is_eligible) {
        event_signal_push(SIGNAL_WINDOW_DESTROYED, window);
    }

    window_manager_remove_scratchpad_for_window(&g_window_manager, window, false);
    window_manager_remove_window(&g_window_manager, window->id);
    window_unobserve(window);
    window_destroy(window);

    if (workspace_is_macos_sequoia() || workspace_is_macos_tahoe() || workspace_is_macos_goldengate()) {
        update_window_notifications();
    }
}

static EVENT_HANDLER(WINDOW_FOCUSED)
{
    __atomic_store_n(&__pending_window_focus, false, __ATOMIC_RELEASE);
    uint32_t window_id = (uint32_t)(intptr_t) context;

    struct window *window = window_manager_find_window(&g_window_manager, window_id);
    if (!window) {
        window_manager_add_lost_focused_event(&g_window_manager, window_id);
        return;
    }

    if (!__sync_bool_compare_and_swap(&window->id_ptr, &window->id, &window->id)) {
        debug("%s: %d has been marked invalid by the system, ignoring event..\n", __FUNCTION__, window_id);
        return;
    }

    if (window_check_flag(window, WINDOW_MINIMIZE)) {
        window_manager_add_lost_focused_event(&g_window_manager, window->id);
        return;
    }

    if (!application_is_frontmost(window->application)) {
        return;
    }

    debug("%s: %s %d\n", __FUNCTION__, window->application->name, window->id);

    if (g_space_manager.skip_window_focus_animation) {
        uint64_t sid = window_space(window->id);
        if (sid && !space_is_visible(sid)) {
            SLSSpaceSetFrontPSN(g_connection, sid, window->application->psn);
            space_manager_focus_space_using_gesture(space_display_id(sid), sid);
        }
    }

    window_did_receive_focus(&g_window_manager, &g_mouse_state, window);
    event_signal_push(SIGNAL_WINDOW_FOCUSED, window);
}

static EVENT_HANDLER(WINDOW_MOVED)
{
    uint32_t window_id = (uint32_t)(intptr_t) context;
    struct window *window = window_manager_find_window(&g_window_manager, window_id);
    if (!window) return;

    if (!__sync_bool_compare_and_swap(&window->id_ptr, &window->id, &window->id)) {
        debug("%s: %d has been marked invalid by the system, ignoring event..\n", __FUNCTION__, window_id);
        return;
    }

    if (window->application->is_hidden) {
        debug("%s: %d was moved while the application is hidden, ignoring event..\n", __FUNCTION__, window_id);
        return;
    }

    CGPoint new_origin = window_ax_origin(window);
    if (CGPointEqualToPoint(new_origin, window->frame.origin)) {
        debug("%s:DEBOUNCED %s %d\n", __FUNCTION__, window->application->name, window->id);
        return;
    }

    debug("%s: %s %d\n", __FUNCTION__, window->application->name, window->id);
    event_signal_push(SIGNAL_WINDOW_MOVED, window);
    bool windowed_fullscreen = CGRectEqualToRect(window->windowed_frame, window->frame);
    window->frame.origin = new_origin;

    if (!windowed_fullscreen) {
        window_clear_flag(window, WINDOW_WINDOWED);

        if (!g_mouse_state.window || g_mouse_state.window != window) {
            struct view *view = window_manager_find_managed_window(&g_window_manager, window);
            if (view) {
                struct window_node *node = view_find_window_node(view, window->id);
                struct area wa = node ? window_node_window_area(node, window->id) : (struct area) {0};
                if (node && (AX_DIFF(wa.x, new_origin.x) ||
                             AX_DIFF(wa.y, new_origin.y))) {
                    if (space_is_visible(view->sid)) {
                        window_node_flush(node);
                    } else {
                        view_set_flag(view, VIEW_IS_DIRTY);
                    }
                }
            }
        }
    }
}

//
// NOTE: some windows (web pop-ups that call resizeTo, ...) insist on one size: yabai gives them
// their tile's size, they go back to their own, and so on forever. Returns true once a window has
// gone back to the same size a few times in a row while its tile stayed the same.
//
#define SIZE_FIGHT_COUNT   3
#define SIZE_FIGHT_SECONDS 4.0f

static bool window_is_fighting_tile_size(struct window *window, struct area tile, CGSize old_size, CGSize size)
{
    // apps that size in steps, and events that only moved the window, are not a fight
    if (fabs(size.width - tile.w) <= MIN_SIZE_SLACK && fabs(size.height - tile.h) <= MIN_SIZE_SLACK) return false;
    if (fabs(size.width - old_size.width) <= 2.0 && fabs(size.height - old_size.height) <= 2.0)      return false;

    uint64_t now = read_os_timer();
    bool same_tile = !AX_DIFF(window->size_fight.tile.w, tile.w) && !AX_DIFF(window->size_fight.tile.h, tile.h);
    bool same_size = fabs(window->size_fight.size.width  - size.width)  <= 2.0 &&
                     fabs(window->size_fight.size.height - size.height) <= 2.0;
    bool recent = (float) (now - window->size_fight.start) / (float) read_os_freq() <= SIZE_FIGHT_SECONDS;

    if (!window->size_fight.count || !same_tile || !same_size || !recent) {
        window->size_fight.tile  = tile;
        window->size_fight.size  = size;
        window->size_fight.start = now;
        window->size_fight.count = 0;
    }

    return ++window->size_fight.count >= SIZE_FIGHT_COUNT;
}

static EVENT_HANDLER(WINDOW_RESIZED)
{
    uint32_t window_id = (uint32_t)(intptr_t) context;
    struct window *window = window_manager_find_window(&g_window_manager, window_id);
    if (!window) return;

    if (!__sync_bool_compare_and_swap(&window->id_ptr, &window->id, &window->id)) {
        debug("%s: %d has been marked invalid by the system, ignoring event..\n", __FUNCTION__, window_id);
        return;
    }

    if (window->application->is_hidden) {
        debug("%s: %d was resized while the application is hidden, ignoring event..\n", __FUNCTION__, window_id);
        return;
    }

    CGRect new_frame = window_ax_frame(window);
    if (CGRectEqualToRect(new_frame, window->frame)) {
        debug("%s:DEBOUNCED %s %d\n", __FUNCTION__, window->application->name, window->id);
        return;
    }

    debug("%s: %s %d\n", __FUNCTION__, window->application->name, window->id);
    event_signal_push(SIGNAL_WINDOW_RESIZED, window);

    bool was_fullscreen = window_check_flag(window, WINDOW_FULLSCREEN);

    bool is_fullscreen = window_is_fullscreen(window);
    if (is_fullscreen) {
        window_set_flag(window, WINDOW_FULLSCREEN);
    } else {
        window_clear_flag(window, WINDOW_FULLSCREEN);
    }

    if (was_fullscreen != is_fullscreen) {
        if (window_ax_can_move(window)) {
            window_set_flag(window, WINDOW_MOVABLE);
        } else {
            window_clear_flag(window, WINDOW_MOVABLE);
        }

        if (window_ax_can_resize(window)) {
            window_set_flag(window, WINDOW_RESIZABLE);
        } else {
            window_clear_flag(window, WINDOW_RESIZABLE);
        }

        if (window->role) CFRelease(window->role);
        window->role = window_ax_role(window);

        if (window->subrole) CFRelease(window->subrole);
        window->subrole = window_ax_subrole(window);
    }

    bool windowed_fullscreen = CGRectEqualToRect(window->windowed_frame, window->frame);
    CGSize old_size = window->frame.size;
    window->frame = new_frame;

    // a window seen smaller than its learned minimum: the app allows that now
    if (window->min_w > 0.0f && new_frame.size.width  + 2.0f < window->min_w) window->min_w = new_frame.size.width;
    if (window->min_h > 0.0f && new_frame.size.height + 2.0f < window->min_h) window->min_h = new_frame.size.height;

    if (!was_fullscreen && is_fullscreen) {
        struct view *view = window_manager_find_managed_window(&g_window_manager, window);
        if (view) {
            stack_memory_remember(view, window);
            space_manager_untile_window(view, window);
            window_manager_remove_managed_window(&g_window_manager, window->id);
            window_manager_purify_window(&g_window_manager, window);
        }
    } else if (was_fullscreen && !is_fullscreen) {
        window_manager_wait_for_native_fullscreen_transition(window);

        if (window_manager_should_manage_window(window) && !window_manager_find_managed_window(&g_window_manager, window)) {
            //
            // NOTE: a stacked window that went native fullscreen (e.g. a video in Chrome) goes back
            // into its stack, as the front tab, instead of splitting a new tile.
            //
            uint64_t sid = window_space(window->id);
            struct view *sview = space_manager_find_view(&g_space_manager, sid);
            struct window_node *stack = sview && sview->layout == VIEW_BSP ? stack_memory_recall(sview, window) : NULL;
            if (stack) {
                window_manager_adjust_layer(window, LAYER_BELOW);
                view_stack_window_node(stack, window);
                window_manager_add_managed_window(&g_window_manager, window, sview);
                window_node_restack(sview, stack);
            } else {
                struct view *view = space_manager_tile_window_on_space(&g_space_manager, window, sid);
                window_manager_add_managed_window(&g_window_manager, window, view);
            }
        }
    } else if (!was_fullscreen == !is_fullscreen) {
        if (g_mouse_state.current_action == MOUSE_MODE_MOVE && g_mouse_state.window == window) {
            g_mouse_state.window_frame.size = g_mouse_state.window->frame.size;
        }

        if (!windowed_fullscreen) {
            window_clear_flag(window, WINDOW_WINDOWED);

            if (!g_mouse_state.window || g_mouse_state.window != window) {
                struct view *view = window_manager_find_managed_window(&g_window_manager, window);

                if (view) {
                    struct window_node *node = view_find_window_node(view, window->id);
                    struct area wa = node ? window_node_window_area(node, window->id) : (struct area) {0};
                    if (node && (AX_DIFF(wa.x, new_frame.origin.x)   ||
                                 AX_DIFF(wa.y, new_frame.origin.y)   ||
                                 AX_DIFF(wa.w, new_frame.size.width) ||
                                 AX_DIFF(wa.h, new_frame.size.height))) {
                        //
                        // NOTE: a tiled window resized (by something other than yabai) right after
                        // a double-click, i.e. macOS title-bar maximize/zoom, floats at its new
                        // size instead of snapping back.
                        //
                        if (mouse_double_click_pending(&g_mouse_state, window->id)) {
                            g_mouse_state.dblclick_wid = 0;
                            window_manager_make_window_floating(&g_space_manager, &g_window_manager, window, true, false);
                        } else if (space_is_visible(view->sid) && window_is_fighting_tile_size(window, wa, old_size, new_frame.size)) {
                            debug("%s: window %d keeps going back to %.0fx%.0f, floating it\n", __FUNCTION__, window->id, new_frame.size.width, new_frame.size.height);
                            window->size_fight.count = 0;
                            window->refuses_tiling = true;
                            // what looked like a minimum size may just have been the fight
                            window->min_w = window->min_h = 0.0f;
                            window_manager_make_window_floating(&g_space_manager, &g_window_manager, window, true, true);
                        } else if (space_is_visible(view->sid)) {
                            //
                            // NOTE: larger than its tile: maybe the app's minimum size. Ask again
                            // (the flush below) and check shortly after whether it still refuses.
                            //
                            if (new_frame.size.width > wa.w + MIN_SIZE_SLACK || new_frame.size.height > wa.h + MIN_SIZE_SLACK) {
                                uint32_t probe_wid = window->id;
                                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.25f * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
                                    event_loop_post(&g_event_loop, MIN_SIZE_PROBE, (void *)(intptr_t) probe_wid, 0);
                                });
                            }
                            window_node_flush(node);
                        } else {
                            view_set_flag(view, VIEW_IS_DIRTY);
                        }
                    }
                }
            }
        }
    }
}

static EVENT_HANDLER(WINDOW_MINIMIZED)
{
    struct window *window = context;

    if (!__sync_bool_compare_and_swap(&window->id_ptr, &window->id, &window->id)) {
        debug("%s: %d has been marked invalid by the system, ignoring event..\n", __FUNCTION__, window->id);
        return;
    }

    debug("%s: %s %d\n", __FUNCTION__, window->application->name, window->id);
    window_set_flag(window, WINDOW_MINIMIZE);

    if (window_ax_can_move(window)) {
        window_set_flag(window, WINDOW_MOVABLE);
    } else {
        window_clear_flag(window, WINDOW_MOVABLE);
    }

    if (window_ax_can_resize(window)) {
        window_set_flag(window, WINDOW_RESIZABLE);
    } else {
        window_clear_flag(window, WINDOW_RESIZABLE);
    }

    if (window->role) CFRelease(window->role);
    window->role = window_ax_role(window);

    if (window->subrole) CFRelease(window->subrole);
    window->subrole = window_ax_subrole(window);

    if (window->id == g_window_manager.last_window_id) {
        g_window_manager.last_window_id = g_window_manager.focused_window_id;
    }

    struct view *view = window_manager_find_managed_window(&g_window_manager, window);
    if (view) {
        stack_memory_remember(view, window);
        space_manager_untile_window(view, window);
        window_manager_remove_managed_window(&g_window_manager, window->id);
        window_manager_purify_window(&g_window_manager, window);
    }

    event_signal_push(SIGNAL_WINDOW_MINIMIZED, window);
}

static EVENT_HANDLER(WINDOW_DEMINIMIZED)
{
    struct window *window = context;

    if (!__sync_bool_compare_and_swap(&window->id_ptr, &window->id, &window->id)) {
        debug("%s: %d has been marked invalid by the system, ignoring event..\n", __FUNCTION__, window->id);
        window_manager_remove_lost_focused_event(&g_window_manager, window->id);
        return;
    }

    window_clear_flag(window, WINDOW_MINIMIZE);

    if (window_ax_can_move(window)) {
        window_set_flag(window, WINDOW_MOVABLE);
    } else {
        window_clear_flag(window, WINDOW_MOVABLE);
    }

    if (window_ax_can_resize(window)) {
        window_set_flag(window, WINDOW_RESIZABLE);
    } else {
        window_clear_flag(window, WINDOW_RESIZABLE);
    }

    if (window->role) CFRelease(window->role);
    window->role = window_ax_role(window);

    if (window->subrole) CFRelease(window->subrole);
    window->subrole = window_ax_subrole(window);

    uint64_t sid = space_manager_active_space();
    if (space_manager_is_window_on_space(sid, window)) {
        debug("%s: window %s %d is deminimized on active space\n", __FUNCTION__, window->application->name, window->id);
        if (window_manager_should_manage_window(window) && !window_manager_find_managed_window(&g_window_manager, window)) {
            struct view *sview = space_manager_find_view(&g_space_manager, sid);
            struct window_node *stack = sview && sview->layout == VIEW_BSP ? stack_memory_recall(sview, window) : NULL;
            if (stack) {
                window_manager_adjust_layer(window, LAYER_BELOW);
                view_stack_window_node(stack, window);
                window_manager_add_managed_window(&g_window_manager, window, sview);
                window_node_restack(sview, stack);
            } else {
                struct window *last_window = window_manager_find_window(&g_window_manager, g_window_manager.last_window_id);
                uint32_t insertion_point = last_window && last_window->application->pid != window->application->pid ? last_window->id : 0;
                struct view *view = space_manager_tile_window_on_space_with_insertion_point(&g_space_manager, window, sid, insertion_point);
                window_manager_add_managed_window(&g_window_manager, window, view);
            }
        }
    } else {
        debug("%s: window %s %d is deminimized on inactive space\n", __FUNCTION__, window->application->name, window->id);
    }

    if (window_manager_find_lost_focused_event(&g_window_manager, window->id)) {
        event_loop_post(&g_event_loop, WINDOW_FOCUSED, (void *)(intptr_t) window->id, 0);
        window_manager_remove_lost_focused_event(&g_window_manager, window->id);
    }

    event_signal_push(SIGNAL_WINDOW_DEMINIMIZED, window);
}

static EVENT_HANDLER(WINDOW_TITLE_CHANGED)
{
    uint32_t window_id = (uint32_t)(intptr_t) context;
    struct window *window = window_manager_find_window(&g_window_manager, window_id);
    if (!window) return;

    if (!__sync_bool_compare_and_swap(&window->id_ptr, &window->id, &window->id)) {
        debug("%s: %d has been marked invalid by the system, ignoring event..\n", __FUNCTION__, window_id);
        return;
    }

    debug("%s: %s %d\n", __FUNCTION__, window->application->name, window->id);

    if (window->title) CFRelease(window->title);

    window->title = window_title(window);

    event_signal_push(SIGNAL_WINDOW_TITLE_CHANGED, window);
}

static EVENT_HANDLER(SLS_WINDOW_ORDERED)
{
    uint32_t wid = (uint64_t)(intptr_t) context;
    debug("%s: %d\n", __FUNCTION__, wid);
    struct window_node *node = table_find(&g_window_manager.insert_feedback, &wid);
    if (node) SLSOrderWindow(g_connection, node->feedback_window.id, 1, node->window_order[0]);

    //
    // NOTE: file-cabinet stacks: when a stacked window is hidden (ordered out, e.g. "closed" to
    // the menu bar) or shown again, re-flow its stack. Only on an actual change of on-screen
    // state: re-flowing reorders windows, which also triggers this event.
    //
    if (g_space_manager.stack_tab_height <= 0) return;

    struct window *window = window_manager_find_window(&g_window_manager, wid);
    if (!window) return;

    uint8_t ordered_in = 0;
    SLSWindowIsOrderedIn(g_connection, wid, &ordered_in);
    if (window->stack_ordered_out == !ordered_in) return;
    window->stack_ordered_out = !ordered_in;

    struct view *view = window_manager_find_managed_window(&g_window_manager, window);
    struct window_node *stack = view ? view_find_window_node(view, wid) : NULL;
    if (stack && stack->window_count > 1) window_node_restack(view, stack);
}

static EVENT_HANDLER(SLS_WINDOW_DESTROYED)
{
    uint32_t wid = (uint64_t)(intptr_t) context;
    debug("%s: %d\n", __FUNCTION__, wid);

    struct window *window = window_manager_find_window(&g_window_manager, wid);
    if (!window) return;

    if (!__sync_bool_compare_and_swap(&window->id_ptr, &window->id, &window->id)) {
        debug("%s: %d has been marked invalid by the system, ignoring event..\n", __FUNCTION__, wid);
        return;
    }

    EVENT_HANDLER_WINDOW_DESTROYED(window, 0);
}

static EVENT_HANDLER(SLS_SPACE_CREATED)
{
    uint64_t sid = (uint64_t)(intptr_t) context;
    int type = SLSSpaceGetType(g_connection, sid);

    if (type == 0 || type == 4) {
        debug("%s: %lld, %d\n", __FUNCTION__, sid, type);
        space_manager_find_view(&g_space_manager, sid);
        event_signal_push(SIGNAL_SPACE_CREATED, context);
    } else if (type == 3) {
        if (workspace_is_macos_goldengate()) {
            debug("%s: MISSION_CONTROL_ENTER %lld\n", __FUNCTION__, sid);
            g_mission_control_sid = sid;
            event_loop_post(&g_event_loop, MISSION_CONTROL_SHOW_ALL_WINDOWS, NULL, 0);
        }
    }
}

static EVENT_HANDLER(SLS_SPACE_DESTROYED)
{
    uint64_t sid = (uint64_t)(intptr_t) context;
    if (sid == g_mission_control_sid) {
        debug("%s: MISSION_CONTROL_EXIT %lld\n", __FUNCTION__, sid);
        g_mission_control_sid = 0;
        event_loop_post(&g_event_loop, MISSION_CONTROL_EXIT, NULL, 0);
    } else {
        struct view *view = table_find(&g_space_manager.view, &sid);
        if (view) {
            debug("%s: %lld\n", __FUNCTION__, sid);
            space_manager_remove_label_for_space(&g_space_manager, sid);
            table_remove(&g_space_manager.view, &sid);
            view_destroy(view);
            free(view);
            event_signal_push(SIGNAL_SPACE_DESTROYED, context);
        }
    }
}

static EVENT_HANDLER(SPACE_CHANGED)
{
    g_space_manager.last_space_id = g_space_manager.current_space_id;
    g_space_manager.current_space_id = space_manager_active_space();
    __atomic_store_n(&__pending_synthesized_gesture, false, __ATOMIC_RELEASE);

    if (g_window_manager.menubar_opacity != 1.0f) {
        float alpha = space_is_fullscreen(g_space_manager.current_space_id) ? 1.0f : g_window_manager.menubar_opacity;
        SLSSetMenuBarInsetAndAlpha(g_connection, 0, 1, alpha);
    }

    debug("%s: %lld\n", __FUNCTION__, g_space_manager.current_space_id);
    struct view *view = space_manager_find_view(&g_space_manager, g_space_manager.current_space_id);

    if (space_manager_refresh_application_windows(&g_space_manager)) {
        struct window *focused_window = window_manager_focused_window(&g_window_manager);
        if (focused_window && window_manager_find_lost_focused_event(&g_window_manager, focused_window->id)) {
            window_did_receive_focus(&g_window_manager, &g_mouse_state, focused_window);
            window_manager_remove_lost_focused_event(&g_window_manager, focused_window->id);
        }
    }

    if (!mission_control_is_active() && space_is_user(g_space_manager.current_space_id)) {
        window_manager_validate_and_check_for_windows_on_space(&g_space_manager, &g_window_manager, g_space_manager.current_space_id);

        if (view_is_invalid(view)) {
            view_update(view);
        }

        if (view_is_dirty(view)) {
            window_node_flush(view->root);
            view_clear_flag(view, VIEW_IS_DIRTY);
        }
    }

    event_signal_push(SIGNAL_SPACE_CHANGED, NULL);
}

static EVENT_HANDLER(DISPLAY_CHANGED)
{
    uint32_t new_did = display_manager_active_display_id();
    if (g_display_manager.current_display_id == new_did) {
        debug("%s: newly activated display %d was already active (%d)! ignoring event..\n", __FUNCTION__, g_display_manager.current_display_id, new_did);
        return;
    }

    g_display_manager.last_display_id = g_display_manager.current_display_id;
    g_display_manager.current_display_id = new_did;

    g_space_manager.last_space_id = g_space_manager.current_space_id;
    g_space_manager.current_space_id = display_space_id(g_display_manager.current_display_id);

    uint32_t expected_display_id = space_display_id(g_space_manager.current_space_id);
    if (g_display_manager.current_display_id != expected_display_id) {
        debug("%s: %d %lld did not match %d! ignoring event..\n", __FUNCTION__, g_display_manager.current_display_id, g_space_manager.current_space_id, expected_display_id);
        return;
    }

    if (g_window_manager.menubar_opacity != 1.0f) {
        float alpha = space_is_fullscreen(g_space_manager.current_space_id) ? 1.0f : g_window_manager.menubar_opacity;
        SLSSetMenuBarInsetAndAlpha(g_connection, 0, 1, alpha);
    }

    debug("%s: %d %lld\n", __FUNCTION__, g_display_manager.current_display_id, g_space_manager.current_space_id);
    struct view *view = space_manager_find_view(&g_space_manager, g_space_manager.current_space_id);

    if (space_manager_refresh_application_windows(&g_space_manager)) {
        struct window *focused_window = window_manager_focused_window(&g_window_manager);
        if (focused_window && window_manager_find_lost_focused_event(&g_window_manager, focused_window->id)) {
            window_did_receive_focus(&g_window_manager, &g_mouse_state, focused_window);
            window_manager_remove_lost_focused_event(&g_window_manager, focused_window->id);
        }
    }

    if (!mission_control_is_active() && space_is_user(g_space_manager.current_space_id)) {
        window_manager_validate_and_check_for_windows_on_space(&g_space_manager, &g_window_manager, g_space_manager.current_space_id);

        if (view_is_invalid(view)) {
            view_update(view);
        }

        if (view_is_dirty(view)) {
            window_node_flush(view->root);
            view_clear_flag(view, VIEW_IS_DIRTY);
        }
    }

    event_signal_push(SIGNAL_DISPLAY_CHANGED, NULL);
}

static EVENT_HANDLER(DISPLAY_ADDED)
{
    uint32_t did = (uint32_t)(intptr_t) context;
    debug("%s: %d\n", __FUNCTION__, did);
    space_manager_handle_display_add(&g_space_manager, did);
    window_manager_handle_display_add_and_remove(&g_space_manager, &g_window_manager, did);
    event_signal_push(SIGNAL_DISPLAY_ADDED, context);
}

static EVENT_HANDLER(DISPLAY_REMOVED)
{
    uint32_t did = (uint32_t)(intptr_t) context;
    debug("%s: %d\n", __FUNCTION__, did);
    display_manager_remove_label_for_display(&g_display_manager, did);
    window_manager_handle_display_add_and_remove(&g_space_manager, &g_window_manager, display_manager_main_display_id());
    event_signal_push(SIGNAL_DISPLAY_REMOVED, context);
}

static EVENT_HANDLER(DISPLAY_MOVED)
{
    uint32_t did = (uint32_t)(intptr_t) context;
    debug("%s: %d\n", __FUNCTION__, did);
    space_manager_mark_spaces_invalid(&g_space_manager);
    event_signal_push(SIGNAL_DISPLAY_MOVED, context);
}

static EVENT_HANDLER(DISPLAY_RESIZED)
{
    uint32_t did = (uint32_t)(intptr_t) context;
    debug("%s: %d\n", __FUNCTION__, did);
    space_manager_mark_spaces_invalid_for_display(&g_space_manager, did);
    event_signal_push(SIGNAL_DISPLAY_RESIZED, context);
}

//
// NOTE: "aero shake": shaking a floating window left/right while dragging it by its title bar
// arms it, so it shows drop zones and tiles where it is dropped, like a modifier-drag does.
// Every further shake in the same drag toggles that: cancel the drop, start it again, ...
// (A tiled window's first shake floats it with drop zones off; its second one starts a drop.)
// shake_armed is "drop zones on"; shake_count counts the shakes of this drag.
//
#define SHAKE_MIN_DISTANCE   40.0f  // px of travel between direction reversals
#define SHAKE_REVERSALS      3      // reversals needed to arm
#define SHAKE_WINDOW_SECONDS 1.0f   // all reversals must happen within this time

static void mouse_shake_reset(float x)
{
    g_mouse_state.shake_armed = false;
    g_mouse_state.shake_count = 0;
    g_mouse_state.shake_dir = 0;
    g_mouse_state.shake_reversals = 0;
    g_mouse_state.shake_extreme_x = x;
    g_mouse_state.shake_start_time = 0;
}

static void mouse_shake_restart(float x)
{
    g_mouse_state.shake_dir = 0;
    g_mouse_state.shake_reversals = 0;
    g_mouse_state.shake_extreme_x = x;
    g_mouse_state.shake_start_time = 0;
}

//
// Returns true when a shake has just been completed.
//
static bool mouse_shake_update(float x)
{
    uint64_t now = read_os_timer();

    //
    // NOTE: mouse_shake_cooldown: after a shake, wait this many seconds before counting another
    // one, so one long shake doesn't toggle the drop twice.
    //
    if (g_mouse_state.shake_count > 0 &&
        (float) (now - g_mouse_state.last_shake_time) / (float) read_os_freq() < g_mouse_state.shake_cooldown) {
        mouse_shake_restart(x);
        return false;
    }
    float elapsed = g_mouse_state.shake_start_time
                  ? ((float) (now - g_mouse_state.shake_start_time) / (float) read_os_freq())
                  : 0.0f;

    if (elapsed > SHAKE_WINDOW_SECONDS) {
        mouse_shake_restart(x);
        return false;
    }

    float extreme = g_mouse_state.shake_extreme_x;
    int dir = g_mouse_state.shake_dir;

    if (dir == 0) {
        if (x - extreme > SHAKE_MIN_DISTANCE || extreme - x > SHAKE_MIN_DISTANCE) {
            g_mouse_state.shake_dir = x > extreme ? 1 : -1;
            g_mouse_state.shake_extreme_x = x;
            g_mouse_state.shake_start_time = now;
        }
    } else if ((dir == 1 && x > extreme) || (dir == -1 && x < extreme)) {
        g_mouse_state.shake_extreme_x = x;
    } else if ((dir == 1 && extreme - x > SHAKE_MIN_DISTANCE) || (dir == -1 && x - extreme > SHAKE_MIN_DISTANCE)) {
        g_mouse_state.shake_dir = -dir;
        g_mouse_state.shake_extreme_x = x;
        if (++g_mouse_state.shake_reversals >= SHAKE_REVERSALS) {
            ++g_mouse_state.shake_count;
            g_mouse_state.last_shake_time = now;
            mouse_shake_restart(x);
            debug("%s: window %d shaken (%d)\n", __FUNCTION__, g_mouse_state.window->id, g_mouse_state.shake_count);
            return true;
        }
    }

    return false;
}

static inline bool mouse_window_was_moved(void)
{
    return g_mouse_state.window->frame.origin.x != g_mouse_state.window_frame.origin.x ||
           g_mouse_state.window->frame.origin.y != g_mouse_state.window_frame.origin.y;
}

//
// NOTE: a floating window is "armed" for dropping when dragged with the mouse modifier, or
// when it has been shaken during a title-bar drag.
//
static bool mouse_floating_window_is_armed(void)
{
    if (!mouse_window_can_tile_from_float(g_mouse_state.window)) return false;
    if (!g_mouse_state.shake_armed)                               return false;

    //
    // NOTE: modifier drags behave like title-bar drags: a floating window only shows drop zones
    // after it has been shaken.
    //
    if (g_mouse_state.current_action == MOUSE_MODE_MOVE) return g_mouse_state.move_dragged;
    return g_mouse_state.current_action == MOUSE_MODE_NONE && mouse_window_was_moved();
}

static bool mouse_snap_candidate(struct view *src_view)
{
    if (g_mouse_state.shake_count > 0 && !g_mouse_state.shake_armed)         return false;
    if (!src_view && !mouse_window_can_tile_from_float(g_mouse_state.window)) return false;
    if (g_mouse_state.current_action == MOUSE_MODE_RESIZE)                    return false;

    struct mouse_window_info info;
    mouse_window_info_populate(&g_mouse_state, &info);
    return info.changed_position && !info.changed_size;
}

static void mouse_drop_zones_hover(struct window_node *node, int insert_dir);
static void mouse_drop_snap_show(CGRect rect);

//
// NOTE: the "aero snap" preview shows the space the window will take: a half of the layout for
// left/right, the largest stack for top (the whole layout when it is empty).
//
static void mouse_snap_feedback(struct view *view, enum mouse_snap_zone zone)
{
    struct area r = view->root->area;
    if (r.w <= 0 || r.h <= 0) return;

    bool empty = !view->root->left && !view->root->right && view->root->window_count == 0;
    int gap = view_check_flag(view, VIEW_ENABLE_GAP) ? view->window_gap : 0;
    CGRect rect = CGRectMake(r.x, r.y, r.w, r.h);

    if (zone == MOUSE_SNAP_TOP) {
        struct window_node *target = mouse_largest_stack(view, g_mouse_state.window->id);
        if (target) {
            struct area a = target->zoom ? target->zoom->area : target->area;
            rect = CGRectMake(a.x, a.y, a.w, a.h);
        }
    } else if (!empty) {
        float half = 0.5f * (r.w - gap);
        rect.size.width = half;
        if (zone == MOUSE_SNAP_RIGHT) rect.origin.x = r.x + r.w - half;
    }

    mouse_drop_zones_hover(NULL, 0);
    mouse_drop_snap_show(rect);
}

//
// NOTE: file-cabinet stacks: a window's top edge sits on the line between two tabs, so a click
// there easily grabs it and starts a (near-)motionless native resize. Treat a top-edge drag of a
// stacked window as a tab click (snap back, focus it) unless it's a real drag (>12px) of the
// back-most window, whose top edge is the top of the stack.
//
static bool mouse_is_stack_tab_edge_grab(struct window_node *node, CGPoint point)
{
    if (g_space_manager.stack_tab_height <= 0)              return false;
    if (!node || node->window_count < 2)                    return false;
    if (g_mouse_state.current_action != MOUSE_MODE_NONE)    return false;
    if (!(g_mouse_state.direction & HANDLE_TOP))            return false;

    bool back_most = node->window_order[node->window_count - 1] == g_mouse_state.window->id;
    bool far = fabsf((float) (point.x - g_mouse_state.resize_origin.x)) > 12.0f ||
               fabsf((float) (point.y - g_mouse_state.resize_origin.y)) > 12.0f;

    return !(back_most && far);
}

//
// NOTE: true if the click landed on (or right next to) the top edge of a window in this window's
// stack, i.e. on the line between two tabs, where macOS grabs a window edge for resizing instead
// of focusing anything. Elsewhere (title bars, close buttons, content) macOS handles the click.
//
static bool mouse_point_on_stack_tab_border(struct view *view, struct window *window, CGPoint point)
{
    if (g_space_manager.stack_tab_height <= 0 || !view) return false;

    struct window_node *node = view_find_window_node(view, window->id);
    if (!node || node->window_count < 2) return false;

    for (int i = 0; i < node->window_count; ++i) {
        struct window *w = window_manager_find_window(&g_window_manager, node->window_list[i]);
        if (!w) continue;

        CGRect f = w->frame;
        if (point.x >= f.origin.x && point.x <= CGRectGetMaxX(f) && fabsf((float) (point.y - f.origin.y)) <= 6.0f) {
            return true;
        }
    }

    return false;
}

static void mouse_focus_stacked_window(struct view *view, struct window *window)
{
    struct window_node *node = view ? view_find_window_node(view, window->id) : NULL;
    if (!node || node->window_count < 2) return;

    window_node_restack(view, node);
    if (g_window_manager.focused_window_id != window->id) {
        window_manager_focus_window_with_raise(&window->application->psn, window->id, window->ref);
    }
}

//
// NOTE: stack_pop_grid: a window that leaves the layout by floating (shaken out of any tile, or a multi-window stack
// dropped outside the drop zones) takes the size of that grid cell span, positioned under the
// cursor: centred horizontally on it, with its top edge (title bar) kept where it is.
//
static void mouse_pop_to_stack_pop_size(struct window *window, CGPoint point)
{
    unsigned *g = g_space_manager.stack_pop_grid;
    if (!g[0] || !g[1] || !window_check_flag(window, WINDOW_FLOAT)) return;

    uint32_t did = display_manager_point_display_id(point);
    if (!did) return;

    CGRect bounds = display_bounds_constrained(did, false);
    struct view *dview = space_manager_find_view(&g_space_manager, display_space_id(did));
    if (dview && view_check_flag(dview, VIEW_ENABLE_PADDING)) {
        bounds.origin.x    += dview->left_padding;
        bounds.size.width  -= (dview->left_padding + dview->right_padding);
        bounds.origin.y    += dview->top_padding;
        bounds.size.height -= (dview->top_padding + dview->bottom_padding);
    }

    unsigned w_cells = g[4] ? g[4] : 1, h_cells = g[5] ? g[5] : 1;
    float w = bounds.size.width  / g[1] * (w_cells > g[1] ? g[1] : w_cells);
    float h = bounds.size.height / g[0] * (h_cells > g[0] ? g[0] : h_cells);

    float x = point.x - w / 2.0f;
    float y = window->frame.origin.y;
    if (x < bounds.origin.x) x = bounds.origin.x;
    if (x + w > CGRectGetMaxX(bounds)) x = CGRectGetMaxX(bounds) - w;
    if (y + h > CGRectGetMaxY(bounds)) y = fmaxf((float) bounds.origin.y, (float) (CGRectGetMaxY(bounds) - h));

    window_manager_set_window_frame(window, x, y, w, h);

    // keep a modifier-move (which positions the window from its start frame) consistent
    if (g_mouse_state.window == window) {
        g_mouse_state.window_frame = CGRectMake(x, y, w, h);
        g_mouse_state.down_location = point;
    }
}

//
// NOTE: one live-resize step with proxies: show every other window of the view at its new frame
// by stretching its snapshot. Returns false if proxies are off or unavailable (caller then sets
// real frames instead).
//
static bool mouse_live_resize_proxy_step(struct view *view, uint32_t dragged_wid)
{
    if (!g_window_manager.live_resize_proxy)       return false;
    if (view && !space_is_visible(view->sid))      return false;

    struct window_capture *list = NULL;

    if (view) {
        struct window_capture *all = NULL;
        window_node_capture_windows(view->root, &all);
        for (int i = 0; i < ts_buf_len(all); ++i) {
            if (all[i].window->id != dragged_wid) ts_buf_push(list, all[i]);
        }
    }

    //
    // NOTE: during a modifier resize the dragged window isn't really resized until mouse-up;
    // show it at its tracked frame with a proxy too.
    //
    if (g_mouse_state.resize_virtual && g_mouse_state.window && g_mouse_state.window->id == dragged_wid) {
        CGRect f = g_mouse_state.resize_frame;

        //
        // NOTE: a tiled window shows the frame the layout gives it (which honours minimum sizes);
        // a floating one is held at its learned minimum size on the side being dragged.
        //
        struct window_node *dnode = view ? view_find_window_node(view, dragged_wid) : NULL;
        if (dnode) {
            struct area a = window_node_window_area(dnode, dragged_wid);
            f = (CGRect) {{ a.x, a.y }, { a.w, a.h }};
        } else {
            struct window *dw = g_mouse_state.window;
            if (dw->min_w > 0.0f && f.size.width < dw->min_w) {
                if (g_mouse_state.direction & HANDLE_LEFT) f.origin.x = CGRectGetMaxX(f) - dw->min_w;
                f.size.width = dw->min_w;
            }
            if (dw->min_h > 0.0f && f.size.height < dw->min_h) {
                if (g_mouse_state.direction & HANDLE_TOP) f.origin.y = CGRectGetMaxY(f) - dw->min_h;
                f.size.height = dw->min_h;
            }
        }

        ts_buf_push(list, ((struct window_capture) { .window = g_mouse_state.window, .x = f.origin.x, .y = f.origin.y, .w = f.size.width, .h = f.size.height }));
    }

    if (!list) return false;

    if (!window_manager_live_resize_is_active() &&
        !window_manager_live_resize_begin(list, ts_buf_len(list))) {
        return false;
    }

    window_manager_live_resize_update(list, ts_buf_len(list));
    return true;
}

//
// NOTE: dropping through floating windows: the drop target is the tiled window under the cursor
// by layout position, whatever floating windows lie on top. Returns true if the cursor is over a
// tile; *window is then its front window other than the dragged one (or NULL if there is none).
//
static bool mouse_tiled_window_at_point(struct view *view, CGPoint point, uint32_t dragged_wid, struct window **window)
{
    *window = NULL;
    if (!view || view->layout != VIEW_BSP || !view->root) return false;

    for (struct window_node *node = window_node_find_first_leaf(view->root); node; node = window_node_find_next_leaf(node)) {
        if (!node->window_count) continue;
        if (point.x < node->area.x || point.x >= node->area.x + node->area.w ||
            point.y < node->area.y || point.y >= node->area.y + node->area.h) continue;

        for (int i = 0; i < node->window_count; ++i) {
            if (node->window_order[i] == dragged_wid) continue;
            *window = window_manager_find_window(&g_window_manager, node->window_order[i]);
            if (*window) break;
        }
        return true;
    }

    return false;
}

static struct window *mouse_drop_target_window(struct view *view, CGPoint point, uint32_t dragged_wid)
{
    struct window *window;
    if (mouse_tiled_window_at_point(view, point, dragged_wid, &window)) return window;

    window = window_manager_find_window_at_point_filtering_window(&g_window_manager, point, dragged_wid);
    if (!window) window = window_manager_find_window_at_point(&g_window_manager, point);
    return window;
}

//
// NOTE: while a window is dragged where it can be dropped onto the layout, floating windows fade
// out so the tiles (and drop zones) behind them can be seen.
//
// NOTE: on-screen drop zones. While a drag is armed every tile on a visible space shows its
// zones (see mouse_drop_zone_rects); the one under the cursor is highlighted. The overlay itself
// lives in drop_overlay.c; this keeps which zone belongs to which tile.
//
struct mouse_drop_zone_entry
{
    struct window_node *node;
    int insert_dir;
};

static struct mouse_drop_zone_entry g_drop_zones[DROP_OVERLAY_MAX_ZONES];
static int g_drop_zone_count;
static int g_drop_zone_hover = -1;
static bool g_drop_zones_active;
static bool g_drop_snap_shown;

static struct drop_overlay_anchor mouse_drop_overlay_anchor(void)
{
    uint32_t wid = g_mouse_state.window ? g_mouse_state.window->id : 0;
    return (struct drop_overlay_anchor) {
        .rel_wid   = wid,
        .level     = wid ? window_level(wid) : 0,
        .sub_level = wid ? window_sub_level(wid) : 0,
        .color     = g_window_manager.insert_feedback_color
    };
}

static void mouse_drop_zones_activate(void)
{
    if (g_drop_zones_active || !g_mouse_state.window) return;
    g_drop_zones_active = true;
    g_drop_zone_count = 0;
    g_drop_zone_hover = -1;

    struct window *dragged = g_mouse_state.window;
    struct view *src_view = window_manager_find_managed_window(&g_window_manager, dragged);
    struct window_node *src_node = src_view ? view_find_window_node(src_view, dragged->id) : NULL;

    static const int dirs[DROP_ZONE_COUNT] = { STACK, DIR_NORTH, DIR_EAST, DIR_SOUTH, DIR_WEST };
    CGRect rects[DROP_OVERLAY_MAX_ZONES];

    int display_count = 0;
    uint32_t *display_list = display_manager_active_display_list(&display_count);
    for (int d = 0; d < display_count; ++d) {
        struct view *view = space_manager_find_view(&g_space_manager, display_space_id(display_list[d]));
        if (!view || view->layout != VIEW_BSP || !view->root) continue;

        for (struct window_node *node = window_node_find_first_leaf(view->root); node; node = window_node_find_next_leaf(node)) {
            if (!node->window_count) continue;

            // its own tile: nothing to do alone; a stack can only be split from its edges
            bool own = node == src_node;
            if (own && node->window_count < 2) continue;

            struct area a = node->zoom ? node->zoom->area : node->area;
            CGRect zr[DROP_ZONE_COUNT];
            mouse_drop_zone_rects(CGRectMake(a.x, a.y, a.w, a.h), zr);

            for (int z = own ? 1 : 0; z < DROP_ZONE_COUNT; ++z) {
                if (g_drop_zone_count >= DROP_OVERLAY_MAX_ZONES) break;
                if (zr[z].size.width <= 0 || zr[z].size.height <= 0) continue;
                rects[g_drop_zone_count] = zr[z];
                g_drop_zones[g_drop_zone_count++] = (struct mouse_drop_zone_entry) { node, dirs[z] };
            }
        }
    }

    debug("%s: %d zones\n", __FUNCTION__, g_drop_zone_count);
    //
    // NOTE: the zones go above the dragged window (and every normal window), or it would hide the
    // very zones it is over. The snap preview stays below it.
    //
    struct drop_overlay_anchor anchor = mouse_drop_overlay_anchor();
    anchor.rel_wid = 0;
    anchor.level = CGWindowLevelForKey(kCGFloatingWindowLevelKey);
    anchor.sub_level = 0;
    if (g_drop_zone_count) drop_overlay_set_zones(rects, g_drop_zone_count, anchor);
}

static void mouse_drop_zones_hover(struct window_node *node, int insert_dir)
{
    int index = -1;
    if (g_drop_zones_active && node && insert_dir) {
        for (int i = 0; i < g_drop_zone_count; ++i) {
            if (g_drop_zones[i].node == node && g_drop_zones[i].insert_dir == insert_dir) { index = i; break; }
        }
    }
    if (index == g_drop_zone_hover) return;
    g_drop_zone_hover = index;
    drop_overlay_set_hover(index);
}

static void mouse_drop_snap_show(CGRect rect)
{
    g_drop_snap_shown = true;
    drop_overlay_set_snap(rect, mouse_drop_overlay_anchor());
}

static void mouse_drop_snap_hide(void)
{
    if (!g_drop_snap_shown) return;
    g_drop_snap_shown = false;
    drop_overlay_hide_snap();
}

static void mouse_drop_zones_deactivate(void)
{
    mouse_drop_snap_hide();
    if (!g_drop_zones_active) return;
    g_drop_zones_active = false;
    g_drop_zone_count = 0;
    g_drop_zone_hover = -1;
    drop_overlay_hide_zones();
}

//
#define FLOAT_FADE_ALPHA    0.2f
#define FLOAT_FADE_DURATION 0.15f
#define FLOAT_FADE_MAX      64

//
// NOTE: the fades are sent to the scripting addition one window at a time, each a round trip to
// the Dock, and checking which windows are on screen asks the window server about every window.
// Doing that on the event loop stalled the drag right when the zones appeared, so it all runs
// on its own queue. g_faded_windows belongs to that queue.
//
static uint32_t g_faded_windows[FLOAT_FADE_MAX];
static int g_faded_window_count;
static bool g_floats_faded;

static dispatch_queue_t mouse_fade_queue(void)
{
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("yabai.float-fade", DISPATCH_QUEUE_SERIAL);
        dispatch_set_target_queue(queue, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
    });
    return queue;
}

static void mouse_fade_floating_windows(uint32_t dragged_wid)
{
    mouse_drop_zones_activate();
    if (g_floats_faded) return;
    g_floats_faded = true;

    uint32_t *candidates = malloc(sizeof(uint32_t) * FLOAT_FADE_MAX);
    int count = 0;

    table_for (struct window *window, g_window_manager.window, {
        if (count >= FLOAT_FADE_MAX) break;
        if (window->id == dragged_wid || !window->is_root || !window->is_eligible) continue;
        if (window_manager_find_managed_window(&g_window_manager, window))         continue;
        if (window->application->is_hidden || window_check_flag(window, WINDOW_MINIMIZE)) continue;
        candidates[count++] = window->id;
    })

    dispatch_async(mouse_fade_queue(), ^{
        g_faded_window_count = 0;
        for (int i = 0; i < count; ++i) {
            uint8_t ordered_in = 0;
            SLSWindowIsOrderedIn(g_connection, candidates[i], &ordered_in);
            if (!ordered_in)                                   continue;
            if (!space_is_visible(window_space(candidates[i]))) continue;

            if (scripting_addition_set_opacity(candidates[i], FLOAT_FADE_ALPHA, FLOAT_FADE_DURATION)) {
                g_faded_windows[g_faded_window_count++] = candidates[i];
            }
        }
        free(candidates);
    });
}

static void mouse_unfade_floating_windows(void)
{
    mouse_drop_zones_deactivate();
    if (!g_floats_faded) return;
    g_floats_faded = false;

    bool enabled = g_window_manager.enable_window_opacity;
    uint32_t focused = g_window_manager.focused_window_id;
    float active = g_window_manager.active_window_opacity;
    float normal = g_window_manager.normal_window_opacity;

    dispatch_async(mouse_fade_queue(), ^{
        for (int i = 0; i < g_faded_window_count; ++i) {
            float opacity = enabled ? (g_faded_windows[i] == focused ? active : normal) : 1.0f;
            scripting_addition_set_opacity(g_faded_windows[i], opacity, FLOAT_FADE_DURATION);
        }
        g_faded_window_count = 0;
    });
}

static inline bool view_is_empty_bsp(struct view *view)
{
    return view && view->layout == VIEW_BSP && view->root && !view->root->left && !view->root->right && view->root->window_count == 0;
}

//
// NOTE: dragging a floating window (with the mouse modifier) over tiled windows shows the
// usual drop zones, and dropping tiles it there. Plain title-bar drags still move it freely.
//
static struct window *mouse_floating_drop_target(CGPoint point, struct view **dst_view, struct window_node **dst_node)
{
    uint64_t cursor_sid = display_space_id(display_manager_point_display_id(point));
    *dst_view = space_manager_find_view(&g_space_manager, cursor_sid);
    *dst_node = NULL;
    if (!*dst_view || (*dst_view)->layout != VIEW_BSP) return NULL;

    struct window *window = mouse_drop_target_window(*dst_view, point, g_mouse_state.window->id);
    if (!window || window == g_mouse_state.window) return NULL;

    *dst_node = view_find_window_node(*dst_view, window->id);
    return *dst_node ? window : NULL;
}

static void mouse_clear_feedback(void)
{
    mouse_drop_zones_hover(NULL, 0);
    mouse_drop_snap_hide();
    if (g_mouse_state.feedback_node) {
        g_mouse_state.feedback_node->insert_dir = 0;
        insert_feedback_destroy(g_mouse_state.feedback_node);
        g_mouse_state.feedback_node = NULL;
    }
}

static void mouse_floating_drag_feedback(CGPoint point)
{
    mouse_fade_floating_windows(g_mouse_state.window->id);

    struct view *dst_view;
    struct window_node *b_node;
    struct window *window = mouse_floating_drop_target(point, &dst_view, &b_node);

    int insert_dir = 0;
    if (window) {
        switch (mouse_determine_drop_action(&g_mouse_state, NULL, window, point)) {
        case MOUSE_DROP_ACTION_STACK:
        case MOUSE_DROP_ACTION_SWAP:        insert_dir = STACK;     break;
        case MOUSE_DROP_ACTION_WARP_TOP:    insert_dir = DIR_NORTH; break;
        case MOUSE_DROP_ACTION_WARP_RIGHT:  insert_dir = DIR_EAST;  break;
        case MOUSE_DROP_ACTION_WARP_BOTTOM: insert_dir = DIR_SOUTH; break;
        case MOUSE_DROP_ACTION_WARP_LEFT:   insert_dir = DIR_WEST;  break;
        case MOUSE_DROP_ACTION_NONE:                                break;
        }
    }

    mouse_drop_snap_hide();
    mouse_drop_zones_hover(insert_dir ? b_node : NULL, insert_dir);
}

static void mouse_floating_drop(CGPoint point)
{
    mouse_clear_feedback();

    struct view *dst_view;
    struct window_node *b_node;
    struct window *window = mouse_floating_drop_target(point, &dst_view, &b_node);

    if (!window) {
        //
        // NOTE: an empty bsp space is one big drop zone.
        //
        if (view_is_empty_bsp(dst_view)) {
            window_clear_flag(g_mouse_state.window, WINDOW_FLOAT);
            struct view *view = space_manager_tile_window_on_space(&g_space_manager, g_mouse_state.window, dst_view->sid);
            window_manager_add_managed_window(&g_window_manager, g_mouse_state.window, view);
        }
        return;
    }

    enum mouse_drop_action drop_action = mouse_determine_drop_action(&g_mouse_state, NULL, window, point);
    mouse_drop_floating_window(&g_window_manager, dst_view, b_node, g_mouse_state.window, window, drop_action);
}

//
// NOTE: on macOS 27, Mission Control is detected from a "type 3" space being created/destroyed.
// That pairing can get out of sync (seen after sleep/wake on 27.3), leaving yabai convinced
// Mission Control is open: every mouse event, and most space commands, are then ignored until
// yabai restarts. Verify against what is actually on screen: while Mission Control is open,
// WindowManager shows several untitled windows at layers 14..19; otherwise there are none.
//
static bool mission_control_overlay_is_visible(void)
{
    CFArrayRef window_list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, 0);
    if (!window_list) return true; // can't tell; trust the flag

    bool found = false;
    for (CFIndex i = 0; i < CFArrayGetCount(window_list); ++i) {
        CFDictionaryRef dictionary = CFArrayGetValueAtIndex(window_list, i);
        if (CFDictionaryGetValue(dictionary, kCGWindowName)) continue;

        CFStringRef owner = CFDictionaryGetValue(dictionary, kCGWindowOwnerName);
        CFNumberRef layer_ref = CFDictionaryGetValue(dictionary, kCGWindowLayer);
        if (!owner || !layer_ref) continue;

        int layer = 0;
        CFNumberGetValue(layer_ref, kCFNumberIntType, &layer);

        if ((CFEqual(owner, CFSTR("WindowManager")) && layer >= 14 && layer <= 19) ||
            (CFEqual(owner, CFSTR("Dock")) && layer == 18)) {
            found = true;
            break;
        }
    }

    CFRelease(window_list);
    return found;
}

static EVENT_HANDLER(MISSION_CONTROL_EXIT);

//
// Returns true if Mission Control really is active. If yabai's flag says it is but nothing is on
// screen, clear the flag (running the normal exit handling) and return false.
//
static bool mission_control_verify_active(void)
{
    if (!mission_control_is_active()) return false;
    if (!workspace_is_macos_goldengate()) return true;
    if (mission_control_overlay_is_visible()) return true;

    debug("%s: mission-control flag was stale, clearing\n", __FUNCTION__);
    g_mission_control_sid = 0;
    EVENT_HANDLER_MISSION_CONTROL_EXIT(NULL, 0);
    return false;
}

//
// NOTE: right button held while dragging a floating window: resize it (modifier-resize style:
// the corner nearest the cursor, or all edges from the middle third) until the right button is
// released, then go on moving it.
//
static void mouse_rmb_resize_begin(CGPoint point)
{
    struct window *window = g_mouse_state.window;
    if (!window || window_manager_find_managed_window(&g_window_manager, window)) {
        debug("%s: ignoring right button: %s\n", __FUNCTION__, window ? "window is tiled" : "no window");
        return;
    }
    if (g_mouse_state.current_action != MOUSE_MODE_NONE && g_mouse_state.current_action != MOUSE_MODE_MOVE) {
        debug("%s: ignoring right button during action %d\n", __FUNCTION__, g_mouse_state.current_action);
        return;
    }

    CGRect frame = window_ax_frame(window);
    g_mouse_state.rmb_resize = true;
    g_mouse_state.current_action = MOUSE_MODE_RESIZE;
    g_mouse_state.window_frame = frame;
    g_mouse_state.resize_frame = frame;
    g_mouse_state.resize_origin = point;
    g_mouse_state.down_location = point;
    g_mouse_state.resize_virtual = false;
    g_mouse_state.resize_center = false;
    g_mouse_state.last_moved_time = 0;
    g_mouse_state.direction = 0;

    CGPoint mid = { CGRectGetMidX(frame), CGRectGetMidY(frame) };
    if (fabsf((float) (point.x - mid.x)) < frame.size.width / 6.0f &&
        fabsf((float) (point.y - mid.y)) < frame.size.height / 6.0f) {
        g_mouse_state.direction = HANDLE_LEFT | HANDLE_RIGHT | HANDLE_TOP | HANDLE_BOTTOM;
        g_mouse_state.resize_center = true;
    } else {
        g_mouse_state.direction |= point.x < mid.x ? HANDLE_LEFT : HANDLE_RIGHT;
        g_mouse_state.direction |= point.y < mid.y ? HANDLE_TOP  : HANDLE_BOTTOM;
    }

    debug("%s: window %d handles 0x%x\n", __FUNCTION__, window->id, g_mouse_state.direction);
}

static void mouse_rmb_resize_end(CGPoint point)
{
    struct window *window = g_mouse_state.window;
    if (!g_mouse_state.rmb_resize || !window) return;

    CGRect f = g_mouse_state.resize_virtual ? g_mouse_state.resize_frame : window_ax_frame(window);
    if (g_mouse_state.resize_virtual) window_manager_set_window_frame(window, f.origin.x, f.origin.y, f.size.width, f.size.height);
    window_manager_live_resize_end();

    g_mouse_state.rmb_resize = false;
    g_mouse_state.resize_virtual = false;
    g_mouse_state.resize_center = false;
    g_mouse_state.direction = 0;
    g_mouse_state.current_action = MOUSE_MODE_MOVE;
    g_mouse_state.window_frame = f;
    g_mouse_state.down_location = point;

    debug("%s: window %d -> {%.0f,%.0f %.0fx%.0f}, moving again\n", __FUNCTION__, window->id, f.origin.x, f.origin.y, f.size.width, f.size.height);
}

static EVENT_HANDLER(MOUSE_DOWN)
{
    if (param1 & MOUSE_RMB_DURING_DRAG) {
        if (!mission_control_is_active()) mouse_rmb_resize_begin(CGEventGetLocation(context));
        goto out;
    }

    if (mission_control_verify_active())                 goto out;
    if (g_mouse_state.current_action != MOUSE_MODE_NONE) goto out;

    CGPoint point = CGEventGetLocation(context);
    debug("%s: %.2f, %.2f\n", __FUNCTION__, point.x, point.y);

    struct window *window = window_manager_find_window_at_point(&g_window_manager, point);
    if (!window) window = window_manager_track_untracked_window(&g_space_manager, &g_window_manager, window_manager_window_id_at_point(point));
    if (!window || window_check_flag(window, WINDOW_FULLSCREEN)) goto out;

    g_mouse_state.window = window;
    g_mouse_state.window_floating = !window_manager_find_managed_window(&g_window_manager, window);
    g_mouse_state.rmb_resize = false;
    g_mouse_state.window_frame = g_mouse_state.window->frame;
    g_mouse_state.down_location = point;
    g_mouse_state.direction = 0;
    mouse_shake_reset(point.x);
    g_mouse_state.snap_zone = MOUSE_SNAP_NONE;
    g_mouse_state.shake_floated = false;
    g_mouse_state.resize_float = false;
    g_mouse_state.move_dragged = false;
    g_mouse_state.drag_far = false;
    g_mouse_state.resize_virtual = false;
    g_mouse_state.resize_frame = window->frame;
    g_mouse_state.resize_center = false;
    g_mouse_state.resize_origin = point;

    int64_t button = CGEventGetIntegerValueField(context, kCGMouseEventButtonNumber);
    uint8_t mod = (uint8_t) param1;

    if (button == kCGMouseButtonLeft && g_mouse_state.modifier == mod) {
        g_mouse_state.current_action = g_mouse_state.action1;
    } else if (button == kCGMouseButtonRight && g_mouse_state.modifier == mod) {
        g_mouse_state.current_action = g_mouse_state.action2;
    }

    //
    // NOTE: a lone tile (one stack filling the whole space) can't be resized: there is no split
    // line to move. Ignore modifier resizes, and hold native edge drags at the tile's frame.
    //
    struct view *lock_view = window_manager_find_managed_window(&g_window_manager, window);
    g_mouse_state.resize_locked = lock_view && lock_view->layout == VIEW_BSP && lock_view->root &&
                                  !lock_view->root->left && !lock_view->root->right;
    if (g_mouse_state.resize_locked && g_mouse_state.current_action == MOUSE_MODE_RESIZE) {
        g_mouse_state.current_action = MOUSE_MODE_NONE;
    }


    if (g_mouse_state.current_action == MOUSE_MODE_NONE) {
        //
        // NOTE: remember which edges a native (non-modifier) resize grabbed: the ones within a few
        // px of the cursor. Live resize follows only these.
        //
        const float grab = 8.0f;
        CGRect f = window->frame;
        if (fabsf((float) (point.x - f.origin.x))           <= grab) g_mouse_state.direction |= HANDLE_LEFT;
        if (fabsf((float) (point.x - CGRectGetMaxX(f)))     <= grab) g_mouse_state.direction |= HANDLE_RIGHT;
        if (fabsf((float) (point.y - f.origin.y))           <= grab) g_mouse_state.direction |= HANDLE_TOP;
        if (fabsf((float) (point.y - CGRectGetMaxY(f)))     <= grab) g_mouse_state.direction |= HANDLE_BOTTOM;
    }

    //
    // NOTE: remember double-clicks for the title-bar maximize -> float behaviour, but not on a
    // window edge: double-clicking an edge is macOS "extend this edge to the screen edge", which
    // should just snap back.
    //
    if (button == kCGMouseButtonLeft && g_mouse_state.current_action == MOUSE_MODE_NONE &&
        g_mouse_state.direction == 0 &&
        CGEventGetIntegerValueField(context, kCGMouseEventClickState) == 2) {
        g_mouse_state.dblclick_wid = window->id;
        g_mouse_state.dblclick_time = read_os_timer();
    }

    debug("%s: window %d action %d handles 0x%x frame {%.0f,%.0f %.0fx%.0f}\n", __FUNCTION__, window->id, g_mouse_state.current_action, g_mouse_state.direction,
          window->frame.origin.x, window->frame.origin.y, window->frame.size.width, window->frame.size.height);

    if (g_mouse_state.current_action == MOUSE_MODE_RESIZE) {
        CGPoint frame_mid = { CGRectGetMidX(g_mouse_state.window_frame), CGRectGetMidY(g_mouse_state.window_frame) };
        if (point.x < frame_mid.x) g_mouse_state.direction |= HANDLE_LEFT;
        if (point.y < frame_mid.y) g_mouse_state.direction |= HANDLE_TOP;
        if (point.x > frame_mid.x) g_mouse_state.direction |= HANDLE_RIGHT;
        if (point.y > frame_mid.y) g_mouse_state.direction |= HANDLE_BOTTOM;

        //
        // NOTE: grabbing the middle third of the window (both ways) resizes from the center:
        // all four edges move together.
        //
        CGRect wf = g_mouse_state.window_frame;
        if (fabsf((float) (point.x - frame_mid.x)) < wf.size.width / 6.0f &&
            fabsf((float) (point.y - frame_mid.y)) < wf.size.height / 6.0f) {
            g_mouse_state.direction = HANDLE_LEFT | HANDLE_RIGHT | HANDLE_TOP | HANDLE_BOTTOM;
            g_mouse_state.resize_center = true;
        }

        //
        // NOTE: the quadrant picks a corner (two edges). For a tiled window, drop any edge of that
        // corner that lies on the screen edge (no split line to move), so a diagonal drag resizes
        // the split instead of floating the window. If neither edge has a split line (e.g. a
        // full-screen tile), keep both: resizing then floats the window.
        //
        struct view *resize_view = window_manager_find_managed_window(&g_window_manager, window);
        struct window_node *resize_node = resize_view ? view_find_window_node(resize_view, window->id) : NULL;
        if (resize_node) {
            uint8_t dir = g_mouse_state.direction, keep = 0;
            if ((dir & HANDLE_LEFT)   && window_node_fence(resize_node, DIR_WEST))  keep |= HANDLE_LEFT;
            if ((dir & HANDLE_RIGHT)  && window_node_fence(resize_node, DIR_EAST))  keep |= HANDLE_RIGHT;
            if ((dir & HANDLE_TOP)    && window_node_fence(resize_node, DIR_NORTH)) keep |= HANDLE_TOP;
            if ((dir & HANDLE_BOTTOM) && window_node_fence(resize_node, DIR_SOUTH)) keep |= HANDLE_BOTTOM;
            if (keep) g_mouse_state.direction = keep;
        }
    }

out:
    CFRelease(context);
}

static EVENT_HANDLER(MOUSE_UP)
{
    if (param1 & MOUSE_RMB_DURING_DRAG) {
        mouse_rmb_resize_end(CGEventGetLocation(context));
        goto out;
    }

    if (mission_control_is_active()) goto out;
    if (!g_mouse_state.window)       goto res;

    if (!__sync_bool_compare_and_swap(&g_mouse_state.window->id_ptr, &g_mouse_state.window->id, &g_mouse_state.window->id)) {
        debug("%s: %d has been marked invalid by the system, ignoring event..\n", __FUNCTION__, g_mouse_state.window->id);
        goto err;
    }

    if (window_check_flag(g_mouse_state.window, WINDOW_FULLSCREEN)) {
        debug("%s: %d is transitioning into native-fullscreen mode, ignoring event..\n", __FUNCTION__, g_mouse_state.window->id);
        goto err;
    }

    CGPoint point = CGEventGetLocation(context);
    debug("%s: %.2f, %.2f\n", __FUNCTION__, point.x, point.y);

    struct view *src_view = window_manager_find_managed_window(&g_window_manager, g_mouse_state.window);

    //
    // NOTE: a click (the cursor never went more than a few px from mouse-down) is not a move or
    // resize, even if the window's frame changed meanwhile (e.g. a stack re-flowed on focus).
    // The one exception is a title-bar double-click maximize that happened while the button was
    // down: float the window at its new size.
    //
    if (!g_mouse_state.drag_far) {
        mouse_clear_feedback();
        if (mouse_point_on_stack_tab_border(src_view, g_mouse_state.window, point)) {
            mouse_focus_stacked_window(src_view, g_mouse_state.window);
        }
        if (src_view && mouse_double_click_pending(&g_mouse_state, g_mouse_state.window->id)) {
            struct mouse_window_info click_info;
            mouse_window_info_populate(&g_mouse_state, &click_info);
            if (click_info.changed_size) {
                window_manager_make_window_floating(&g_space_manager, &g_window_manager, g_mouse_state.window, true, false);
            }
        }
        goto err;
    }

    if (mouse_snap_candidate(src_view)) {
        struct view *snap_view = NULL;
        uint32_t snap_did = 0;
        enum mouse_snap_zone zone = mouse_determine_snap_zone(point, &snap_view, &snap_did);
        if (zone != MOUSE_SNAP_NONE) {
            mouse_clear_feedback();
            mouse_drop_snap(&g_space_manager, &g_window_manager, src_view, g_mouse_state.window, snap_view, snap_did, zone);
            goto err;
        }
    }

    if (!src_view) {
        if (mouse_floating_window_is_armed()) {
            mouse_floating_drop(point);
        }
        goto err;
    }

    struct mouse_window_info info;
    mouse_window_info_populate(&g_mouse_state, &info);

    if (info.changed_position && !info.changed_size) {
        uint64_t cursor_sid = display_space_id(display_manager_point_display_id(point));
        struct view *dst_view = space_manager_find_view(&g_space_manager, cursor_sid);

        struct window *window = mouse_drop_target_window(dst_view, point, g_mouse_state.window->id);
        if (window == g_mouse_state.window) window = NULL;

        struct window_node *a_node = view_find_window_node(src_view, g_mouse_state.window->id);
        struct window_node *b_node = window ? view_find_window_node(dst_view, window->id) : NULL;

        //
        // NOTE: a stacked window dropped onto an edge of its own stack splits it out of the stack.
        //
        bool same_stack = a_node && a_node == b_node && a_node->window_count > 1 && src_view->layout == VIEW_BSP;
        enum mouse_drop_action drop_action = (a_node && b_node && (a_node != b_node || same_stack))
                                           ? mouse_determine_drop_action(&g_mouse_state, a_node, window, point)
                                           : MOUSE_DROP_ACTION_NONE;

        if (g_mouse_state.feedback_node) {
            g_mouse_state.feedback_node->insert_dir = 0;
            insert_feedback_destroy(g_mouse_state.feedback_node);
            g_mouse_state.feedback_node = NULL;
        }

        if (a_node && b_node && (a_node != b_node || (same_stack && drop_action != MOUSE_DROP_ACTION_NONE))) {
            switch (drop_action) {
            case MOUSE_DROP_ACTION_STACK: {
                mouse_drop_action_stack(&g_window_manager, src_view, g_mouse_state.window, dst_view, window);
            } break;
            case MOUSE_DROP_ACTION_SWAP: {
                mouse_drop_action_swap(&g_window_manager, src_view, a_node, g_mouse_state.window, dst_view, b_node, window);
            } break;
            case MOUSE_DROP_ACTION_WARP_TOP: {
                mouse_drop_action_warp(&g_window_manager, src_view, a_node, g_mouse_state.window, dst_view, b_node, window, SPLIT_X, CHILD_FIRST);
            } break;
            case MOUSE_DROP_ACTION_WARP_RIGHT: {
                mouse_drop_action_warp(&g_window_manager, src_view, a_node, g_mouse_state.window, dst_view, b_node, window, SPLIT_Y, CHILD_SECOND);
            } break;
            case MOUSE_DROP_ACTION_WARP_BOTTOM: {
                mouse_drop_action_warp(&g_window_manager, src_view, a_node, g_mouse_state.window, dst_view, b_node, window, SPLIT_X, CHILD_SECOND);
            } break;
            case MOUSE_DROP_ACTION_WARP_LEFT: {
                mouse_drop_action_warp(&g_window_manager, src_view, a_node, g_mouse_state.window, dst_view, b_node, window, SPLIT_Y, CHILD_FIRST);
            } break;
            case MOUSE_DROP_ACTION_NONE: {
                // dropped on another window but on no drop zone: back to its place in the layout
                mouse_drop_no_target(&g_space_manager, &g_window_manager, src_view, dst_view, g_mouse_state.window, a_node);
            } break;
            }
        } else if (a_node) {
            //
            // NOTE: with mouse_drop_float on, a tiled window dropped outside every drop zone on its
            // own space (or on the center of its own stack) becomes floating where it was dropped.
            //
            bool should_float = g_mouse_state.drop_float &&
                                src_view->sid == dst_view->sid &&
                                (!b_node || (same_stack && drop_action == MOUSE_DROP_ACTION_NONE));

            if (should_float) {
                bool was_stacked = a_node->window_count > 1;
                window_manager_make_window_floating(&g_space_manager, &g_window_manager, g_mouse_state.window, true, false);
                if (was_stacked) mouse_pop_to_stack_pop_size(g_mouse_state.window, point);
            } else {
                mouse_drop_no_target(&g_space_manager, &g_window_manager, src_view, dst_view, g_mouse_state.window, a_node);
            }
        }
    } else if (info.changed_position || info.changed_size) {
        //
        // NOTE: with mouse_drop_float on, resizing a window that fills the whole space (a lone
        // tile or a full-screen stack) floats it at its new size.
        //
        //
        // NOTE: finish a live resize. If a moved edge was the edge of the screen (no split line
        // to move), or the resize came from a title-bar double-click, float the window at its
        // new size instead of snapping it back.
        //
        struct window_node *node = view_find_window_node(src_view, g_mouse_state.window->id);

        if (mouse_is_stack_tab_edge_grab(node, point)) {
            mouse_focus_stacked_window(src_view, g_mouse_state.window);
            goto err;
        }

        bool can_tile_resize = node && src_view->layout == VIEW_BSP && !g_mouse_state.resize_float &&
                               !mouse_double_click_pending(&g_mouse_state, g_mouse_state.window->id) &&
                               view_live_resize_node(src_view, node, g_mouse_state.window->id, g_mouse_state.window_frame, g_mouse_state.resize_virtual ? g_mouse_state.resize_frame : g_mouse_state.window->frame, g_mouse_state.direction, true);

        debug("%s: resize end window %d node %d layout %d resize_float %d dblclick %d -> %s\n", __FUNCTION__,
              g_mouse_state.window->id, node != NULL, src_view->layout, g_mouse_state.resize_float,
              mouse_double_click_pending(&g_mouse_state, g_mouse_state.window->id),
              can_tile_resize ? "tile" : (g_mouse_state.drop_float ? "float" : "snap back"));

        if (can_tile_resize) {
            view_flush(src_view);
        } else if (g_mouse_state.drop_float || mouse_double_click_pending(&g_mouse_state, g_mouse_state.window->id)) {
            window_manager_make_window_floating(&g_space_manager, &g_window_manager, g_mouse_state.window, true, false);
        } else {
            mouse_drop_try_adjust_bsp_grid(&g_window_manager, src_view, g_mouse_state.window, &info);
        }
    } else if (mouse_point_on_stack_tab_border(src_view, g_mouse_state.window, point)) {
        // a drag on a tab border that left the window where it was: act like a tab click
        mouse_focus_stacked_window(src_view, g_mouse_state.window);
    }

err:
    //
    // NOTE: a proxied modifier resize of a window that ends up floating (it was floating, or it
    // floated on release): give the real window the tracked frame. The animation takes over its
    // proxy. (A tiled window got its frame from the final layout flush already.)
    //
    if (g_mouse_state.window && g_mouse_state.resize_virtual &&
        __sync_bool_compare_and_swap(&g_mouse_state.window->id_ptr, &g_mouse_state.window->id, &g_mouse_state.window->id) &&
        !window_manager_find_managed_window(&g_window_manager, g_mouse_state.window)) {
        CGRect f = g_mouse_state.resize_frame;
        window_manager_animate_window((struct window_capture) { g_mouse_state.window, f.origin.x, f.origin.y, f.size.width, f.size.height });
    }
    g_mouse_state.resize_virtual = false;
    window_manager_live_resize_end();
    g_mouse_state.window = NULL;
res:
    g_mouse_state.rmb_resize = false;
    mouse_unfade_floating_windows();
    g_mouse_state.current_action = MOUSE_MODE_NONE;
out:
    CFRelease(context);
}

static EVENT_HANDLER(MOUSE_DRAGGED)
{
    //
    // NOTE: a mouse that reports very often (high polling rate, or a virtual HID driver such as
    // Karabiner's or LinearMouse's in between) can queue drag events faster than a window move
    // (a round trip to the Dock) completes, and the window falls behind the cursor. Only handle
    // the newest queued drag event; it carries the latest position.
    //
    if (param1 != __atomic_load_n(&__mouse_drag_seq, __ATOMIC_ACQUIRE)) goto out;

    if (mission_control_is_active()) goto out;
    if (!g_mouse_state.window)       goto out;

    if (!__sync_bool_compare_and_swap(&g_mouse_state.window->id_ptr, &g_mouse_state.window->id, &g_mouse_state.window->id)) {
        debug("%s: %d has been marked invalid by the system, ignoring event..\n", __FUNCTION__, g_mouse_state.window->id);
        g_mouse_state.window = NULL;
        g_mouse_state.current_action = MOUSE_MODE_NONE;
        CFRelease(context);
        return;
    }

    CGPoint point = CGEventGetLocation(context);
    debug("%s: %.2f, %.2f\n", __FUNCTION__, point.x, point.y);

    if (!g_mouse_state.drag_far &&
        (fabsf((float) (point.x - g_mouse_state.resize_origin.x)) > 3.0f ||
         fabsf((float) (point.y - g_mouse_state.resize_origin.y)) > 3.0f)) {
        g_mouse_state.drag_far = true;
    }

    if (g_mouse_state.resize_locked && g_mouse_state.current_action == MOUSE_MODE_NONE &&
        !CGSizeEqualToSize(g_mouse_state.window->frame.size, g_mouse_state.window_frame.size)) {
        uint64_t now = read_os_timer();
        float dt = ((float) now - g_mouse_state.last_moved_time) * (1000.0f / (float) read_os_freq());
        if (dt >= 16.0f) {
            g_mouse_state.last_moved_time = now;
            struct view *lock_view = window_manager_find_managed_window(&g_window_manager, g_mouse_state.window);
            struct window_node *lock_node = lock_view ? view_find_window_node(lock_view, g_mouse_state.window->id) : NULL;
            if (lock_node) {
                struct area a = window_node_window_area(lock_node, g_mouse_state.window->id);
                window_manager_set_window_frame(g_mouse_state.window, a.x, a.y, a.w, a.h);
            }
        }
        goto out;
    }

    if (g_mouse_state.current_action == MOUSE_MODE_MOVE) {
        CGPoint new_point = { g_mouse_state.window_frame.origin.x + (point.x - g_mouse_state.down_location.x),
                              g_mouse_state.window_frame.origin.y + (point.y - g_mouse_state.down_location.y) };

        uint32_t did = display_manager_point_display_id(new_point);
        if (did) {
            CGRect bounds = display_bounds_constrained(did, false);
            if (new_point.y < bounds.origin.y) new_point.y = bounds.origin.y;
        }

        if (!scripting_addition_move_window(g_mouse_state.window->id, new_point.x, new_point.y)) {
            window_manager_move_window(g_mouse_state.window, new_point.x, new_point.y);
        }

        if (!g_mouse_state.move_dragged && (point.x != g_mouse_state.down_location.x || point.y != g_mouse_state.down_location.y)) {
            g_mouse_state.move_dragged = true;
            //
            // NOTE: bring the dragged window to the front of its layer. Clicking an unfocused
            // window raises it, but one that already has focus may sit behind windows that were
            // reordered since (e.g. the stack it was just dragged out of), and would slide under
            // them.
            //
            scripting_addition_order_window(g_mouse_state.window->id, 1, 0);
        }
    } else if (g_mouse_state.current_action == MOUSE_MODE_RESIZE && g_window_manager.live_resize_proxy) {
        //
        // NOTE: proxied modifier resize. Track the frame ourselves (from the start frame and the
        // total cursor movement) and show it by stretching a snapshot; the real window is resized
        // once, on mouse-up.
        //
        uint64_t event_time = read_os_timer();
        float dt = ((float) event_time - g_mouse_state.last_moved_time) * (1000.0f / (float)read_os_freq());
        if (dt < 8.0f) goto out;

        CGRect s = g_mouse_state.window_frame;
        CGPoint o = g_mouse_state.resize_origin;
        uint8_t dir = g_mouse_state.direction;
        float gx, gy;

        if (g_mouse_state.resize_center) {
            float cx = CGRectGetMidX(s), cy = CGRectGetMidY(s);
            gx = (float) (point.x - o.x) * (o.x >= cx ? 1.0f : -1.0f);
            gy = (float) (point.y - o.y) * (o.y >= cy ? 1.0f : -1.0f);
            gx = fmaxf(gx, (100.0f - (float) s.size.width)  / 2.0f);
            gy = fmaxf(gy, (100.0f - (float) s.size.height) / 2.0f);
        } else {
            gx = (float) (point.x - o.x);
            gy = (float) (point.y - o.y);
        }

        CGRect f = s;
        if (g_mouse_state.resize_center) {
            if (dir & HANDLE_LEFT)   { f.origin.x -= gx; f.size.width  += gx; }
            if (dir & HANDLE_RIGHT)  {                   f.size.width  += gx; }
            if (dir & HANDLE_TOP)    { f.origin.y -= gy; f.size.height += gy; }
            if (dir & HANDLE_BOTTOM) {                   f.size.height += gy; }
        } else {
            if (dir & HANDLE_LEFT)   { float d = fminf(gx, (float) s.size.width  - 100.0f); f.origin.x += d; f.size.width  -= d; }
            if (dir & HANDLE_RIGHT)  { f.size.width  = fmaxf(100.0f, (float) s.size.width  + gx); }
            if (dir & HANDLE_TOP)    { float d = fminf(gy, (float) s.size.height - 100.0f); f.origin.y += d; f.size.height -= d; }
            if (dir & HANDLE_BOTTOM) { f.size.height = fmaxf(100.0f, (float) s.size.height + gy); }
        }

        g_mouse_state.resize_virtual = true;
        g_mouse_state.resize_frame = f;
        g_mouse_state.last_moved_time = event_time;

        //
        // A floating window, or a tiled one whose resize will float it (no split line to move),
        // has no live layout step below; show just its own proxy here.
        //
        struct view *rview = window_manager_find_managed_window(&g_window_manager, g_mouse_state.window);
        if (!rview || g_mouse_state.resize_float || rview->layout != VIEW_BSP) {
            mouse_live_resize_proxy_step(NULL, g_mouse_state.window->id);
        }
    } else if (g_mouse_state.current_action == MOUSE_MODE_RESIZE) {
        uint64_t event_time = read_os_timer();
        float dt = ((float) event_time - g_mouse_state.last_moved_time) * (1000.0f / (float)read_os_freq());
        if (dt < 67.67f) goto out;

        int dx = point.x - g_mouse_state.down_location.x;
        int dy = point.y - g_mouse_state.down_location.y;

        if (g_mouse_state.resize_center) {
            //
            // NOTE: resize from the center: every grabbed edge moves together. The side of the
            // center the cursor started on is "outward": moving that way grows the window, moving
            // the other way (toward and past where the center was) keeps shrinking it.
            //
            CGRect s = g_mouse_state.window_frame;
            float cx = CGRectGetMidX(s), cy = CGRectGetMidY(s);
            CGPoint o = g_mouse_state.resize_origin;
            float sx = o.x >= cx ? 1.0f : -1.0f;
            float sy = o.y >= cy ? 1.0f : -1.0f;
            float gx = (float) (point.x - o.x) * sx;
            float gy = (float) (point.y - o.y) * sy;
            gx = fmaxf(gx, (100.0f - (float) s.size.width)  / 2.0f);
            gy = fmaxf(gy, (100.0f - (float) s.size.height) / 2.0f);

            CGRect f = s;
            uint8_t dir = g_mouse_state.direction;
            if (dir & HANDLE_LEFT)   { f.origin.x -= gx; f.size.width  += gx; }
            if (dir & HANDLE_RIGHT)  {                   f.size.width  += gx; }
            if (dir & HANDLE_TOP)    { f.origin.y -= gy; f.size.height += gy; }
            if (dir & HANDLE_BOTTOM) {                   f.size.height += gy; }

            window_manager_set_window_frame(g_mouse_state.window, f.origin.x, f.origin.y, f.size.width, f.size.height);
        } else {
            window_manager_resize_window_relative_internal(g_mouse_state.window, g_mouse_state.window->frame, g_mouse_state.direction, dx, dy, false);
        }

        g_mouse_state.last_moved_time = event_time;
        g_mouse_state.down_location = point;
    }

    struct view *src_view = window_manager_find_managed_window(&g_window_manager, g_mouse_state.window);

    if (!src_view && (g_mouse_state.current_action == MOUSE_MODE_NONE || g_mouse_state.current_action == MOUSE_MODE_MOVE) &&
        window_check_flag(g_mouse_state.window, WINDOW_FLOAT)) {
        if (mouse_shake_update(point.x)) {
            g_mouse_state.shake_armed = !g_mouse_state.shake_armed;
            debug("%s: window %d drop %s by shake\n", __FUNCTION__, g_mouse_state.window->id, g_mouse_state.shake_armed ? "started" : "cancelled");
            if (!g_mouse_state.shake_armed) {
                mouse_clear_feedback();
                g_mouse_state.snap_zone = MOUSE_SNAP_NONE;
                mouse_unfade_floating_windows();
            }
        }
    }

    //
    // NOTE: shaking a tiled window while dragging it floats it right away, and turns off drop
    // zones and snapping for the rest of the drag.
    //
    if (src_view && !g_mouse_state.shake_floated && g_mouse_state.current_action != MOUSE_MODE_RESIZE) {
        struct mouse_window_info shake_info;
        mouse_window_info_populate(&g_mouse_state, &shake_info);
        if (shake_info.changed_position && !shake_info.changed_size) {
            if (mouse_shake_update(point.x)) {
                g_mouse_state.shake_armed = false;
                mouse_clear_feedback();
                mouse_drop_zones_deactivate();
                g_mouse_state.snap_zone = MOUSE_SNAP_NONE;
                // any window shaken out of the layout takes the stack_pop_grid size, stacked or not
                window_manager_make_window_floating(&g_space_manager, &g_window_manager, g_mouse_state.window, true, false);
                mouse_pop_to_stack_pop_size(g_mouse_state.window, point);
                g_mouse_state.shake_floated = window_check_flag(g_mouse_state.window, WINDOW_FLOAT);
                if (g_mouse_state.shake_floated) g_mouse_state.window_floating = true;
                if (g_mouse_state.shake_floated) goto out;
            }
        }
    }

    if (mouse_snap_candidate(src_view)) {
        struct view *snap_view = NULL;
        uint32_t snap_did = 0;
        enum mouse_snap_zone zone = mouse_determine_snap_zone(point, &snap_view, &snap_did);
        if (zone != MOUSE_SNAP_NONE) {
            mouse_snap_feedback(snap_view, zone);
            g_mouse_state.snap_zone = zone;
            goto out;
        } else if (g_mouse_state.snap_zone != MOUSE_SNAP_NONE) {
            mouse_clear_feedback();
            g_mouse_state.snap_zone = MOUSE_SNAP_NONE;
        }
    }

    if (!src_view) {

        if (mouse_floating_window_is_armed()) {
            mouse_floating_drag_feedback(point);
        }
        goto out;
    }

    struct mouse_window_info info;
    mouse_window_info_populate(&g_mouse_state, &info);

    if (info.changed_position && !info.changed_size) {
        uint64_t cursor_sid = display_space_id(display_manager_point_display_id(point));
        struct view *dst_view = space_manager_find_view(&g_space_manager, cursor_sid);

        struct window *window = mouse_drop_target_window(dst_view, point, g_mouse_state.window->id);
        if (window == g_mouse_state.window) window = NULL;

        //
        // NOTE: past the drop threshold, fade floating windows so the layout behind them shows.
        //
        float fdx = (float) (point.x - g_mouse_state.down_location.x);
        float fdy = (float) (point.y - g_mouse_state.down_location.y);
        float fth = (float) (g_mouse_state.drop_threshold > 0 ? g_mouse_state.drop_threshold : 0);
        if (fdx*fdx + fdy*fdy >= fth*fth) mouse_fade_floating_windows(g_mouse_state.window->id);

        struct window_node *a_node = view_find_window_node(src_view, g_mouse_state.window->id);
        struct window_node *b_node = window ? view_find_window_node(dst_view, window->id) : NULL;

        bool same_stack = a_node && a_node == b_node && a_node->window_count > 1 && src_view->layout == VIEW_BSP;
        enum mouse_drop_action drop_action = (a_node && b_node && (a_node != b_node || same_stack))
                                           ? mouse_determine_drop_action(&g_mouse_state, a_node, window, point)
                                           : MOUSE_DROP_ACTION_NONE;

        int insert_dir = 0;
        if (a_node && b_node && (a_node != b_node || (same_stack && drop_action != MOUSE_DROP_ACTION_NONE))) {
            switch (drop_action) {
            case MOUSE_DROP_ACTION_STACK:
            case MOUSE_DROP_ACTION_SWAP:        insert_dir = STACK;     break;
            case MOUSE_DROP_ACTION_WARP_TOP:    insert_dir = DIR_NORTH; break;
            case MOUSE_DROP_ACTION_WARP_RIGHT:  insert_dir = DIR_EAST;  break;
            case MOUSE_DROP_ACTION_WARP_BOTTOM: insert_dir = DIR_SOUTH; break;
            case MOUSE_DROP_ACTION_WARP_LEFT:   insert_dir = DIR_WEST;  break;
            case MOUSE_DROP_ACTION_NONE:                                break;
            }
        }
        mouse_drop_snap_hide();
        mouse_drop_zones_hover(insert_dir ? b_node : NULL, insert_dir);
    } else if (info.changed_size && !g_mouse_state.resize_float && src_view->layout == VIEW_BSP) {
        //
        // NOTE: live resize: move the split lines with the window's edges as it is resized.
        //
        uint64_t now = read_os_timer();
        float dt = ((float) now - g_mouse_state.last_moved_time) * (1000.0f / (float) read_os_freq());
        debug("%s: live resize window %d dt %.1f\n", __FUNCTION__, g_mouse_state.window->id, dt);
        float min_dt = g_window_manager.live_resize_proxy ? 8.0f : 33.0f;
        if (g_mouse_state.current_action == MOUSE_MODE_RESIZE || dt >= min_dt) {
            if (g_mouse_state.current_action != MOUSE_MODE_RESIZE) g_mouse_state.last_moved_time = now;

            struct window_node *node = view_find_window_node(src_view, g_mouse_state.window->id);
            if (node && !mouse_is_stack_tab_edge_grab(node, point)) {
                if (view_live_resize_node(src_view, node, g_mouse_state.window->id, g_mouse_state.window_frame, g_mouse_state.resize_virtual ? g_mouse_state.resize_frame : g_mouse_state.window->frame, g_mouse_state.direction, true)) {
                    if (!mouse_live_resize_proxy_step(src_view, g_mouse_state.window->id)) {
                        view_flush_except(src_view, g_mouse_state.window->id);
                    }
                } else if (g_mouse_state.drop_float) {
                    //
                    // NOTE: a moved edge with no split line behind it (a screen edge) floats the
                    // window on release; with mouse_drop_float off it keeps tiling and the
                    // resize snaps back to the layout instead.
                    //
                    g_mouse_state.resize_float = true;
                    if (g_mouse_state.resize_virtual) mouse_live_resize_proxy_step(NULL, g_mouse_state.window->id);
                }
            }
        }
    }

out:
    CFRelease(context);
}

static EVENT_HANDLER(MOUSE_MOVED)
{
    if (g_window_manager.ffm_mode == FFM_DISABLED) goto out;
    if (mission_control_is_active())               goto out;
    if (g_mouse_state.ffm_window_id)               goto out;

    if (__atomic_load_n(&__pending_gesture, __ATOMIC_RELAXED)) goto out;
    uint64_t last_gesture_time = __atomic_load_n(&__last_gesture_time, __ATOMIC_RELAXED);
    float dt = ((float) read_os_timer() - last_gesture_time) * (1000.0f / (float)read_os_freq());
    if (dt < 1250.0f) goto out;

    CGPoint point = CGEventGetLocation(context);
    struct window *window = window_manager_find_window_at_point(&g_window_manager, point);

    if (window) {
        if (window->id == g_window_manager.focused_window_id) goto out;
        if (!window_manager_is_window_eligible(window))       goto out;

        if (g_window_manager.ffm_mode == FFM_AUTOFOCUS) {

            //
            // NOTE(asmvik): Look for a window with role AXSheet or AXDrawer
            // and forward focus to it because we are not allowed to focus the main
            // window in these cases.
            //

            CFArrayRef window_list = SLSCopyAssociatedWindows(g_connection, window->id);
            if (window_list) {
                int window_count = CFArrayGetCount(window_list);

                uint32_t child_wid;
                for (int i = 0; i < window_count; ++i) {
                    CFNumberGetValue(CFArrayGetValueAtIndex(window_list, i), kCFNumberSInt32Type, &child_wid);
                    struct window *child = window_manager_find_window(&g_window_manager, child_wid);
                    if (!child) continue;

                    CFTypeRef role = window_role(child);
                    if (!role) continue;

                    bool valid = CFEqual(role, kAXSheetRole) || CFEqual(role, kAXDrawerRole);
                    CFRelease(role);

                    if (valid) {
                        window = child;
                        break;
                    }
                }

                CFRelease(window_list);
            }

            window_manager_focus_window_without_raise(&window->application->psn, window->id);
            g_mouse_state.ffm_window_id = window->id;
        } else if (g_window_manager.ffm_mode == FFM_AUTORAISE) {

            //
            // NOTE(asmvik): If any **floating** window would be fully occluded by
            // autoraising the window below the cursor we do not actually perform the
            // focus change, as it is likely that the user is trying to reach for the
            // smaller window that sits on top of the window we would otherwise raise.
            //

            bool occludes_window = false;

            int window_count;
            uint32_t *window_list = space_window_list(g_space_manager.current_space_id, &window_count, false);

            if (window_list) {
                for (int i = 0; i < window_count; ++i) {
                    uint32_t wid = window_list[i];
                    if (wid == window->id) break;

                    struct window *sub_window = window_manager_find_window(&g_window_manager, wid);
                    if (!sub_window) continue;

                    if (!window_check_flag(sub_window, WINDOW_FLOAT))                     continue;
                    if (window_level(window->id) != window_level(sub_window->id))         continue;
                    if (window_sub_level(window->id) != window_sub_level(sub_window->id)) continue;

                    if (CGRectContainsRect(window->frame, sub_window->frame)) {
                        occludes_window = true;
                        break;
                    }
                }
            }

            if (!occludes_window) {
                window_manager_focus_window_with_raise(&window->application->psn, window->id, window->ref);
                g_mouse_state.ffm_window_id = window->id;
            }
        }
    } else {
        uint32_t cursor_did = display_manager_point_display_id(point);
        if (g_display_manager.current_display_id == cursor_did) goto out;

        CGRect bounds = display_bounds_constrained(cursor_did, false);
        if (!cgrect_contains_point(bounds, point)) goto out;

        uint32_t wid = display_manager_focus_display_with_window_at_point(point);
        if (!wid) display_manager_set_active_display_id(cursor_did);
        g_mouse_state.ffm_window_id = wid;
    }

out:
    CFRelease(context);
}

static EVENT_HANDLER(MISSION_CONTROL_SHOW_ALL_WINDOWS)
{
    debug("%s:\n", __FUNCTION__);
    g_mission_control_mode = MISSION_CONTROL_MODE_SHOW_ALL_WINDOWS;
    event_signal_push(SIGNAL_MISSION_CONTROL_ENTER, (void*)(uintptr_t)g_mission_control_mode);
}

static EVENT_HANDLER(MISSION_CONTROL_SHOW_FRONT_WINDOWS)
{
    debug("%s:\n", __FUNCTION__);
    g_mission_control_mode = MISSION_CONTROL_MODE_SHOW_FRONT_WINDOWS;
    event_signal_push(SIGNAL_MISSION_CONTROL_ENTER, (void*)(uintptr_t)g_mission_control_mode);
}

static EVENT_HANDLER(MISSION_CONTROL_SHOW_DESKTOP)
{
    debug("%s:\n", __FUNCTION__);
    g_mission_control_mode = MISSION_CONTROL_MODE_SHOW_DESKTOP;
    event_signal_push(SIGNAL_MISSION_CONTROL_ENTER, (void*)(uintptr_t)g_mission_control_mode);
}

static EVENT_HANDLER(MISSION_CONTROL_ENTER)
{
    debug("%s:\n", __FUNCTION__);
    g_mission_control_mode = MISSION_CONTROL_MODE_SHOW;

    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 0.1f * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        event_loop_post(&g_event_loop, MISSION_CONTROL_CHECK_FOR_EXIT, NULL, 0);
    });

    event_signal_push(SIGNAL_MISSION_CONTROL_ENTER, (void*)(uintptr_t)g_mission_control_mode);
}

static EVENT_HANDLER(MISSION_CONTROL_CHECK_FOR_EXIT)
{
    if (!mission_control_is_active()) return;

    CFArrayRef window_list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, 0);
    int window_count = CFArrayGetCount(window_list);
    bool found = false;

    for (int i = 0; i < window_count; ++i) {
        CFDictionaryRef dictionary = CFArrayGetValueAtIndex(window_list, i);

        CFStringRef name = CFDictionaryGetValue(dictionary, kCGWindowName);
        if (name) continue;

        CFStringRef owner = CFDictionaryGetValue(dictionary, kCGWindowOwnerName);
        if (!owner) continue;

        CFNumberRef layer_ref = CFDictionaryGetValue(dictionary, kCGWindowLayer);
        if (!layer_ref) continue;

        uint64_t layer = 0;
        CFNumberGetValue(layer_ref, CFNumberGetType(layer_ref), &layer);
        if (layer != 18) continue;

        if (CFEqual(CFSTR("Dock"), owner)) {
            found = true;
            break;
        }
    }

    if (found) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 0.1f * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            event_loop_post(&g_event_loop, MISSION_CONTROL_CHECK_FOR_EXIT, NULL, 0);
        });
    } else {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 0.0f), dispatch_get_main_queue(), ^{
            event_loop_post(&g_event_loop, MISSION_CONTROL_EXIT, NULL, 0);
        });
    }

    CFRelease(window_list);
}

static EVENT_HANDLER(MISSION_CONTROL_EXIT)
{
    debug("%s:\n", __FUNCTION__);

    if (g_window_manager.menubar_opacity != 1.0f) {
        float alpha = space_is_fullscreen(g_space_manager.current_space_id) ? 1.0f : g_window_manager.menubar_opacity;
        SLSSetMenuBarInsetAndAlpha(g_connection, 0, 1, alpha);
    }

    if (g_mission_control_mode == MISSION_CONTROL_MODE_SHOW || g_mission_control_mode == MISSION_CONTROL_MODE_SHOW_ALL_WINDOWS) {
        window_manager_correct_for_mission_control_changes(&g_space_manager, &g_window_manager);
    }

    event_signal_push(SIGNAL_MISSION_CONTROL_EXIT, (void*)(uintptr_t)g_mission_control_mode);
    g_mission_control_mode = MISSION_CONTROL_MODE_INACTIVE;
}

static EVENT_HANDLER(DOCK_DID_RESTART)
{
    debug("%s:\n", __FUNCTION__);

    if (workspace_is_macos_monterey() ||
        workspace_is_macos_ventura() ||
        workspace_is_macos_sonoma() ||
        workspace_is_macos_sequoia() ||
        workspace_is_macos_tahoe() ||
        workspace_is_macos_goldengate()) {
        mission_control_unobserve();
        mission_control_observe();
    }

    event_signal_push(SIGNAL_DOCK_DID_RESTART, NULL);
}

static enum ffm_mode ffm_value;
static int is_menu_open = 0;

static EVENT_HANDLER(MENU_OPENED)
{
    debug("%s\n", __FUNCTION__);
    ++is_menu_open;

    if (is_menu_open == 1) {
        ffm_value = g_window_manager.ffm_mode;
        g_window_manager.ffm_mode = FFM_DISABLED;
    }
}

static EVENT_HANDLER(MENU_CLOSED)
{
    debug("%s\n", __FUNCTION__);
    --is_menu_open;

    if (is_menu_open == 0) {
        g_window_manager.ffm_mode = ffm_value;
    } else if (is_menu_open < 0) {
        is_menu_open = 0;
    }
}

static EVENT_HANDLER(MENU_BAR_HIDDEN_CHANGED)
{
    debug("%s:\n", __FUNCTION__);
    space_manager_mark_spaces_invalid(&g_space_manager);
    event_signal_push(SIGNAL_MENU_BAR_HIDDEN_CHANGED, NULL);
}

static EVENT_HANDLER(DOCK_DID_CHANGE_PREF)
{
    debug("%s:\n", __FUNCTION__);
    space_manager_mark_spaces_invalid(&g_space_manager);
    event_signal_push(SIGNAL_DOCK_DID_CHANGE_PREF, NULL);
}

//
// NOTE: re-flow the stack that window `context` is in (scheduled shortly after a window returns to
// a stack, once it is actually on screen).
//
static EVENT_HANDLER(STACK_REFLOW)
{
    uint32_t wid = (uint32_t)(intptr_t) context;
    struct window *window = window_manager_find_window(&g_window_manager, wid);
    if (!window) return;

    struct view *view = window_manager_find_managed_window(&g_window_manager, window);
    struct window_node *node = view ? view_find_window_node(view, wid) : NULL;
    if (node && node->window_count > 1) window_node_restack(view, node);
}

//
// NOTE: a tiled window came back larger than its tile and was asked again; if it is still
// larger, that is its minimum size. Re-layout with it.
//
static EVENT_HANDLER(MIN_SIZE_PROBE)
{
    uint32_t wid = (uint32_t)(intptr_t) context;
    struct window *window = window_manager_find_window(&g_window_manager, wid);
    if (!window) return;
    if (g_mouse_state.window == window && g_mouse_state.current_action != MOUSE_MODE_NONE) return;

    struct view *view = window_manager_find_managed_window(&g_window_manager, window);
    struct window_node *node = view ? view_find_window_node(view, wid) : NULL;
    if (!node) return;

    // it is going back and forth between sizes (see window_is_fighting_tile_size): not a minimum
    if (window->size_fight.count > 1) return;

    struct area wa = window_node_window_area(node, wid);
    CGRect f = window_ax_frame(window);
    bool learned = false;

    if (f.size.width > wa.w + MIN_SIZE_SLACK && f.size.width > window->min_w) {
        window->min_w = f.size.width;
        learned = true;
    }
    if (f.size.height > wa.h + MIN_SIZE_SLACK && f.size.height > window->min_h) {
        window->min_h = f.size.height;
        learned = true;
    }

    if (learned) {
        debug("%s: window %d minimum size %.0fx%.0f\n", __FUNCTION__, wid, window->min_w, window->min_h);
        view_update(view);
        view_flush(view);
    }
}

//
// NOTE: the windows of a view can't all get their minimum size: float the one with the largest
// minimum, repeatedly, until the rest fit.
//
static EVENT_HANDLER(MIN_SIZE_CHECK)
{
    uint64_t sid = (uint64_t)(intptr_t) context;
    struct view *view = space_manager_find_view(&g_space_manager, sid);
    if (!view) return;

    bool floated = false;
    for (int tries = 0; tries < 32; ++tries) {
        view_update(view);
        struct window *window = view_min_size_overflow_window(view);
        if (!window) break;

        debug("%s: floating window %d (minimum %.0fx%.0f) so space %lld fits\n", __FUNCTION__, window->id, window->min_w, window->min_h, sid);
        window_manager_make_window_floating(&g_space_manager, &g_window_manager, window, true, false);
        if (!window_check_flag(window, WINDOW_FLOAT)) break;
        floated = true;
    }

    if (floated) {
        view_update(view);
        view_flush(view);
    }
}

static EVENT_HANDLER(STARTUP_RESCAN)
{
    bool added = window_manager_retry_startup_applications(&g_space_manager, &g_window_manager);
    debug("%s: %s\n", __FUNCTION__, added ? "found more windows" : "nothing new");
}

static EVENT_HANDLER(ANIMATION_CHECK)
{
    int count = window_manager_abort_stale_animations(g_window_manager.window_animation_duration + 1.0f);
    debug("%s: finished %d stale animation(s)\n", __FUNCTION__, count);
}

static EVENT_HANDLER(SYSTEM_WOKE)
{
    debug("%s:\n", __FUNCTION__);

    //
    // NOTE: a drag or Mission Control session that was in progress when the system slept never
    // got its matching "up"/"exit" event. Start clean.
    //
    mission_control_verify_active();
    mouse_drop_zones_deactivate();
    if (g_mouse_state.feedback_node) {
        g_mouse_state.feedback_node->insert_dir = 0;
        insert_feedback_destroy(g_mouse_state.feedback_node);
        g_mouse_state.feedback_node = NULL;
    }
    window_manager_live_resize_end();
    g_mouse_state.window = NULL;
    g_mouse_state.current_action = MOUSE_MODE_NONE;

    //
    // NOTE: animations interrupted by sleep, or started while displays come back, can stall.
    //
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1.0f * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        event_loop_post(&g_event_loop, ANIMATION_CHECK, NULL, 0);
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3.0f * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        event_loop_post(&g_event_loop, ANIMATION_CHECK, NULL, 0);
    });

    struct window *focused_window = window_manager_find_window(&g_window_manager, g_window_manager.focused_window_id);
    if (focused_window) {
        window_manager_set_window_opacity(&g_window_manager, focused_window, g_window_manager.active_window_opacity);
        window_manager_center_mouse(&g_window_manager, focused_window);
    }

    event_signal_push(SIGNAL_SYSTEM_WOKE, NULL);
}

static EVENT_HANDLER(DAEMON_MESSAGE)
{
    TIME_FUNCTION;

    // space commands refuse to run while Mission Control is active; don't let a stale flag block them
    mission_control_verify_active();

    FILE *rsp         = NULL;
    int bytes_read    = 0;
    int bytes_to_read = 0;

    if (read(param1, &bytes_to_read, sizeof(int)) == sizeof(int)) {
        char *message = ts_alloc_unaligned(bytes_to_read);

        do {
            int cur_read = read(param1, message+bytes_read, bytes_to_read-bytes_read);
            if (cur_read <= 0) break;

            bytes_read += cur_read;
        } while (bytes_read < bytes_to_read);

        if ((bytes_read == bytes_to_read) && (rsp = fdopen(param1, "w"))) {
            debug_message(__FUNCTION__, message);
            handle_message(rsp, message);

            fflush(rsp);
            fclose(rsp);

            return;
        }
    }

    socket_close(param1);
}
#pragma clang diagnostic pop

static void *event_loop_run(void *context)
{
    struct event *head, *next;
    struct event_loop *event_loop = context;

    while (event_loop->is_running) {
        NSAutoreleasePool *pool = [[NSAutoreleasePool alloc] init];

        for (;;) {
            profile_begin();

            do {
                head = __atomic_load_n(&event_loop->head, __ATOMIC_RELAXED);
                next = __atomic_load_n(&head->next, __ATOMIC_RELAXED);
                if (!next) goto empty;
            } while (!__sync_bool_compare_and_swap(&event_loop->head, head, next));

            switch (__atomic_load_n(&next->type, __ATOMIC_RELAXED)) {
#define EVENT_TYPE_ENTRY(value) case value: EVENT_HANDLER_##value(__atomic_load_n(&next->context, __ATOMIC_RELAXED), __atomic_load_n(&next->param1, __ATOMIC_RELAXED)); break;
                EVENT_TYPE_LIST
#undef EVENT_TYPE_ENTRY
            }

            event_signal_flush();
            ts_reset();

            profile_end_and_print();
        }

empty:
        [pool drain];
        sem_wait(event_loop->semaphore);
    }

    return NULL;
}

void event_loop_post(struct event_loop *event_loop, enum event_type type, void *context, int param1)
{
    bool success;
    struct event *tail, *new_tail;

    new_tail = memory_pool_push(&event_loop->pool, sizeof(struct event));
    __atomic_store_n(&new_tail->type, type, __ATOMIC_RELEASE);
    __atomic_store_n(&new_tail->param1, param1, __ATOMIC_RELEASE);
    __atomic_store_n(&new_tail->context, context, __ATOMIC_RELEASE);
    __atomic_store_n(&new_tail->next, NULL, __ATOMIC_RELEASE);
    __asm__ __volatile__ ("" ::: "memory");

    do {
        tail = __atomic_load_n(&event_loop->tail, __ATOMIC_RELAXED);
        success = __sync_bool_compare_and_swap(&tail->next, NULL, new_tail);
    } while (!success);
    __sync_bool_compare_and_swap(&event_loop->tail, tail, new_tail);

    sem_post(event_loop->semaphore);
}

bool event_loop_begin(struct event_loop *event_loop)
{
    if (!memory_pool_init(&event_loop->pool, KILOBYTES(512))) return false;

    event_loop->semaphore = sem_open("yabai_event_loop_semaphore", O_CREAT, 0600, 0);
    sem_unlink("yabai_event_loop_semaphore");
    if (event_loop->semaphore == SEM_FAILED) return false;

    event_loop->head = memory_pool_push(&event_loop->pool, sizeof(struct event));
    event_loop->head->next = NULL;
    event_loop->tail = event_loop->head;

    event_loop->is_running = true;
    pthread_create(&event_loop->thread, NULL, &event_loop_run, event_loop);

    return true;
}
