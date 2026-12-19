#include <cassert>
#include <iostream>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ipc_hyprland.h"
#include "ipc_i3.h"

namespace {

WindowInfo win(const char* cls, int x, int y, int w, int h) {
    WindowInfo info;
    info.wm_class = cls;
    info.cmdline = {std::string("/usr/bin/") + cls};
    info.x = x;
    info.y = y;
    info.w = w;
    info.h = h;
    return info;
}

LayoutNode leaf(const char* cls, int x, int y, int w, int h) {
    LayoutNode node;
    node.type = LayoutNode::Type::Window;
    node.window = win(cls, x, y, w, h);
    return node;
}

LayoutNode split(LayoutNode::Type type, std::vector<LayoutNode> children) {
    LayoutNode node;
    node.type = type;
    node.children = std::move(children);
    return node;
}

WorkspaceTreeRestore task(const LayoutNode& layout, std::vector<std::string> ids,
                          const std::string& workspace, const std::string& output = "") {
    WorkspaceTreeRestore t;
    t.layout = &layout;
    t.matched_ids = std::move(ids);
    t.workspace = workspace;
    t.output = output;
    return t;
}

bool contains(const std::vector<std::string>& cmds, const std::string& needle) {
    for (const auto& c : cmds) {
        if (c == needle) return true;
    }
    return false;
}

bool contains_substr(const std::vector<std::string>& cmds, const std::string& needle) {
    for (const auto& c : cmds) {
        if (c.find(needle) != std::string::npos) return true;
    }
    return false;
}

size_t index_of(const std::vector<std::string>& cmds, const std::string& needle) {
    for (size_t i = 0; i < cmds.size(); ++i) {
        if (cmds[i] == needle) return i;
    }
    return cmds.size();
}

void test_sway_single_window() {
    LayoutNode layout = leaf("wezterm", 0, 0, 1920, 1080);
    auto cmds = build_tree_restore_commands({task(layout, {"101"}, "1", "HDMI-A-2")});
    std::vector<std::string> expected = {
        "[con_id=101] floating disable",
        "[con_id=101] move --no-auto-back-and-forth container to workspace \"1\"",
        "workspace --no-auto-back-and-forth \"1\"",
    };
    assert(cmds == expected);
    assert(!contains_substr(cmds, "split"));
    assert(!contains_substr(cmds, "mark"));
    assert(!contains_substr(cmds, "resize"));
    // Output binding is decoupled from tree reconstruction (H4).
    assert(!contains_substr(cmds, "move workspace to output"));
}

void test_sway_split_h_two_children() {
    LayoutNode layout = split(LayoutNode::Type::SplitH,
                              {leaf("a", 0, 0, 800, 600), leaf("b", 800, 0, 640, 600)});
    auto cmds = build_tree_restore_commands({task(layout, {"A", "B"}, "1")});
    std::vector<std::string> expected = {
        "[con_id=A] floating disable",
        "[con_id=A] move --no-auto-back-and-forth container to workspace \"1\"",
        "[con_id=B] floating disable",
        "[con_id=B] move --no-auto-back-and-forth container to workspace \"1\"",
        "workspace --no-auto-back-and-forth \"1\"",
        "[con_id=A] focus",
        "splith",
        "focus parent",
        "mark --replace tileroot_restore_1",
        "[con_id=A] focus",
        "[con_id=B] move window to mark tileroot_restore_1",
        "[con_id=A] resize set width 800 px",
        "unmark tileroot_restore_1",
    };
    assert(cmds == expected);
}

void test_sway_split_h_three_children() {
    LayoutNode layout = split(LayoutNode::Type::SplitH,
                              {leaf("a", 0, 0, 400, 600), leaf("b", 400, 0, 500, 600),
                               leaf("c", 900, 0, 600, 600)});
    auto cmds = build_tree_restore_commands({task(layout, {"A", "B", "C"}, "1")});
    assert(contains(cmds, "[con_id=A] resize set width 400 px"));
    assert(contains(cmds, "[con_id=B] resize set width 500 px"));
    assert(!contains_substr(cmds, "[con_id=C] resize set"));
    assert(!contains_substr(cmds, "splitv"));
    // All three windows are kept as children of one root container.
    assert(contains(cmds, "[con_id=B] move window to mark tileroot_restore_1"));
    assert(contains(cmds, "[con_id=C] move window to mark tileroot_restore_1"));
    assert(contains(cmds, "unmark tileroot_restore_1"));

    // Exact pairwise resize specs exist for both first children (H2).
    const auto plans = build_tree_restore_plan({task(layout, {"A", "B", "C"}, "1")});
    assert(plans.size() == 1);
    assert(plans[0].resize_specs.size() == 2);
    assert(plans[0].resize_specs[0].selector == "[con_id=A]");
    assert(plans[0].resize_specs[0].target_dim == 400);
    assert(!plans[0].resize_specs[0].split_v);
    assert(plans[0].resize_specs[1].selector == "[con_id=B]");
    assert(plans[0].resize_specs[1].target_dim == 500);
}

void test_sway_split_v_with_nested_split_second_child_adam_layout() {
    // Adam's exact Workspace 1 layout:
    // split_v(wezterm 1070x1381, split_h(wezterm 726x465, wezterm 340x465))
    LayoutNode layout =
        split(LayoutNode::Type::SplitV,
              {leaf("wezterm", 845, 640, 1070, 1381),
               split(LayoutNode::Type::SplitH,
                     {leaf("wezterm", 845, 2025, 726, 465),
                      leaf("wezterm", 1575, 2025, 340, 465)})});
    auto cmds = build_tree_restore_commands({task(layout, {"A", "B", "C"}, "1", "HDMI-A-2")});
    std::vector<std::string> expected = {
        "[con_id=A] floating disable",
        "[con_id=A] move --no-auto-back-and-forth container to workspace \"1\"",
        "[con_id=B] floating disable",
        "[con_id=B] move --no-auto-back-and-forth container to workspace \"1\"",
        "[con_id=C] floating disable",
        "[con_id=C] move --no-auto-back-and-forth container to workspace \"1\"",
        "workspace --no-auto-back-and-forth \"1\"",
        "[con_id=A] focus",
        "splitv",
        "focus parent",
        "mark --replace tileroot_restore_1",
        "[con_id=A] focus",
        "[con_id=B] move window to mark tileroot_restore_1",
        "[con_id=B] focus",
        "splith",
        "focus parent",
        "mark --replace tileroot_restore_2",
        "[con_id=B] focus",
        "[con_id=C] move window to mark tileroot_restore_2",
        "[con_id=A] resize set height 1381 px",
        "[con_id=B] resize set width 726 px",
        "unmark tileroot_restore_1",
        "unmark tileroot_restore_2",
    };
    assert(cmds == expected);
}

void test_sway_split_v_with_nested_split_first_child() {
    // split_v(split_h(A, B), C): nested split is the FIRST child. H1: the
    // root resize must target the split_h wrapper's mark, not descendant A.
    LayoutNode layout =
        split(LayoutNode::Type::SplitV,
              {split(LayoutNode::Type::SplitH,
                     {leaf("a", 0, 0, 500, 500), leaf("b", 500, 0, 500, 500)}),
               leaf("c", 0, 500, 1000, 500)});
    auto cmds = build_tree_restore_commands({task(layout, {"A", "B", "C"}, "nested")});
    std::vector<std::string> expected = {
        "[con_id=A] floating disable",
        "[con_id=A] move --no-auto-back-and-forth container to workspace \"nested\"",
        "[con_id=B] floating disable",
        "[con_id=B] move --no-auto-back-and-forth container to workspace \"nested\"",
        "[con_id=C] floating disable",
        "[con_id=C] move --no-auto-back-and-forth container to workspace \"nested\"",
        "workspace --no-auto-back-and-forth \"nested\"",
        "[con_id=A] focus",
        "splitv",
        "focus parent",
        "mark --replace tileroot_restore_1",
        "[con_id=A] focus",
        "[con_id=C] move window to mark tileroot_restore_1",
        "[con_id=A] focus",
        "splith",
        "focus parent",
        "mark --replace tileroot_restore_2",
        "[con_id=A] focus",
        "[con_id=B] move window to mark tileroot_restore_2",
        "[con_mark=tileroot_restore_2] resize set height 500 px",
        "[con_id=A] resize set width 500 px",
        "unmark tileroot_restore_1",
        "unmark tileroot_restore_2",
    };
    assert(cmds == expected);
    assert(!contains(cmds, "[con_id=A] resize set height 500 px"));
    // All marks survive until after every resize command (H1).
    assert(index_of(cmds, "unmark tileroot_restore_1") >
           index_of(cmds, "[con_mark=tileroot_restore_2] resize set height 500 px"));
    assert(index_of(cmds, "unmark tileroot_restore_2") >
           index_of(cmds, "[con_id=A] resize set width 500 px"));

    const auto plans = build_tree_restore_plan({task(layout, {"A", "B", "C"}, "nested")});
    assert(plans.size() == 1);
    assert(plans[0].resize_specs.size() == 2);
    assert(plans[0].resize_specs[0].by_mark);
    assert(plans[0].resize_specs[0].node_key == "tileroot_restore_2");
    assert(plans[0].resize_specs[0].split_v);
    assert(plans[0].resize_specs[0].target_dim == 500);
    assert(!plans[0].resize_specs[1].by_mark);
    assert(plans[0].resize_specs[1].node_key == "A");
}

void test_sway_three_level_nested_resize_targets_wrappers() {
    // split_h(split_v(split_h(A, B), C), D) — the audit's H1 repro.
    LayoutNode layout =
        split(LayoutNode::Type::SplitH,
              {split(LayoutNode::Type::SplitV,
                     {split(LayoutNode::Type::SplitH,
                            {leaf("a", 0, 0, 400, 600), leaf("b", 400, 0, 400, 600)}),
                      leaf("c", 0, 600, 800, 420)}),
               leaf("d", 800, 0, 1120, 1020)});
    const auto plans = build_tree_restore_plan({task(layout, {"A", "B", "C", "D"}, "1")});
    assert(plans.size() == 1);
    const auto& build = plans[0].build_commands;
    // Root child0 is the split_v wrapper (mark 2), not leaf A.
    assert(contains(build, "[con_mark=tileroot_restore_2] resize set width 800 px"));
    // Inside split_v, child0 is the split_h wrapper (mark 3), not leaf A.
    assert(contains(build, "[con_mark=tileroot_restore_3] resize set height 600 px"));
    // Inner split_h resizes its first leaf A directly.
    assert(contains(build, "[con_id=A] resize set width 400 px"));
    assert(!contains(build, "[con_id=A] resize set width 800 px"));
    assert(!contains(build, "[con_id=A] resize set height 600 px"));
    assert(plans[0].resize_specs.size() == 3);
    assert(plans[0].resize_specs[0].by_mark && plans[0].resize_specs[0].target_dim == 800);
    assert(plans[0].resize_specs[1].by_mark && plans[0].resize_specs[1].target_dim == 600);
    assert(!plans[0].resize_specs[2].by_mark && plans[0].resize_specs[2].target_dim == 400);
}

void test_sway_partial_match_prunes_and_collapses() {
    // split_v(A, split_h(B, C)) with B unmatched -> split_v(A, C).
    LayoutNode layout =
        split(LayoutNode::Type::SplitV,
              {leaf("a", 845, 640, 1070, 1381),
               split(LayoutNode::Type::SplitH,
                     {leaf("b", 845, 2025, 726, 465),
                      leaf("c", 1575, 2025, 340, 465)})});
    auto cmds = build_tree_restore_commands({task(layout, {"A", "", "C"}, "1")});
    assert(contains(cmds, "[con_id=A] floating disable"));
    assert(contains(cmds, "[con_id=C] floating disable"));
    assert(!contains_substr(cmds, "B]"));
    assert(!contains_substr(cmds, "splith"));
    assert(!contains_substr(cmds, "resize set width"));
    assert(contains(cmds, "[con_id=C] move window to mark tileroot_restore_1"));
    assert(contains(cmds, "[con_id=A] resize set height 1381 px"));
    assert(contains(cmds, "unmark tileroot_restore_1"));
    assert(!contains(cmds, "mark --replace tileroot_restore_2"));
    assert(!contains(cmds, "unmark tileroot_restore_2"));

    // Root split_h collapses when its first child is unmatched:
    // split_h(A, split_v(B, C)) with only B,C -> root becomes split_v(B, C).
    LayoutNode layout2 =
        split(LayoutNode::Type::SplitH,
              {leaf("a", 0, 0, 100, 100),
               split(LayoutNode::Type::SplitV,
                     {leaf("b", 0, 0, 200, 300), leaf("c", 0, 300, 200, 200)})});
    auto cmds2 = build_tree_restore_commands({task(layout2, {"", "B", "C"}, "2")});
    assert(contains(cmds2, "splitv"));
    assert(!contains(cmds2, "splith"));
    assert(contains(cmds2, "[con_id=B] resize set height 300 px"));

    // Every leaf unmatched -> nothing to do.
    auto empty = build_tree_restore_commands({task(layout, {"", "", ""}, "1")});
    assert(empty.empty());
}

void test_sway_resize_skips_nonpositive_dimensions() {
    LayoutNode layout = split(LayoutNode::Type::SplitH,
                              {leaf("a", 0, 0, 0, 600), leaf("b", 400, 0, 350, 600),
                               leaf("c", 750, 0, 300, 600)});
    auto cmds = build_tree_restore_commands({task(layout, {"A", "B", "C"}, "1")});
    assert(!contains_substr(cmds, "resize set width 0 px"));
    assert(contains(cmds, "[con_id=B] resize set width 350 px"));
    assert(!contains_substr(cmds, "[con_id=C] resize set"));
}

void test_sway_output_binding_and_escaping() {
    LayoutNode layout = leaf("app", 0, 0, 100, 100);
    // i3 quoting doubles backslashes and escapes double quotes.
    auto cmds = build_tree_restore_commands({task(layout, {"7"}, "web \"quoted\"", "DP-1\\out")}, "i3");
    assert(contains(cmds, "[con_id=7] move --no-auto-back-and-forth container to workspace \"web \\\"quoted\\\"\""));
    assert(contains(cmds, "workspace --no-auto-back-and-forth \"web \\\"quoted\\\"\""));
    assert(escape_i3_string("a\\b\"c") == "a\\\\b\\\"c");
    assert(quote_wm_string("web \"quoted\"", "i3") == "\"web \\\"quoted\\\"\"");
    assert(quote_wm_string("DP-1\\out", "i3") == "\"DP-1\\\\out\"");

    // Sway's runtime parser leaves backslashes literal: don't double them,
    // and use single quotes when the value contains a double quote (M5).
    assert(quote_wm_string("DP-1\\out", "sway") == "\"DP-1\\out\"");
    assert(quote_wm_string("web \"quoted\"", "sway") == "'web \"quoted\"'");
    assert(quote_wm_string("it's", "sway") == "\"it's\"");
    auto sway_cmds = build_tree_restore_commands({task(layout, {"7"}, "web \"quoted\"", "DP-1\\out")}, "sway");
    assert(contains(sway_cmds, "[con_id=7] move --no-auto-back-and-forth container to workspace 'web \"quoted\"'"));
    assert(contains(sway_cmds, "workspace --no-auto-back-and-forth 'web \"quoted\"'"));

    // Output binding uses --no-auto-back-and-forth and WM-aware quoting (H4/H5/M5).
    auto i3_bind = build_workspace_bind_commands("web \"quoted\"", "DP-1\\out", "i3");
    assert((i3_bind == std::vector<std::string>{
                             "workspace --no-auto-back-and-forth \"web \\\"quoted\\\"\"",
                             "move workspace to output \"DP-1\\\\out\"",
                         }));
    auto sway_bind = build_workspace_bind_commands("web \"quoted\"", "DP-1\\out", "sway");
    assert((sway_bind == std::vector<std::string>{
                               "workspace --no-auto-back-and-forth 'web \"quoted\"'",
                               "move workspace to output \"DP-1\\out\"",
                           }));
    assert(build_workspace_bind_commands("1", "", "i3").empty());
}

void test_sway_multiple_workspaces_prep_before_build() {
    LayoutNode l1 = leaf("a", 0, 0, 100, 100);
    LayoutNode l2 = leaf("b", 0, 0, 100, 100);
    auto cmds = build_tree_restore_commands(
        {task(l1, {"11"}, "1", "DP-1"), task(l2, {"22"}, "2", "DP-2")});
    std::vector<std::string> expected = {
        "[con_id=11] floating disable",
        "[con_id=11] move --no-auto-back-and-forth container to workspace \"1\"",
        "[con_id=22] floating disable",
        "[con_id=22] move --no-auto-back-and-forth container to workspace \"2\"",
        "workspace --no-auto-back-and-forth \"1\"",
        "workspace --no-auto-back-and-forth \"2\"",
    };
    assert(cmds == expected);
}

void test_place_window_and_workspace_commands_use_no_auto_back_and_forth() {
    WindowInfo floating = win("app", 10, 20, 300, 200);
    std::string cmd = build_place_window_command("77", floating, "1", true, "i3");
    assert(cmd == "[con_id=77] move --no-auto-back-and-forth container to workspace \"1\", floating enable, "
                  "move position 10 20, resize set 300 200");
    WindowInfo tiled = win("app", 0, 0, 0, 0);
    std::string tiled_cmd = build_place_window_command("77", tiled, "web \"q\"", false, "i3");
    assert(tiled_cmd == "[con_id=77] move --no-auto-back-and-forth container to workspace \"web \\\"q\\\"\", "
                        "floating disable");
    assert(workspace_switch_command("1", "i3") == "workspace --no-auto-back-and-forth \"1\"");
    assert(workspace_switch_command("1", "sway") == "workspace --no-auto-back-and-forth \"1\"");
}

void test_pairwise_resize_commands() {
    TreeResizeSpec horizontal;
    horizontal.selector = "[con_id=A]";
    horizontal.target_dim = 400;
    assert(build_pairwise_resize_command(horizontal, 530) ==
           "[con_id=A] resize shrink right 130 px");
    assert(build_pairwise_resize_command(horizontal, 300) ==
           "[con_id=A] resize grow right 100 px");
    assert(build_pairwise_resize_command(horizontal, 400).empty());
    TreeResizeSpec vertical;
    vertical.selector = "[con_mark=tileroot_restore_2]";
    vertical.split_v = true;
    vertical.target_dim = 600;
    assert(build_pairwise_resize_command(vertical, 500) ==
           "[con_mark=tileroot_restore_2] resize grow down 100 px");
    assert(build_pairwise_resize_command(vertical, 700) ==
           "[con_mark=tileroot_restore_2] resize shrink down 100 px");
}

// Simulate i3's resize-set redistribution and directional pairwise resize to
// prove 3-child splits converge to exact targets (H2).
void test_three_child_pairwise_resize_converges() {
    LayoutNode layout = split(LayoutNode::Type::SplitH,
                              {leaf("a", 0, 0, 400, 600), leaf("b", 400, 0, 500, 600),
                               leaf("c", 900, 0, 600, 600)});
    const auto plans = build_tree_restore_plan({task(layout, {"A", "B", "C"}, "1")});
    assert(plans.size() == 1);
    const std::vector<std::string> order = {"[con_id=A]", "[con_id=B]", "[con_id=C]"};
    std::unordered_map<std::string, long long> widths;
    std::unordered_map<std::string, size_t> pos;
    for (size_t i = 0; i < order.size(); ++i) {
        widths[order[i]] = 640;
        pos[order[i]] = i;
    }
    auto update_pairwise = [&](const std::string& selector, long long signed_delta) {
        const size_t j = pos[selector];
        assert(j + 1 < order.size());
        widths[selector] += signed_delta;
        widths[order[j + 1]] -= signed_delta;
    };
    TreeRestoreHooks hooks;
    hooks.live_leaf_ids = [](std::unordered_set<std::string>& ids) {
        ids = {"A", "B", "C"};
        return true;
    };
    hooks.live_dimension = [&](const TreeResizeSpec& spec) -> std::optional<long long> {
        auto it = widths.find(spec.selector);
        if (it == widths.end()) return std::nullopt;
        return it->second;
    };
    hooks.run_command = [&](const std::string& cmd) {
        const std::string set_marker = " resize set width ";
        if (cmd.find(set_marker) != std::string::npos) {
            const size_t p = cmd.find(set_marker);
            const std::string selector = cmd.substr(0, p);
            const size_t val_start = p + set_marker.size();
            const long long target = std::stoll(cmd.substr(val_start));
            const long long cur = widths[selector];
            const long long amount = target - cur;
            const long long share = amount / static_cast<long long>(order.size() - 1);
            for (const auto& other : order) {
                if (other != selector) widths[other] -= share;
            }
            widths[selector] = target;
            return true;
        }
        const std::string grow = " resize grow right ";
        const std::string shrink = " resize shrink right ";
        if (cmd.find(grow) != std::string::npos) {
            const size_t p = cmd.find(grow);
            update_pairwise(cmd.substr(0, p), std::stoll(cmd.substr(p + grow.size())));
            return true;
        }
        if (cmd.find(shrink) != std::string::npos) {
            const size_t p = cmd.find(shrink);
            update_pairwise(cmd.substr(0, p), -std::stoll(cmd.substr(p + shrink.size())));
            return true;
        }
        return true;
    };
    assert(execute_tree_restore_plan(plans, hooks));
    assert(widths["[con_id=A]"] == 400);
    assert(widths["[con_id=B]"] == 500);
    assert(widths["[con_id=C]"] == 1020);
}

void test_execute_plan_preflight_skips_workspace() {
    LayoutNode l1 = split(LayoutNode::Type::SplitH,
                          {leaf("a", 0, 0, 100, 100), leaf("b", 100, 0, 100, 100)});
    LayoutNode l2 = leaf("c", 0, 0, 100, 100);
    const auto plans = build_tree_restore_plan({task(l1, {"A", "B"}, "1"), task(l2, {"C"}, "2")});
    assert(plans.size() == 2);
    std::vector<std::string> executed;
    TreeRestoreHooks hooks;
    hooks.live_leaf_ids = [](std::unordered_set<std::string>& ids) {
        ids = {"B", "C"};  // A vanished between matching and reconstruction
        return true;
    };
    hooks.live_dimension = [](const TreeResizeSpec&) -> std::optional<long long> { return 100; };
    hooks.run_command = [&](const std::string& cmd) {
        executed.push_back(cmd);
        return true;
    };
    assert(!execute_tree_restore_plan(plans, hooks));
    // No command at all for workspace 1 (prep/build/cleanup all skipped).
    for (const auto& cmd : executed) {
        assert(cmd.find("A]") == std::string::npos);
        assert(cmd.find("B]") == std::string::npos);
        assert(cmd.find("workspace --no-auto-back-and-forth \"1\"") == std::string::npos);
    }
    // Workspace 2 still restores normally.
    assert(contains(executed, "[con_id=C] floating disable"));
    assert(contains(executed, "workspace --no-auto-back-and-forth \"2\""));
}

void test_execute_plan_fail_fast_per_workspace_keeps_cleanup() {
    LayoutNode l1 = split(LayoutNode::Type::SplitH,
                          {leaf("a", 0, 0, 100, 100), leaf("b", 100, 0, 100, 100)});
    LayoutNode l2 = leaf("c", 0, 0, 100, 100);
    const auto plans = build_tree_restore_plan({task(l1, {"A", "B"}, "1"), task(l2, {"C"}, "2")});
    std::vector<std::string> executed;
    TreeRestoreHooks hooks;
    hooks.live_leaf_ids = [](std::unordered_set<std::string>& ids) {
        ids = {"A", "B", "C"};
        return true;
    };
    hooks.live_dimension = [](const TreeResizeSpec&) -> std::optional<long long> { return 100; };
    hooks.run_command = [&](const std::string& cmd) {
        executed.push_back(cmd);
        return cmd != "splith";  // reject the first split of workspace 1
    };
    assert(!execute_tree_restore_plan(plans, hooks));
    // After `splith` fails, no remaining build/resize command for ws1 runs.
    assert(contains(executed, "[con_id=A] focus"));
    assert(contains(executed, "splith"));
    assert(!contains(executed, "focus parent"));
    assert(!contains(executed, "mark --replace tileroot_restore_1"));
    assert(!contains_substr(executed, "move window to mark"));
    assert(!contains_substr(executed, "resize set"));
    // Cleanup unmark still runs for the workspace whose build started.
    assert(contains(executed, "unmark tileroot_restore_1"));
    // The other workspace still restores.
    assert(contains(executed, "workspace --no-auto-back-and-forth \"2\""));
    assert(contains(executed, "[con_id=C] floating disable"));
}

void test_execute_plan_disconnected_output_is_warning_only() {
    WorkspaceTreeCommands plan;
    plan.workspace = "1";
    plan.matched_leaf_ids = {"A"};
    plan.build_commands = {
        "workspace --no-auto-back-and-forth \"1\"",
        "move workspace to output \"DP-17\"",
        "[con_id=A] focus",
    };
    std::vector<std::string> executed;
    TreeRestoreHooks hooks;
    hooks.live_leaf_ids = [](std::unordered_set<std::string>& ids) {
        ids = {"A"};
        return true;
    };
    hooks.run_command = [&](const std::string& cmd) {
        executed.push_back(cmd);
        return cmd != "move workspace to output \"DP-17\"";
    };
    assert(execute_tree_restore_plan({plan}, hooks));
    assert(contains(executed, "[con_id=A] focus"));
}

void test_output_bind_targets_cover_floating_only_and_append_layout_path() {
    SessionFile session;
    session.wm = "i3";
    WorkspaceSession floating_only;
    floating_only.name = "2";
    floating_only.output = "DP-2";
    // layout == nullopt: floating-only workspace.
    WorkspaceSession tiled;
    tiled.name = "3";
    tiled.output = "DP-3";
    tiled.layout = leaf("app", 0, 0, 100, 100);
    WorkspaceSession no_restored;
    no_restored.name = "4";
    no_restored.output = "DP-4";
    WorkspaceSession no_output;
    no_output.name = "5";
    no_output.output = "";
    session.workspaces = {floating_only, tiled, no_restored, no_output};

    // Slot workspaces and restored flags: workspace 2 has only a floating
    // window (restored), workspace 3 uses i3 append_layout (tiled slot marked
    // restored by swallow), workspace 4 had a failed slot, workspace 5 has an
    // empty saved output so must not be bound.
    std::vector<std::string> slot_ws = {"2", "3", "4", "5"};
    std::vector<bool> slot_restored = {true, true, false, true};
    auto targets = collect_output_bind_targets(session, slot_ws, slot_restored);
    assert(targets.size() == 2);
    assert(targets[0].workspace == "2" && targets[0].output == "DP-2");
    assert(targets[1].workspace == "3" && targets[1].output == "DP-3");

    // If nothing restored, nothing to bind.
    auto none = collect_output_bind_targets(session, slot_ws, {false, false, false, false});
    assert(none.empty());
}

void test_hyprland_workspace_target_formatting() {
    assert(hyprland_workspace_target("1") == "1");
    assert(hyprland_workspace_target("42") == "42");
    assert(hyprland_workspace_target("-1") == "-1");
    assert(hyprland_workspace_target("web") == "name:web");
    assert(hyprland_workspace_target("2: web") == "name:2: web");
    assert(hyprland_workspace_target("special:scratch") == "special:scratch");
    assert(hyprland_workspace_target("special:") == "special:");
    assert(hyprland_workspace_target("") == "");
    assert(hyprland_workspace_target("-") == "name:-");

    // M7: only an exact "ok" reply counts as success.
    assert(hyprland_command_reply_ok("ok"));
    assert(hyprland_command_reply_ok("ok\n"));
    assert(hyprland_command_reply_ok("  ok \r\n"));
    assert(!hyprland_command_reply_ok(""));
    assert(!hyprland_command_reply_ok("unknown dispatcher"));
    assert(!hyprland_command_reply_ok("ok extra"));
}

}  // namespace

int main() {
    test_sway_single_window();
    test_sway_split_h_two_children();
    test_sway_split_h_three_children();
    test_sway_split_v_with_nested_split_second_child_adam_layout();
    test_sway_split_v_with_nested_split_first_child();
    test_sway_three_level_nested_resize_targets_wrappers();
    test_sway_partial_match_prunes_and_collapses();
    test_sway_resize_skips_nonpositive_dimensions();
    test_sway_output_binding_and_escaping();
    test_sway_multiple_workspaces_prep_before_build();
    test_place_window_and_workspace_commands_use_no_auto_back_and_forth();
    test_pairwise_resize_commands();
    test_three_child_pairwise_resize_converges();
    test_execute_plan_preflight_skips_workspace();
    test_execute_plan_fail_fast_per_workspace_keeps_cleanup();
    test_execute_plan_disconnected_output_is_warning_only();
    test_output_bind_targets_cover_floating_only_and_append_layout_path();
    test_hyprland_workspace_target_formatting();
    std::cout << "ok" << std::endl;
    return 0;
}
