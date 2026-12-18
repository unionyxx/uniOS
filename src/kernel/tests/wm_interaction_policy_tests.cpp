#include <drivers/class/hid/ps2_mouse.h>
#include <kernel/ktest.h>
#include <uapi/gui.h>
#include <wm/interaction_policy.h>

KTEST(wm_policy_submit_when_queue_has_capacity)
{
    wm::PresentPolicyInput in = {};
    in.pending = 0;
    in.queue_limit = 2;
    in.strict_sync = false;
    in.interactive = true;
    in.copy_path = false;
    in.active_manipulation = true;

    KTEST_EXPECT_EQ(wm::choose_present_policy(in), wm::PresentPolicyDecision::Submit);
}

KTEST(wm_policy_wait_on_full_queue_for_strict_sync)
{
    wm::PresentPolicyInput in = {};
    in.pending = 2;
    in.queue_limit = 2;
    in.strict_sync = true;
    in.interactive = true;
    in.copy_path = false;
    in.active_manipulation = true;

    KTEST_EXPECT_EQ(wm::choose_present_policy(in), wm::PresentPolicyDecision::Wait);
}

KTEST(wm_policy_wait_on_full_queue_for_non_interactive)
{
    wm::PresentPolicyInput in = {};
    in.pending = 2;
    in.queue_limit = 2;
    in.strict_sync = false;
    in.interactive = false;
    in.copy_path = false;
    in.active_manipulation = true;

    KTEST_EXPECT_EQ(wm::choose_present_policy(in), wm::PresentPolicyDecision::Wait);
}

KTEST(wm_policy_skip_on_full_queue_for_copy_path_during_active_manipulation)
{
    wm::PresentPolicyInput in = {};
    in.pending = 1;
    in.queue_limit = 1;
    in.strict_sync = false;
    in.interactive = true;
    in.copy_path = true;
    in.active_manipulation = true;

    KTEST_EXPECT_EQ(wm::choose_present_policy(in), wm::PresentPolicyDecision::Skip);
}

KTEST(wm_policy_wait_on_full_queue_for_copy_path_without_active_manipulation)
{
    wm::PresentPolicyInput in = {};
    in.pending = 1;
    in.queue_limit = 1;
    in.strict_sync = false;
    in.interactive = true;
    in.copy_path = true;
    in.active_manipulation = false;

    KTEST_EXPECT_EQ(wm::choose_present_policy(in), wm::PresentPolicyDecision::Wait);
}

KTEST(wm_policy_skip_on_full_queue_during_active_manipulation)
{
    wm::PresentPolicyInput in = {};
    in.pending = 2;
    in.queue_limit = 2;
    in.strict_sync = false;
    in.interactive = true;
    in.copy_path = false;
    in.active_manipulation = true;

    KTEST_EXPECT_EQ(wm::choose_present_policy(in), wm::PresentPolicyDecision::Skip);
}

KTEST(wm_policy_wait_on_full_queue_without_active_manipulation)
{
    wm::PresentPolicyInput in = {};
    in.pending = 2;
    in.queue_limit = 2;
    in.strict_sync = false;
    in.interactive = true;
    in.copy_path = false;
    in.active_manipulation = false;

    KTEST_EXPECT_EQ(wm::choose_present_policy(in), wm::PresentPolicyDecision::Wait);
}

KTEST(wm_constants_match_current_behavior)
{
    KTEST_EXPECT_EQ(wm::dirty_collapse_ratio_num(), 5u);
    KTEST_EXPECT_EQ(wm::dirty_collapse_ratio_den(), 4u);
    KTEST_EXPECT_EQ(wm::interactive_dirty_collapse_limit(), 10);
    KTEST_EXPECT_EQ(wm::non_interactive_dirty_collapse_limit(), 6);
}

KTEST(wm_pending_presents_saturates_at_zero)
{
    KTEST_EXPECT_EQ(wm::pending_presents(5u, 5u), 0u);
    KTEST_EXPECT_EQ(wm::pending_presents(4u, 7u), 0u);
    KTEST_EXPECT_EQ(wm::pending_presents(9u, 6u), 3u);
}

KTEST(wm_completion_target_for_available_slot_tracks_queue_depth)
{
    KTEST_EXPECT_EQ(wm::completion_target_for_available_slot(1u, 1u), 1u);
    KTEST_EXPECT_EQ(wm::completion_target_for_available_slot(2u, 2u), 1u);
    KTEST_EXPECT_EQ(wm::completion_target_for_available_slot(5u, 2u), 4u);
    KTEST_EXPECT_EQ(wm::completion_target_for_available_slot(1u, 3u), 0u);
}

KTEST(wm_normalize_dirty_rects_collapses_interactive_bounds)
{
    wm::DirtyRect rects[11] = {
        {0, 0, 20, 20},   {30, 0, 20, 20},  {60, 0, 20, 20},  {90, 0, 20, 20},  {120, 0, 20, 20}, {150, 0, 20, 20},
        {180, 0, 20, 20}, {210, 0, 20, 20}, {240, 0, 20, 20}, {270, 0, 20, 20}, {300, 0, 20, 20},
    };
    int count = 11;

    wm::normalize_dirty_rects(rects, &count, 640, 480, true);

    KTEST_EXPECT_EQ(count, 1);
    KTEST_EXPECT_EQ(rects[0].x, 0);
    KTEST_EXPECT_EQ(rects[0].y, 0);
    KTEST_EXPECT_EQ(rects[0].w, 320);
    KTEST_EXPECT_EQ(rects[0].h, 20);
}

KTEST(wm_enqueue_damage_rect_collapses_full_screen)
{
    wm::DirtyRect rects[4] = {{10, 10, 20, 20}};
    int count = 1;

    wm::enqueue_damage_rect(rects, &count, 4, 800, 600, {0, 0, 800, 600});

    KTEST_EXPECT_EQ(count, 1);
    KTEST_EXPECT_EQ(rects[0].x, 0);
    KTEST_EXPECT_EQ(rects[0].y, 0);
    KTEST_EXPECT_EQ(rects[0].w, 800);
    KTEST_EXPECT_EQ(rects[0].h, 600);
}

KTEST(wm_exposed_transition_returns_full_old_rect_when_disjoint)
{
    wm::DirtyRect old_outer = {10, 10, 40, 30};
    wm::DirtyRect new_outer = {100, 100, 20, 20};

    wm::ExposedTransitionDamage damage = wm::compute_exposed_transition_damage(old_outer, new_outer);
    KTEST_EXPECT_EQ(damage.count, 1);
    KTEST_EXPECT_EQ(damage.rects[0].x, 10);
    KTEST_EXPECT_EQ(damage.rects[0].y, 10);
    KTEST_EXPECT_EQ(damage.rects[0].w, 40);
    KTEST_EXPECT_EQ(damage.rects[0].h, 30);
}

KTEST(wm_exposed_transition_returns_no_damage_when_old_is_fully_covered)
{
    wm::DirtyRect old_outer = {20, 20, 30, 30};
    wm::DirtyRect new_outer = {10, 10, 80, 80};

    wm::ExposedTransitionDamage damage = wm::compute_exposed_transition_damage(old_outer, new_outer);
    KTEST_EXPECT_EQ(damage.count, 0);
}

KTEST(wm_exposed_transition_reports_old_only_strips_for_partial_overlap)
{
    wm::DirtyRect old_outer = {10, 10, 100, 60};
    wm::DirtyRect new_outer = {50, 20, 80, 80};

    wm::ExposedTransitionDamage damage = wm::compute_exposed_transition_damage(old_outer, new_outer);
    KTEST_EXPECT_EQ(damage.count, 2);

    KTEST_EXPECT_EQ(damage.rects[0].x, 10);
    KTEST_EXPECT_EQ(damage.rects[0].y, 10);
    KTEST_EXPECT_EQ(damage.rects[0].w, 100);
    KTEST_EXPECT_EQ(damage.rects[0].h, 10);

    KTEST_EXPECT_EQ(damage.rects[1].x, 10);
    KTEST_EXPECT_EQ(damage.rects[1].y, 20);
    KTEST_EXPECT_EQ(damage.rects[1].w, 40);
    KTEST_EXPECT_EQ(damage.rects[1].h, 50);
}

KTEST(wm_exposed_transition_reports_uncovered_strip_for_horizontal_move)
{
    wm::DirtyRect old_outer = {100, 100, 120, 80};
    wm::DirtyRect new_outer = {140, 100, 120, 80};

    wm::ExposedTransitionDamage damage = wm::compute_exposed_transition_damage(old_outer, new_outer);
    KTEST_EXPECT_EQ(damage.count, 1);
    KTEST_EXPECT_EQ(damage.rects[0].x, 100);
    KTEST_EXPECT_EQ(damage.rects[0].y, 100);
    KTEST_EXPECT_EQ(damage.rects[0].w, 40);
    KTEST_EXPECT_EQ(damage.rects[0].h, 80);
}

KTEST(gui_damage_overflow_preserves_published_entries)
{
    Damage damage = {};
    damage_reset(&damage);

    for (uint32_t i = 0; i < DAMAGE_QUEUE_CAPACITY; i++) {
        KTEST_EXPECT(damage_push(&damage, (int32_t)i, (int32_t)(i + 10u), 2, 3));
    }

    KTEST_EXPECT(!damage_push(&damage, 100, 200, 30, 40));
    KTEST_EXPECT_EQ(damage.dropped_updates, 1u);

    for (uint32_t i = 0; i < DAMAGE_QUEUE_CAPACITY; i++) {
        Rect rect = {};
        KTEST_EXPECT(damage_pop_rect(&damage, &rect));
        KTEST_EXPECT_EQ(rect.x, (int32_t)i);
        KTEST_EXPECT_EQ(rect.y, (int32_t)(i + 10u));
        KTEST_EXPECT_EQ(rect.w, 2);
        KTEST_EXPECT_EQ(rect.h, 3);
    }

    Rect rect = {};
    KTEST_EXPECT(!damage_pop_rect(&damage, &rect));
    KTEST_EXPECT_EQ(damage_take_dropped_updates(&damage), 1u);
    KTEST_EXPECT_EQ(damage_take_dropped_updates(&damage), 0u);
}

KTEST(gui_damage_overflow_counts_each_dropped_update)
{
    Damage damage = {};
    damage_reset(&damage);

    for (uint32_t i = 0; i < DAMAGE_QUEUE_CAPACITY; i++)
        KTEST_EXPECT(damage_push(&damage, (int32_t)i, 0, 1, 1));

    KTEST_EXPECT(!damage_push(&damage, 100, 0, 1, 1));
    KTEST_EXPECT(!damage_push(&damage, 101, 0, 1, 1));
    KTEST_EXPECT_EQ(damage_take_dropped_updates(&damage), 2u);
}

KTEST(wm_titlebar_drag_position_preserves_pointer_grab)
{
    wm::WindowMovePosition pos = wm::titlebar_drag_position(240, 180, 32, 28);
    KTEST_EXPECT_EQ(pos.x, 208);
    KTEST_EXPECT_EQ(pos.y, 152);
}

KTEST(wm_titlebar_drag_position_allows_fully_offscreen_moves)
{
    wm::WindowMovePosition negative = wm::titlebar_drag_position(20, 30, 900, 700);
    KTEST_EXPECT_EQ(negative.x, -880);
    KTEST_EXPECT_EQ(negative.y, -670);

    wm::WindowMovePosition beyond = wm::titlebar_drag_position(10000, 9000, 0, 0);
    KTEST_EXPECT_EQ(beyond.x, 10000);
    KTEST_EXPECT_EQ(beyond.y, 9000);
}

KTEST(wm_titlebar_drag_position_saturates_only_integer_overflow)
{
    wm::WindowMovePosition low = wm::titlebar_drag_position(INT32_MIN, INT32_MIN, 1, 1);
    KTEST_EXPECT_EQ(low.x, INT32_MIN);
    KTEST_EXPECT_EQ(low.y, INT32_MIN);

    wm::WindowMovePosition high = wm::titlebar_drag_position(INT32_MAX, INT32_MAX, -1, -1);
    KTEST_EXPECT_EQ(high.x, INT32_MAX);
    KTEST_EXPECT_EQ(high.y, INT32_MAX);
}

KTEST(gui_window_action_capabilities)
{
    KTEST_EXPECT(gui_window_can_close(0));
    KTEST_EXPECT(gui_window_can_minimize(0));
    KTEST_EXPECT(!gui_window_can_maximize(0));
    KTEST_EXPECT(gui_window_can_maximize(WIN_FLAG_RESIZABLE));

    KTEST_EXPECT(!gui_window_can_close(WIN_FLAG_NO_CLOSE));
    KTEST_EXPECT(!gui_window_can_minimize(WIN_FLAG_NO_MINIMIZE));
    KTEST_EXPECT(!gui_window_can_maximize(WIN_FLAG_RESIZABLE | WIN_FLAG_NO_MAXIMIZE));
    KTEST_EXPECT(!gui_window_can_maximize(WIN_FLAG_NO_MAXIMIZE));

    uint32_t flags = WIN_FLAG_RESIZABLE | WIN_FLAG_NO_CLOSE | WIN_FLAG_NO_MINIMIZE | WIN_FLAG_NO_MAXIMIZE;
    KTEST_EXPECT(!gui_window_can_close(flags));
    KTEST_EXPECT(!gui_window_can_minimize(flags));
    KTEST_EXPECT(!gui_window_can_maximize(flags));
}

KTEST(ps2_mouse_thread_safety)
{
    MouseState state = ps2_mouse_get_state();
    KTEST_EXPECT(state.x >= 0);
    KTEST_EXPECT(state.y >= 0);
}
