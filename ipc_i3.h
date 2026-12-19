#pragma once

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "backend.h"

// Escapes a string for use inside a double-quoted i3 command argument.
std::string escape_i3_string(const std::string& s);

// Quotes a command argument using the running WM's parser semantics:
// i3 unescapes `\"` and `\\` inside double quotes, while Sway's runtime IPC
// parser leaves backslashes literal (so quoting with a delimiter absent from
// the value avoids accumulating backslashes).
std::string quote_wm_string(const std::string& s, const std::string& wm_name);

// `workspace --no-auto-back-and-forth "<name>"` — the flag is required so a
// session with `workspace_auto_back_and_forth yes` does not redirect restore
// commands onto the previously focused workspace.
std::string workspace_switch_command(const std::string& workspace, const std::string& wm_name);

// Builds the full placement command for a matched window (workspace move with
// --no-auto-back-and-forth, floating state, geometry).
std::string build_place_window_command(const std::string& window_id, const WindowInfo& slot,
                                       const std::string& target_workspace, bool is_floating,
                                       const std::string& wm_name);

// One exact-resize correction target for a split child. `selector` is either
// "[con_id=<leaf>]" (leaf child) or "[con_mark=<wrapper>]" (split child).
struct TreeResizeSpec {
    std::string selector;
    bool by_mark = false;
    std::string node_key;  // con id or mark value, for live tree lookup
    bool split_v = false;
    long long target_dim = 0;
};

// Per-workspace reconstruction commands, kept grouped so a failure in one
// workspace cannot make bare focus-dependent commands act on an unrelated
// user window in another workspace.
struct WorkspaceTreeCommands {
    std::string workspace;
    std::vector<std::string> matched_leaf_ids;
    std::vector<std::string> prep_commands;     // floating disable + move to workspace
    std::vector<std::string> build_commands;    // workspace switch, splits/marks, resize set
    std::vector<std::string> cleanup_commands;  // unmark temporary marks
    std::vector<TreeResizeSpec> resize_specs;   // exact pairwise correction after build
};

// Pure command-plan generator for post-match tiled tree reconstruction on
// sway/i3 (sway has no append_layout). Unmatched leaves are pruned and
// single-child splits collapse. Split wrapper containers retain temporary
// marks until all resize commands finish.
std::vector<WorkspaceTreeCommands> build_tree_restore_plan(
    const std::vector<WorkspaceTreeRestore>& workspaces, const std::string& wm_name = "i3");

// Flattened form of build_tree_restore_plan (global prep first, then each
// workspace's build + cleanup commands). Kept for callers/tests that want the
// literal command sequence.
std::vector<std::string> build_tree_restore_commands(
    const std::vector<WorkspaceTreeRestore>& workspaces, const std::string& wm_name = "i3");

// Given a live child dimension, returns the directional pairwise resize
// command that moves the boundary between this child and its next sibling by
// the required delta (empty when already exact). Unlike absolute `resize set`
// on 3+ siblings, grow/shrink right/down only affects the two adjacent
// children, so left-to-right correction does not drift earlier siblings.
std::string build_pairwise_resize_command(const TreeResizeSpec& spec, long long current_dim);

// Execution hooks for execute_tree_restore_plan, allowing the fail-fast,
// preflight and cleanup behavior to be unit-tested without a live WM.
struct TreeRestoreHooks {
    // Runs one command; returns false if the WM rejected it.
    std::function<bool(const std::string&)> run_command;
    // Collects live container ids for preflight. Returns false on query error.
    std::function<bool(std::unordered_set<std::string>&)> live_leaf_ids;
    // Current live width/height of a resize target; nullopt if not found.
    std::function<std::optional<long long>(const TreeResizeSpec&)> live_dimension;
};

// Executes a reconstruction plan: preflights matched leaf ids, runs prep
// globally, then per-workspace build fail-fast (skipping remaining build and
// resize commands after the first non-output-bind failure) and always runs the
// workspace's cleanup unmarks once its build phase has started. Returns false
// if any workspace failed.
bool execute_tree_restore_plan(const std::vector<WorkspaceTreeCommands>& plans, const TreeRestoreHooks& hooks);

// Implements the i3-ipc wire protocol: "i3-ipc" magic + u32 length + u32
// type (little-endian) + JSON payload. Sway implements this protocol
// directly (it's not "compatible with," it IS i3's IPC), so this single
// class serves sway today and i3 once v1.1 adds it — named for the
// protocol, not the first WM that uses it (Section 5A).
//
// NOTE: written against the public i3-ipc / sway-ipc specification.
// Requires a live sway (or i3) session to validate end-to-end — see
// README "Status" section.
class I3ProtocolBackend : public WMBackend {
public:
    // socket_env_var: "SWAYSOCK" or "I3SOCK" — which env var holds the
    // socket path, since sway and i3 use different variable names for the
    // same protocol.
    I3ProtocolBackend(const char* socket_env_var, std::string wm_name,
                       std::chrono::milliseconds ipc_timeout);

    std::vector<WorkspaceSession> dump(const std::string& workspace_filter) override;
    std::vector<std::string> list_windows(const std::string& wm_class) override;
    bool place_window(const std::string& window_id, const WindowInfo& slot, const std::string& target_workspace,
                      bool is_floating) override;
    // Builds an i3 layout-file (append_layout) with swallow criteria
    // matching `layout`'s tree shape, writes it to a temp file, and runs
    // `append_layout` on the focused/target workspace — i3's own native
    // mechanism for exactly this (i3-resurrect uses the same command,
    // independently arrived at here — see README license note re: GPLv3).
    // Live-tested against a real headless i3 session; see README Status.
    bool prepare_tree_layout(const LayoutNode& layout, const std::string& target_workspace) override;
    bool supports_tree_reconstruction() const override { return true; }
    bool reconstruct_tree_layouts(const std::vector<WorkspaceTreeRestore>& workspaces) override;
    std::string focused_workspace() override;
    bool focus_workspace(const std::string& workspace) override;
    bool bind_workspace_output(const std::string& workspace, const std::string& output) override;
    std::string wm_name() const override { return wm_name_; }

    // Returns the socket path from the env var, or empty if unset (used by
    // detect_backend to decide whether this WM is even a candidate).
    static std::string socket_path(const char* env_var);

private:
    std::string socket_path_;
    std::string wm_name_;
    std::chrono::milliseconds timeout_;

    // Sends a request of `type` with `payload`, returns the decoded JSON
    // reply. Throws IpcMalformedResponseError if the reply isn't valid
    // JSON or the header magic doesn't match.
    nlohmann::json request(uint32_t type, const std::string& payload);

    // Sends a RUN_COMMAND and logs a diagnostic warning to stderr if any
    // reply entry reports "success": false. Returns true only if every
    // reply entry succeeded.
    bool run_command(const std::string& cmd);

    // Best-effort lookup of the currently focused workspace name.
    std::string focused_workspace_name();
};
