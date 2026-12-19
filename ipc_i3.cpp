#include "ipc_i3.h"

#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <unordered_map>
#include <unordered_set>

#include "ipc_socket.h"
#include "x11_pid.h"

using json = nlohmann::json;

namespace {
constexpr uint32_t kRunCommand = 0;
constexpr uint32_t kGetWorkspaces = 1;
constexpr uint32_t kGetTree = 4;
constexpr char kMagic[] = "i3-ipc";
constexpr size_t kMagicLen = 6;
constexpr size_t kHeaderLen = kMagicLen + 4 + 4;

// Prefers sway's native Wayland "app_id"; falls back to
// window_properties.class for XWayland-backed windows. Empty string means
// "not a window leaf" (an internal split/workspace/output node).
std::string node_wm_class(const json& node) {
    if (node.contains("app_id") && node["app_id"].is_string()) {
        std::string app_id = node["app_id"].get<std::string>();
        if (!app_id.empty()) return app_id;
    }
    auto wp = node.find("window_properties");
    if (wp != node.end() && wp->contains("class") && (*wp)["class"].is_string()) {
        return (*wp)["class"].get<std::string>();
    }
    return "";
}

bool is_window_leaf(const json& node) {
    return !node_wm_class(node).empty();
}

// Mutates `node` in place, attaching a "_cmdline" JSON array wherever a
// /proc lookup succeeds — run once over the whole tree before translation
// so node_to_layout only ever reads a value that's already resolved.
//
// sway includes a "pid" field directly on window nodes; real i3 does not
// (confirmed via live testing — an i3 window leaf has "window" (the X11
// window id) but no "pid" at all). For that case, `x11` resolves the pid
// via the window's _NET_WM_PID property instead — the standard EWMH way
// to map an X11 window to its owning process. `x11` may be an inert
// resolver (no X11 available, e.g. under sway/Hyprland) — pid_for_window
// just returns nullopt in that case, same as any other unrecoverable window.
// A window leaf ending up with no "_cmdline" means it silently vanishes
// from the dump (node_to_layout below skips it) -- that's a real "why
// didn't this restore" surprise if it happens quietly, so it's logged
// here, at the one place that actually knows which of the three reasons
// applies, rather than left for the user to guess at from a shorter
// session.json than they expected.
void warn_unrecoverable_window(const json& node, bool had_native_pid, bool x11_available) {
    std::string wm_class = node_wm_class(node);
    std::cerr << "warning: couldn't recover cmdline for window (" << (wm_class.empty() ? "unknown class" : wm_class)
               << ") -- it will be skipped: ";
    if (had_native_pid) {
        std::cerr << "process already exited, or /proc access denied\n";
    } else if (!node.contains("window")) {
        std::cerr << "no pid field and no X11 window id either\n";
    } else if (!x11_available) {
        std::cerr << "no pid field and X11 is unavailable (no XWayland running?)\n";
    } else {
        std::cerr << "no pid field and the X11 lookup for this window failed (already closed?)\n";
    }
}

void attach_cmdlines(json& node, X11PidResolver& x11) {
    std::optional<long> pid;
    bool had_native_pid = node.contains("pid") && node["pid"].is_number();
    if (had_native_pid) {
        pid = node["pid"].get<long>();
    } else if (node.contains("window") && node["window"].is_number()) {
        pid = x11.pid_for_window(node["window"].get<unsigned long>());
    }

    bool recovered = false;
    if (pid) {
        auto argv = read_proc_cmdline(*pid);
        if (!argv.empty()) {
            node["_cmdline"] = argv;
            recovered = true;
        }
    }
    if (!recovered && is_window_leaf(node)) {
        warn_unrecoverable_window(node, had_native_pid, x11.available());
    }

    if (node.contains("nodes")) {
        for (auto& child : node["nodes"]) attach_cmdlines(child, x11);
    }
    if (node.contains("floating_nodes")) {
        for (auto& child : node["floating_nodes"]) attach_cmdlines(child, x11);
    }
}

// Translates one tree node (post attach_cmdlines) into a LayoutNode.
// Returns std::nullopt for a window leaf with no recoverable cmdline
// (documented skip, see read_proc_cmdline) or a split node whose every
// child was skipped for the same reason.
std::optional<LayoutNode> node_to_layout(const json& node) {
    if (is_window_leaf(node)) {
        if (!node.contains("_cmdline")) return std::nullopt;
        LayoutNode leaf;
        leaf.type = LayoutNode::Type::Window;
        WindowInfo w;
        w.wm_class = node_wm_class(node);
        w.cmdline = node["_cmdline"].get<std::vector<std::string>>();
        const json& rect = node.at("rect");
        w.x = rect.value("x", 0);
        w.y = rect.value("y", 0);
        w.w = rect.value("width", 0);
        w.h = rect.value("height", 0);
        leaf.window = w;
        return leaf;
    }

    LayoutNode split;
    std::string layout = node.value("layout", "splith");
    split.type = layout == "splitv" ? LayoutNode::Type::SplitV : LayoutNode::Type::SplitH;
    if (node.contains("nodes")) {
        for (const auto& child : node["nodes"]) {
            if (auto translated = node_to_layout(child)) {
                split.children.push_back(std::move(*translated));
            }
        }
    }
    if (split.children.empty()) return std::nullopt;
    if (split.children.size() == 1) return split.children[0];  // collapse a now-single-child split
    return split;
}

// Escapes regex metacharacters in a wm_class before embedding it in an i3
// "swallows" criteria regex. Real class names routinely contain '.'
// (e.g. "org.gnome.Nautilus", "com.mitchellh.ghostty") — '.' is itself a
// regex metachar meaning "any character," so leaving it unescaped risks a
// swallow criterion matching windows it was never meant to match.
std::string regex_escape(const std::string& s) {
    static const std::string special = R"(.^$*+?()[]{}|\)";
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (special.find(c) != std::string::npos) out += '\\';
        out += c;
    }
    return out;
}

// Converts a saved LayoutNode into i3's append_layout JSON format: split
// containers become plain "con" nodes with a "layout" direction, and each
// window leaf becomes a placeholder "con" with a "swallows" criteria array
// — i3 matches newly-launched windows against these criteria and inserts
// them into the exact tree position, which is what makes restore an actual
// tree reconstruction instead of position/resize geometry replay.
json layout_to_append_json(const LayoutNode& node) {
    if (node.type == LayoutNode::Type::Window) {
        json swallow;
        swallow["class"] = "^" + regex_escape(node.window->wm_class) + "$";
        return json{{"type", "con"}, {"swallows", json::array({swallow})}};
    }
    json children = json::array();
    for (const auto& child : node.children) children.push_back(layout_to_append_json(child));
    return json{
        {"type", "con"},
        {"layout", node.type == LayoutNode::Type::SplitV ? "splitv" : "splith"},
        {"nodes", children},
    };
}

// Recursively collects every type=="workspace" node under `node` into
// `out`. Real i3 nests workspaces inside a "content" con wrapper alongside
// dockarea containers (for bars) rather than putting them directly under
// the output — `output["nodes"]` is topdock/content/bottomdock, not
// workspaces themselves. Recursing (instead of assuming a fixed nesting
// depth) is what makes this correct regardless of bar config or future i3
// tree changes. Does not descend into a found workspace's own children —
// workspaces don't nest inside each other.
void collect_workspaces_mut(json& node, std::vector<json*>& out) {
    if (node.value("type", "") == "workspace") {
        out.push_back(&node);
        return;
    }
    if (node.contains("nodes")) {
        for (auto& child : node["nodes"]) collect_workspaces_mut(child, out);
    }
}

// Builds one WorkspaceSession from a GET_TREE workspace node (post
// attach_cmdlines). Shared by both dump() paths (explicit --workspace name
// search and focused-output enumeration) so the tree-to-session translation
// logic exists exactly once.
WorkspaceSession build_workspace_session(const json& ws_node, const std::string& output_name) {
    WorkspaceSession ws;
    ws.name = ws_node.value("name", "");
    ws.output = output_name;

    std::vector<json> tiled_children;
    if (ws_node.contains("nodes")) {
        for (const auto& c : ws_node["nodes"]) tiled_children.push_back(c);
    }
    if (tiled_children.empty()) {
        // Section 1A: empty workspace → std::nullopt, not an empty split node.
        ws.layout = std::nullopt;
    } else if (tiled_children.size() == 1) {
        ws.layout = node_to_layout(tiled_children[0]);  // already optional; nullopt if unrecoverable
    } else {
        LayoutNode root;
        std::string layout = ws_node.value("layout", "splith");
        root.type = layout == "splitv" ? LayoutNode::Type::SplitV : LayoutNode::Type::SplitH;
        for (const auto& c : tiled_children) {
            if (auto translated = node_to_layout(c)) {
                root.children.push_back(std::move(*translated));
            }
        }
        if (root.children.empty()) {
            ws.layout = std::nullopt;
        } else if (root.children.size() == 1) {
            ws.layout = std::move(root.children[0]);
        } else {
            ws.layout = std::move(root);
        }
    }

    if (ws_node.contains("floating_nodes")) {
        for (const auto& fn : ws_node["floating_nodes"]) {
            if (auto leaf = node_to_layout(fn); leaf && leaf->window) {
                ws.floating.push_back(*leaf->window);
            }
        }
    }
    // Scratchpad capture (the "__i3_scratch" workspace's floating_nodes)
    // needs live-sway validation of its exact tree shape before it can
    // be trusted — left empty for now rather than shipping unverified
    // logic. See README "Status".

    // A window without a recoverable /proc cmdline (attach_cmdlines
    // found nothing — permission denied, process already exited) is
    // simply skipped from the dump: documented limitation, matches
    // i3-resurrect's own approach to unrecoverable cmdlines.

    return ws;
}

}  // namespace

std::string escape_i3_string(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\\' || c == '"') out += '\\';
        out += c;
    }
    return out;
}

std::string quote_wm_string(const std::string& s, const std::string& wm_name) {
    if (wm_name == "sway") {
        // Sway's IPC parser (split_args/strip_quotes) does not unescape
        // backslashes; it only strips unescaped quote delimiters. Use double
        // quotes untouched normally (backslashes survive verbatim, not
        // doubled), and switch to single quotes when the value contains a
        // double quote so it does not terminate the argument.
        const bool ends_with_backslash = !s.empty() && s.back() == '\\';
        if (s.find('"') == std::string::npos && !ends_with_backslash) return "\"" + s + "\"";
        if (s.find('\'') == std::string::npos) return "'" + s + "'";
        if (s.find('"') == std::string::npos) return "\"" + s + "\"";
    }
    return "\"" + escape_i3_string(s) + "\"";
}

std::string workspace_switch_command(const std::string& workspace, const std::string& wm_name) {
    return "workspace --no-auto-back-and-forth " + quote_wm_string(workspace, wm_name);
}

std::string build_place_window_command(const std::string& window_id, const WindowInfo& slot,
                                       const std::string& target_workspace, bool is_floating,
                                       const std::string& wm_name) {
    std::string cmd = "[con_id=" + window_id +
                      "] move --no-auto-back-and-forth container to workspace " +
                      quote_wm_string(target_workspace, wm_name);
    if (is_floating) {
        cmd += ", floating enable, move position " + std::to_string(slot.x) + " " + std::to_string(slot.y);
    } else {
        cmd += ", floating disable";
    }
    if (slot.w > 0 && slot.h > 0) {
        cmd += ", resize set " + std::to_string(slot.w) + " " + std::to_string(slot.h);
    }
    return cmd;
}

namespace {

// Pruned effective tree used only by build_tree_restore_commands: unmatched
// leaves vanish, splits with one survivor collapse to that child.
struct EffNode {
    enum class Kind { Leaf, Split };
    Kind kind = Kind::Leaf;
    bool split_v = false;
    std::string con_id;
    const WindowInfo* window = nullptr;
    std::vector<EffNode> children;
};

std::optional<EffNode> prune_layout(const LayoutNode& node, const std::vector<std::string>& matched_ids,
                                    size_t& pos) {
    if (node.type == LayoutNode::Type::Window) {
        const size_t idx = pos++;
        const std::string id = idx < matched_ids.size() ? matched_ids[idx] : std::string();
        if (id.empty() || !node.window) return std::nullopt;
        EffNode leaf;
        leaf.kind = EffNode::Kind::Leaf;
        leaf.con_id = id;
        leaf.window = &*node.window;
        return leaf;
    }
    EffNode split;
    split.kind = EffNode::Kind::Split;
    split.split_v = node.type == LayoutNode::Type::SplitV;
    for (const auto& child : node.children) {
        if (auto pruned = prune_layout(child, matched_ids, pos)) {
            split.children.push_back(std::move(*pruned));
        }
    }
    if (split.children.empty()) return std::nullopt;
    if (split.children.size() == 1) return std::move(split.children[0]);
    return split;
}

std::string first_leaf_id(const EffNode& node) {
    if (node.kind == EffNode::Kind::Leaf) return node.con_id;
    return first_leaf_id(node.children.front());
}

template <typename Fn>
void for_each_leaf(const EffNode& node, Fn&& fn) {
    if (node.kind == EffNode::Kind::Leaf) {
        fn(node);
        return;
    }
    for (const auto& child : node.children) for_each_leaf(child, fn);
}

struct BBox {
    long long left = 0, top = 0, right = 0, bottom = 0;
    bool valid = false;
};

BBox node_bbox(const EffNode& node) {
    if (node.kind == EffNode::Kind::Leaf) {
        BBox box;
        if (node.window) {
            const long long x = node.window->x;
            const long long y = node.window->y;
            box.left = x;
            box.top = y;
            box.right = x + static_cast<long long>(node.window->w);
            box.bottom = y + static_cast<long long>(node.window->h);
            box.valid = true;
        }
        return box;
    }
    BBox box;
    for (const auto& child : node.children) {
        const BBox cb = node_bbox(child);
        if (!cb.valid) continue;
        if (!box.valid) {
            box = cb;
            continue;
        }
        box.left = std::min(box.left, cb.left);
        box.top = std::min(box.top, cb.top);
        box.right = std::max(box.right, cb.right);
        box.bottom = std::max(box.bottom, cb.bottom);
    }
    return box;
}

class TreeCommandBuilder {
public:
    explicit TreeCommandBuilder(std::string wm_name) : wm_name_(std::move(wm_name)) {}

    std::vector<std::string> marks;
    std::unordered_map<const EffNode*, std::string> split_marks;

    std::string new_mark() {
        ++mark_seq_;
        std::string mark = "tileroot_restore_" + std::to_string(mark_seq_);
        marks.push_back(mark);
        return mark;
    }

    void focus(WorkspaceTreeCommands& plan, const std::string& con_id) {
        plan.build_commands.push_back("[con_id=" + con_id + "] focus");
    }

    void move_to_mark(WorkspaceTreeCommands& plan, const std::string& con_id, const std::string& mark) {
        plan.build_commands.push_back("[con_id=" + con_id + "] move window to mark " + mark);
    }

    std::string wrap_leaf(WorkspaceTreeCommands& plan, const std::string& con_id, bool split_v) {
        focus(plan, con_id);
        plan.build_commands.push_back(split_v ? "splitv" : "splith");
        plan.build_commands.push_back("focus parent");
        std::string mark = new_mark();
        plan.build_commands.push_back("mark --replace " + mark);
        return mark;
    }

    // Invariant: `parent_mark`'s container currently has `initial_id` as its
    // first child, where initial_id is the first matched leaf of node's first
    // child. Extra leaves from the same workspace may still sit outside the
    // container; each is pulled in at its turn.
    void build_children(WorkspaceTreeCommands& plan, const EffNode& node, const std::string& parent_mark,
                        const std::string& initial_id) {
        const auto& children = node.children;
        const EffNode& first_child = children[0];
        size_t start = 1;
        std::string prev_leaf = initial_id;

        if (first_child.kind == EffNode::Kind::Split) {
            // Wrapping a leaf only creates a new container when its parent
            // already has a sibling; pull next child's first leaf in first.
            const std::string lookahead = first_leaf_id(children[1]);
            focus(plan, initial_id);
            move_to_mark(plan, lookahead, parent_mark);
            const std::string first_mark = wrap_leaf(plan, initial_id, first_child.split_v);
            split_marks[&first_child] = first_mark;
            build_children(plan, first_child, first_mark, initial_id);

            const EffNode& second_child = children[1];
            if (second_child.kind == EffNode::Kind::Leaf) {
                prev_leaf = lookahead;
            } else {
                const std::string second_mark = wrap_leaf(plan, lookahead, second_child.split_v);
                split_marks[&second_child] = second_mark;
                build_children(plan, second_child, second_mark, lookahead);
                prev_leaf = lookahead;
            }
            start = 2;
        }

        for (size_t i = start; i < children.size(); ++i) {
            const EffNode& child = children[i];
            const std::string leaf_id = first_leaf_id(child);
            focus(plan, prev_leaf);
            move_to_mark(plan, leaf_id, parent_mark);
            if (child.kind == EffNode::Kind::Split) {
                const std::string child_mark = wrap_leaf(plan, leaf_id, child.split_v);
                split_marks[&child] = child_mark;
                build_children(plan, child, child_mark, leaf_id);
            }
            prev_leaf = leaf_id;
        }
    }

    std::string selector_for(const EffNode& child) const {
        if (child.kind == EffNode::Kind::Leaf) return "[con_id=" + child.con_id + "]";
        auto it = split_marks.find(&child);
        if (it != split_marks.end()) return "[con_mark=" + it->second + "]";
        // Every split child created by build_children is wrapped with a
        // temporary mark; this fallback should be unreachable.
        return "[con_id=" + first_leaf_id(child) + "]";
    }

    void append_resizes(WorkspaceTreeCommands& plan, const EffNode& node) {
        if (node.kind == EffNode::Kind::Leaf) return;
        for (size_t i = 0; i + 1 < node.children.size(); ++i) {
            const EffNode& child = node.children[i];
            const BBox box = node_bbox(child);
            if (!box.valid) continue;
            const long long dim = node.split_v ? (box.bottom - box.top) : (box.right - box.left);
            if (dim <= 0) continue;
            const std::string axis = node.split_v ? "height" : "width";
            const std::string selector = selector_for(child);
            plan.build_commands.push_back(selector + " resize set " + axis + " " + std::to_string(dim) + " px");
            TreeResizeSpec spec;
            spec.selector = selector;
            spec.by_mark = child.kind == EffNode::Kind::Split;
            spec.node_key = spec.by_mark ? split_marks[&child] : child.con_id;
            spec.split_v = node.split_v;
            spec.target_dim = dim;
            plan.resize_specs.push_back(std::move(spec));
        }
        for (const auto& child : node.children) append_resizes(plan, child);
    }

private:
    std::string wm_name_;
    int mark_seq_ = 0;
};

bool is_output_bind_command(const std::string& cmd) {
    return cmd.rfind("move workspace to output ", 0) == 0;
}

void collect_live_ids(const json& node, std::unordered_set<std::string>& ids) {
    if (node.contains("id") && node["id"].is_number()) {
        ids.insert(std::to_string(node["id"].get<long long>()));
    }
    if (node.contains("nodes")) {
        for (const auto& child : node["nodes"]) collect_live_ids(child, ids);
    }
    if (node.contains("floating_nodes")) {
        for (const auto& child : node["floating_nodes"]) collect_live_ids(child, ids);
    }
}

bool node_matches_resize_spec(const json& node, const TreeResizeSpec& spec) {
    if (spec.by_mark) {
        if (!node.contains("marks") || !node["marks"].is_array()) return false;
        for (const auto& mark : node["marks"]) {
            if (mark.is_string() && mark.get<std::string>() == spec.node_key) return true;
        }
        return false;
    }
    if (!node.contains("id") || !node["id"].is_number()) return false;
    return std::to_string(node["id"].get<long long>()) == spec.node_key;
}

bool find_live_dimension(const json& node, const TreeResizeSpec& spec, long long& out) {
    if (node_matches_resize_spec(node, spec)) {
        if (!node.contains("rect") || !node["rect"].is_object()) return false;
        const json& rect = node["rect"];
        out = spec.split_v ? rect.value("height", 0LL) : rect.value("width", 0LL);
        return true;
    }
    if (node.contains("nodes")) {
        for (const auto& child : node["nodes"]) {
            if (find_live_dimension(child, spec, out)) return true;
        }
    }
    if (node.contains("floating_nodes")) {
        for (const auto& child : node["floating_nodes"]) {
            if (find_live_dimension(child, spec, out)) return true;
        }
    }
    return false;
}

}  // namespace

std::vector<WorkspaceTreeCommands> build_tree_restore_plan(
    const std::vector<WorkspaceTreeRestore>& workspaces, const std::string& wm_name) {
    std::vector<std::optional<EffNode>> pruned;
    pruned.reserve(workspaces.size());
    for (const auto& task : workspaces) {
        if (!task.layout) {
            pruned.push_back(std::nullopt);
            continue;
        }
        size_t pos = 0;
        pruned.push_back(prune_layout(*task.layout, task.matched_ids, pos));
    }

    TreeCommandBuilder builder(wm_name);
    std::vector<WorkspaceTreeCommands> plans;

    for (size_t i = 0; i < workspaces.size(); ++i) {
        if (!pruned[i]) continue;
        const auto& task = workspaces[i];
        const auto& root = *pruned[i];
        WorkspaceTreeCommands plan;
        plan.workspace = task.workspace;

        for_each_leaf(root, [&](const EffNode& leaf) { plan.matched_leaf_ids.push_back(leaf.con_id); });

        // Prep: move every matched tiled leaf to its own target workspace
        // before building any workspace, so launched windows sitting on
        // another target workspace can't leak into the wrong tree.
        const std::string ws_quoted = quote_wm_string(task.workspace, wm_name);
        for_each_leaf(root, [&](const EffNode& leaf) {
            plan.prep_commands.push_back("[con_id=" + leaf.con_id + "] floating disable");
            plan.prep_commands.push_back("[con_id=" + leaf.con_id +
                                         "] move --no-auto-back-and-forth container to workspace " + ws_quoted);
        });

        plan.build_commands.push_back(workspace_switch_command(task.workspace, wm_name));

        const size_t marks_before = builder.marks.size();
        if (root.kind == EffNode::Kind::Split) {
            // Wrap the first leaf in the root container inside the workspace
            // rather than relying on the workspace's own layout (which can be
            // a flat splith full of already-launched siblings).
            const std::string first_leaf = first_leaf_id(root);
            builder.focus(plan, first_leaf);
            plan.build_commands.push_back(root.split_v ? "splitv" : "splith");
            plan.build_commands.push_back("focus parent");
            const std::string root_mark = builder.new_mark();
            builder.split_marks[&root] = root_mark;
            plan.build_commands.push_back("mark --replace " + root_mark);
            builder.build_children(plan, root, root_mark, first_leaf);
            builder.append_resizes(plan, root);
        }
        // Marks stay alive through all resize commands and are only unmarked
        // in cleanup (executed after the build/resize phase).
        for (size_t mi = marks_before; mi < builder.marks.size(); ++mi) {
            plan.cleanup_commands.push_back("unmark " + builder.marks[mi]);
        }
        plans.push_back(std::move(plan));
    }
    return plans;
}

std::vector<std::string> build_tree_restore_commands(const std::vector<WorkspaceTreeRestore>& workspaces,
                                                     const std::string& wm_name) {
    const std::vector<WorkspaceTreeCommands> plans = build_tree_restore_plan(workspaces, wm_name);
    std::vector<std::string> commands;
    // Global prep first so every matched leaf is on its own target workspace
    // before any workspace tree is built.
    for (const auto& plan : plans) {
        commands.insert(commands.end(), plan.prep_commands.begin(), plan.prep_commands.end());
    }
    for (const auto& plan : plans) {
        commands.insert(commands.end(), plan.build_commands.begin(), plan.build_commands.end());
        commands.insert(commands.end(), plan.cleanup_commands.begin(), plan.cleanup_commands.end());
    }
    return commands;
}

std::string build_pairwise_resize_command(const TreeResizeSpec& spec, long long current_dim) {
    const long long delta = spec.target_dim - current_dim;
    if (delta == 0) return "";
    const char* direction = spec.split_v ? "down" : "right";
    const long long amount = delta > 0 ? delta : -delta;
    return spec.selector + " resize " + (delta > 0 ? "grow " : "shrink ") + direction + " " +
           std::to_string(amount) + " px";
}

bool execute_tree_restore_plan(const std::vector<WorkspaceTreeCommands>& plans, const TreeRestoreHooks& hooks) {
    if (plans.empty()) return true;
    if (!hooks.run_command) return false;
    bool ok = true;

    // Preflight every matched leaf against a fresh tree before touching any
    // workspace: if a matched window vanished, abort that workspace's plan
    // entirely instead of letting bare split/focus/mark commands drift onto
    // an unrelated focused container.
    std::unordered_set<std::string> live_ids;
    const bool have_live_ids = static_cast<bool>(hooks.live_leaf_ids);
    if (have_live_ids) {
        if (!hooks.live_leaf_ids(live_ids)) {
            std::cerr << "warning: could not query live tree before tree reconstruction\n";
            return false;
        }
    }
    std::vector<bool> preflight_ok(plans.size(), true);
    for (size_t i = 0; i < plans.size(); ++i) {
        if (!have_live_ids) continue;
        for (const auto& id : plans[i].matched_leaf_ids) {
            if (!live_ids.count(id)) {
                preflight_ok[i] = false;
                ok = false;
                std::cerr << "warning: matched window " << id << " is no longer in the WM tree; skipping layout "
                          << "reconstruction for workspace `" << plans[i].workspace << "`\n";
                break;
            }
        }
    }

    // Global prep phase, fail-fast per workspace.
    std::vector<bool> prep_ok = preflight_ok;
    for (size_t i = 0; i < plans.size(); ++i) {
        if (!prep_ok[i]) continue;
        for (const auto& cmd : plans[i].prep_commands) {
            if (!hooks.run_command(cmd)) {
                if (is_output_bind_command(cmd)) continue;
                prep_ok[i] = false;
                ok = false;
                break;
            }
        }
    }

    // Build/resize/cleanup phase, fail-fast per workspace.
    for (size_t i = 0; i < plans.size(); ++i) {
        if (!prep_ok[i]) continue;
        bool workspace_ok = true;
        bool build_started = false;
        for (const auto& cmd : plans[i].build_commands) {
            build_started = true;
            if (!hooks.run_command(cmd)) {
                if (is_output_bind_command(cmd)) continue;  // disconnected output: warning only
                workspace_ok = false;
                ok = false;
                break;
            }
        }
        if (workspace_ok) {
            for (const auto& spec : plans[i].resize_specs) {
                std::optional<long long> current;
                if (hooks.live_dimension) current = hooks.live_dimension(spec);
                if (!current.has_value()) {
                    std::cerr << "warning: could not determine live size for resize target " << spec.selector << "\n";
                    workspace_ok = false;
                    ok = false;
                    break;
                }
                const std::string cmd = build_pairwise_resize_command(spec, *current);
                if (cmd.empty()) continue;
                if (!hooks.run_command(cmd)) {
                    workspace_ok = false;
                    ok = false;
                    break;
                }
            }
        }
        if (build_started) {
            // Always run cleanup unmarks for marks that may have been created
            // in this workspace, even after a build/resize failure.
            for (const auto& cmd : plans[i].cleanup_commands) {
                if (!hooks.run_command(cmd)) ok = false;
            }
        }
    }
    return ok;
}

std::string I3ProtocolBackend::socket_path(const char* env_var) {
    const char* v = std::getenv(env_var);
    return v ? std::string(v) : std::string();
}

I3ProtocolBackend::I3ProtocolBackend(const char* socket_env_var, std::string wm_name,
                                      std::chrono::milliseconds ipc_timeout)
    : socket_path_(socket_path(socket_env_var)), wm_name_(std::move(wm_name)), timeout_(ipc_timeout) {
    if (socket_path_.empty()) {
        throw IpcConnectionError(std::string(socket_env_var) + " is not set — is " + wm_name_ + " running?");
    }
}

json I3ProtocolBackend::request(uint32_t type, const std::string& payload) {
    UnixSocket sock(socket_path_, timeout_);

    std::string msg;
    msg.reserve(kHeaderLen + payload.size());
    msg.append(kMagic, kMagicLen);
    uint32_t len = static_cast<uint32_t>(payload.size());
    msg.append(reinterpret_cast<const char*>(&len), 4);
    msg.append(reinterpret_cast<const char*>(&type), 4);
    msg.append(payload);
    sock.write_all(msg);

    std::string header = sock.read_exact(kHeaderLen);
    if (std::memcmp(header.data(), kMagic, kMagicLen) != 0) {
        throw IpcMalformedResponseError("reply header magic mismatch — not an i3-ipc socket?");
    }
    uint32_t reply_len;
    std::memcpy(&reply_len, header.data() + kMagicLen, 4);
    std::string payload_bytes = sock.read_exact(reply_len);

    try {
        return json::parse(payload_bytes);
    } catch (const json::parse_error& e) {
        throw IpcMalformedResponseError(std::string("reply was not valid JSON: ") + e.what());
    }
}

bool I3ProtocolBackend::run_command(const std::string& cmd) {
    json reply = request(kRunCommand, cmd);
    if (!reply.is_array() || reply.empty()) {
        std::cerr << "warning: WM returned no command result for `" << cmd << "`\n";
        return false;
    }
    bool ok = true;
    for (const auto& entry : reply) {
        if (!entry.is_object() || !entry.value("success", false)) {
            ok = false;
            std::string detail;
            if (entry.is_object()) {
                if (entry.contains("error") && entry["error"].is_string()) detail = entry["error"].get<std::string>();
                if (detail.empty() && entry.contains("input") && entry["input"].is_string())
                    detail = entry["input"].get<std::string>();
                if (detail.empty() && entry.value("parse_error", false)) detail = "parse error";
            }
            std::cerr << "warning: WM rejected command `" << cmd << "`";
            if (!detail.empty()) std::cerr << " (" << detail << ")";
            std::cerr << "\n";
        }
    }
    return ok;
}

std::string I3ProtocolBackend::focused_workspace_name() {
    try {
        json workspaces = request(kGetWorkspaces, "");
        if (workspaces.is_array()) {
            for (const auto& ws : workspaces) {
                if (ws.is_object() && ws.value("focused", false)) {
                    return ws.value("name", "");
                }
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "warning: could not query focused workspace before tree restore: " << e.what() << "\n";
    }
    return "";
}

bool I3ProtocolBackend::reconstruct_tree_layouts(const std::vector<WorkspaceTreeRestore>& workspaces) {
    const std::vector<WorkspaceTreeCommands> plans = build_tree_restore_plan(workspaces, wm_name_);
    if (plans.empty()) return true;

    TreeRestoreHooks hooks;
    hooks.run_command = [this](const std::string& cmd) { return this->run_command(cmd); };
    hooks.live_leaf_ids = [this](std::unordered_set<std::string>& ids) {
        try {
            json tree = request(kGetTree, "");
            collect_live_ids(tree, ids);
            return true;
        } catch (const std::exception& e) {
            std::cerr << "warning: could not query live tree before tree reconstruction: " << e.what() << "\n";
            return false;
        }
    };
    hooks.live_dimension = [this](const TreeResizeSpec& spec) -> std::optional<long long> {
        try {
            json tree = request(kGetTree, "");
            long long dim = 0;
            if (find_live_dimension(tree, spec, dim)) return dim;
            return std::nullopt;
        } catch (const std::exception& e) {
            std::cerr << "warning: could not query live tree while resizing: " << e.what() << "\n";
            return std::nullopt;
        }
    };
    return execute_tree_restore_plan(plans, hooks);
}

std::string I3ProtocolBackend::focused_workspace() { return focused_workspace_name(); }

bool I3ProtocolBackend::focus_workspace(const std::string& workspace) {
    if (workspace.empty()) return true;
    return run_command(workspace_switch_command(workspace, wm_name_));
}

bool I3ProtocolBackend::bind_workspace_output(const std::string& workspace, const std::string& output) {
    bool ok = true;
    for (const auto& cmd : build_workspace_bind_commands(workspace, output, wm_name_)) {
        if (!run_command(cmd)) ok = false;  // warning-only for a disconnected output
    }
    return ok;
}

std::vector<WorkspaceSession> I3ProtocolBackend::dump(const std::string& workspace_filter) {
    json tree = request(kGetTree, "");
    std::vector<WorkspaceSession> result;
    if (!tree.contains("nodes")) return result;

    // Select only real outputs (never "__i3", which holds sway/i3's internal
    // scratchpad container) and matching workspaces BEFORE walking /proc and
    // X11 so non-target workspaces and scratchpad items aren't probed or warned on.
    struct TargetWs {
        std::string output_name;
        json* node;
    };
    std::vector<TargetWs> targets;
    for (auto& output : tree["nodes"]) {
        if (output.value("type", "") != "output" || output.value("name", "") == "__i3") continue;
        std::string out_name = output.value("name", "");
        std::vector<json*> workspaces_in_output;
        collect_workspaces_mut(output, workspaces_in_output);
        for (json* ws_node : workspaces_in_output) {
            if (!workspace_filter.empty() && ws_node->value("name", "") != workspace_filter) continue;
            targets.push_back({out_name, ws_node});
        }
    }

    X11PidResolver x11;  // lazy: only opens $DISPLAY if a window has no native pid field
    for (auto& t : targets) {
        attach_cmdlines(*t.node, x11);
        result.push_back(build_workspace_session(*t.node, t.output_name));
    }

    if (workspace_filter.empty()) {
        std::sort(result.begin(), result.end(), workspace_name_less);
    }
    return result;
}

std::vector<std::string> I3ProtocolBackend::list_windows(const std::string& wm_class) {
    json tree = request(kGetTree, "");
    std::vector<std::string> ids;

    std::function<void(const json&)> walk = [&](const json& node) {
        if (is_window_leaf(node) && node_wm_class(node) == wm_class && node.contains("id")) {
            ids.push_back(std::to_string(node["id"].get<long long>()));
        }
        if (node.contains("nodes")) {
            for (const auto& c : node["nodes"]) walk(c);
        }
        if (node.contains("floating_nodes")) {
            for (const auto& c : node["floating_nodes"]) walk(c);
        }
    };
    walk(tree);
    return ids;
}

bool I3ProtocolBackend::place_window(const std::string& window_id, const WindowInfo& slot,
                                      const std::string& target_workspace, bool is_floating) {
    // window_id is a con id we parsed ourselves from our own IPC response
    // (an integer, re-serialized as a string) — safe to interpolate into
    // the criteria selector; this is not untrusted external text (Section
    // 3B: structured criteria, not string-built from arbitrary data).
    // Workspace move MUST happen first — a relaunched window otherwise
    // lands on whatever workspace is currently focused, not the saved one.
    // A relaunched window defaults to tiled regardless of how it was saved
    // (confirmed via live testing), so floating state must be forced
    // explicitly rather than assumed — "move position" is floating-only
    // and is skipped when placing a tiled fallback window.
    const std::string cmd =
        build_place_window_command(window_id, slot, target_workspace, is_floating, wm_name_);
    return run_command(cmd);
}

bool I3ProtocolBackend::prepare_tree_layout(const LayoutNode& layout, const std::string& target_workspace) {
    // Sway intentionally does not implement i3's append_layout command; skip
    // directly to the workspace + geometry placement fallback instead of
    // switching focus and sending a guaranteed-failing IPC command.
    if (wm_name_ == "sway") return false;

    // Focus the target workspace first — append_layout inserts into
    // whatever's currently focused, and the workspace-empty check in
    // main.cpp's restore() already guarantees this one has nothing in it.
    if (!run_command(workspace_switch_command(target_workspace, wm_name_))) return false;

    json append_json = layout_to_append_json(layout);
    std::string tmp_path = "/tmp/tileroot-layout-XXXXXX";
    std::vector<char> tmp_template(tmp_path.begin(), tmp_path.end());
    tmp_template.push_back('\0');
    int fd = mkstemp(tmp_template.data());
    if (fd < 0) return false;

    std::string dumped = append_json.dump();
    size_t written = 0;
    bool write_ok = true;
    while (written < dumped.size()) {
        ssize_t n = ::write(fd, dumped.data() + written, dumped.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            write_ok = false;
            break;
        }
        written += static_cast<size_t>(n);
    }
    ::close(fd);
    std::string actual_path(tmp_template.data());
    if (!write_ok) {
        std::remove(actual_path.c_str());
        return false;
    }

    try {
        const bool ok = run_command("append_layout " + actual_path);
        std::remove(actual_path.c_str());
        return ok;
    } catch (const std::exception&) {
        std::remove(actual_path.c_str());
        return false;
    }
}
