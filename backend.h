#pragma once

#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "session.h"

// Section 2 error taxonomy for IPC operations against the live WM.
struct IpcConnectionError : std::runtime_error {
    using std::runtime_error::runtime_error;
};  // covers SocketNotFoundError + ConnectionRefusedError
struct IpcTimeoutError : std::runtime_error {
    using std::runtime_error::runtime_error;
};  // Section 2A — bounded connect/query timeout, same pattern as window-match timeout
struct IpcMalformedResponseError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// One workspace's tiled layout slice for post-match tree reconstruction.
// `matched_ids` is parallel to the layout's Window leaves in DFS order;
// an empty string marks an unmatched leaf to be pruned.
struct WorkspaceTreeRestore {
    const LayoutNode* layout = nullptr;
    std::vector<std::string> matched_ids;
    std::string workspace;
    std::string output;
};

// One implementation per WM protocol family (Section 5A — named for the
// protocol, not the first consumer: I3ProtocolBackend serves both sway and
// i3, since sway implements i3's IPC wire protocol directly).
class WMBackend {
public:
    virtual ~WMBackend() = default;

    // Live layout for one workspace name, or every workspace on the
    // current output if workspace_filter is empty (design doc CLI surface).
    virtual std::vector<WorkspaceSession> dump(const std::string& workspace_filter) = 0;

    // Currently-visible window ids of `wm_class`, in discovery order —
    // consumed by WindowMatcher::ListWindowsFn during restore.
    virtual std::vector<std::string> list_windows(const std::string& wm_class) = 0;

    // Moves a matched window to `target_workspace` and resizes/repositions
    // it into its saved slot. The workspace move must happen — a relaunched
    // process otherwise lands on whatever workspace is currently focused,
    // not necessarily the one it was saved from. `is_floating` must be
    // honored explicitly — a relaunched window defaults to tiled regardless
    // of what it was saved as (confirmed via live testing: a saved floating
    // window came back tiled until this was made an explicit step), so a
    // true implementation needs to force floating state before positioning.
    //
    // NOTE: for a tiled window on a backend where prepare_tree_layout()
    // succeeded, the caller skips this call entirely — the WM already
    // placed the window correctly via its own native swallow/placeholder
    // matching, and calling place_window on top of that would be redundant
    // (and for a real tiling WM, actively wrong — there's no "position" to
    // move a tiled window to outside its container). Still called normally
    // for floating windows and for any backend without tree-layout support.
    // Returns false if the placement IPC command was rejected/failed, so the
    // caller can report a partial restore instead of silently exiting 0.
    virtual bool place_window(const std::string& window_id, const WindowInfo& slot,
                              const std::string& target_workspace, bool is_floating) = 0;

    // Attempts to pre-build the exact tiled container structure of `layout`
    // on `target_workspace` before any window is launched, so relaunched
    // processes land in the right split position automatically instead of
    // being placed by geometry after the fact. Returns false if this
    // backend has no such mechanism (e.g. Hyprland, whose IPC doesn't
    // expose a real split tree to rebuild in the first place) or if the
    // attempt itself failed for any reason — either way, the caller falls
    // back to per-window geometry placement via place_window(), so this is
    // always safe to call speculatively.
    virtual bool prepare_tree_layout(const LayoutNode& /*layout*/, const std::string& /*target_workspace*/) {
        return false;
    }

    // True when this backend can rebuild tiled split trees after windows have
    // been matched (sway/i3 via marks + split commands), so per-window
    // place_window() can be skipped for tiled slots even when
    // prepare_tree_layout() is unavailable or failed.
    virtual bool supports_tree_reconstruction() const { return false; }

    // Reconstructs every supplied workspace's tiled tree after matching,
    // pruning unmatched leaves. Returns false if any IPC command failed
    // (diagnostics logged).
    virtual bool reconstruct_tree_layouts(const std::vector<WorkspaceTreeRestore>& /*workspaces*/) {
        return false;
    }

    // Name of the workspace currently focused, captured before restore starts
    // switching workspaces so it can be restored afterwards. Empty if unknown.
    virtual std::string focused_workspace() { return ""; }

    // Restores focus to a previously captured workspace. Returns false if the
    // backend cannot focus it (or the command was rejected).
    virtual bool focus_workspace(const std::string& /*workspace*/) { return true; }

    // Switches to `workspace` and moves it to `output` when non-empty. Output
    // binding is decoupled from tree reconstruction so it also covers
    // floating-only workspaces and i3's append_layout path. Implementations
    // treat a disconnected output as a warning, not a fatal restore failure.
    virtual bool bind_workspace_output(const std::string& /*workspace*/, const std::string& /*output*/) {
        return true;
    }

    // "sway" | "i3" | "hyprland" — for error messages and the session.json wm field.
    virtual std::string wm_name() const = 0;
};

// One saved workspace that needs output binding after restore: it actually
// received at least one restored window and has a non-empty saved output.
struct OutputBindTarget {
    std::string workspace;
    std::string output;
};

// Pure helper used by run_restore: given the saved session, the workspace name
// for every restore slot, and whether that slot was actually placed, returns
// the workspaces that need output binding (tiled or floating, append_layout
// or reconstructed, i3 or sway). A workspace with no restored windows is not
// returned.
std::vector<OutputBindTarget> collect_output_bind_targets(
    const SessionFile& session, const std::vector<std::string>& slot_workspaces,
    const std::vector<bool>& slot_restored);

// Pure command builder for output binding, WM-aware for quoting. Empty when
// workspace or output is empty.
std::vector<std::string> build_workspace_bind_commands(const std::string& workspace, const std::string& output,
                                                        const std::string& wm_name);

// Detects which WM is running (env vars) and returns the matching backend.
// Returns nullptr if no supported WM is detected — the caller reports this
// as the SocketNotFoundError-equivalent CLI error.
std::unique_ptr<WMBackend> detect_backend(std::chrono::milliseconds ipc_timeout);

// Constructs a backend for a specific wm name — used by `restore` after it
// reads the session.json wm field, independent of what's currently running
// (the wm-field-mismatch check in restore compares this against detect_backend()).
std::unique_ptr<WMBackend> make_backend(const std::string& wm_name, std::chrono::milliseconds ipc_timeout);

// Reads NUL-separated argv from /proc/<pid>/cmdline. Returns empty vector if
// the process has no readable cmdline (e.g. already exited, /proc denied, or
// pid <= 0). If `open_failed` is non-null, sets it to true when pid <= 0 or
// /proc/<pid>/cmdline could not be opened.
std::vector<std::string> read_proc_cmdline(long pid, bool* open_failed = nullptr);
