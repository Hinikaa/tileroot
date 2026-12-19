#include <unistd.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <unordered_set>

#include "backend.h"
#include "matcher.h"
#include "session.h"
#include "timeout.h"

namespace {

constexpr auto kDefaultIpcTimeout = std::chrono::milliseconds(5000);    // Section 2A
constexpr auto kDefaultMatchTimeout = std::chrono::milliseconds(15000); // heavy apps (Steam) need >5s

std::atomic<bool> g_interrupted{false};
void handle_sigint(int) { g_interrupted.store(true); }

// Reports exactly which env var(s) detect_backend() checked and whether
// each was set, instead of a flat "no WM detected" -- the difference
// between "none of these are set at all" (wrong shell/session) and "one
// is set but something's still wrong" is itself diagnostic, and this is
// the cheapest place to say so: it's already the failure path.
void log_wm_detection_failure() {
    auto describe = [](const char* var) {
        const char* v = std::getenv(var);
        std::cerr << "  " << var << ": " << (v && v[0] != '\0' ? "set" : "not set") << "\n";
    };
    std::cerr << "error: no supported window manager detected (checked sway, hyprland, i3)\n";
    describe("HYPRLAND_INSTANCE_SIGNATURE");
    describe("SWAYSOCK");
    describe("I3SOCK");
    std::cerr << "is this running inside your Hyprland/sway/i3 session? (not, say, an SSH shell "
                 "or a terminal with a stale/inherited environment)\n";
}

// Same exception, better-targeted advice per failure mode -- the raw
// what() message alone doesn't tell you what to actually go check.
// `context` replaces the default "error: " prefix for call sites that
// need to say what they were doing when it failed (e.g. which workspace).
void log_ipc_failure(const std::exception& e, const std::string& context = "error: ") {
    std::cerr << context << e.what() << "\n";
    if (dynamic_cast<const IpcConnectionError*>(&e)) {
        std::cerr << "couldn't reach the WM's IPC socket -- either the socket file doesn't exist, or "
                      "nothing is listening on it. Is it still running, or did it restart since this shell "
                      "started?\n";
    } else if (dynamic_cast<const IpcTimeoutError*>(&e)) {
        std::cerr << "connected, but got no response in time -- is the WM hung or overloaded?\n";
    } else if (dynamic_cast<const IpcMalformedResponseError*>(&e)) {
        std::cerr << "connected and got a response, but couldn't make sense of it -- wrong WM "
                      "version, or something else is listening on that socket?\n";
    }
}

void print_usage() {
    std::cerr << "usage: tileroot dump [--workspace NAME] [-o FILE] [--pretty] [--verbose]\n"
                 "       tileroot restore [FILE] [--dry-run] [--timeout SECONDS] [--verbose]\n"
                 "       tileroot doctor [FILE]\n"
                 "       tileroot --version | --help\n";
}

enum class SessionLoadStatus { Ok, NotFound, ParseError, SchemaError };

// Shared by run_restore and run_doctor so "read + parse + validate a session
// file" exists exactly once — doctor needs the same three failure modes
// restore already distinguishes (missing file / bad JSON / schema mismatch),
// just reported instead of acted on.
SessionLoadStatus load_session_file(const std::string& path, SessionFile& out, std::string& err) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return SessionLoadStatus::NotFound;
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    nlohmann::json j;
    try {
        j = nlohmann::json::parse(content);
    } catch (const nlohmann::json::parse_error& e) {
        err = e.what();
        return SessionLoadStatus::ParseError;
    }
    try {
        out = session_from_json(j);
    } catch (const SchemaValidationError& e) {
        err = e.what();
        return SessionLoadStatus::SchemaError;
    }
    return SessionLoadStatus::Ok;
}

// Section 1C/2C: write to a temp file then rename() so FILE is never left
// truncated/corrupt by an interrupted write, and both the write and the
// rename are checked rather than assumed to succeed.
bool atomic_write(const std::string& path, const std::string& content) {
    std::string tmp = path + ".tmp." + std::to_string(::getpid());
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            std::cerr << "error: could not open " << tmp << " for writing\n";
            return false;
        }
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.flush();
        out.close();
        if (!out) {
            std::cerr << "error: write failed to " << tmp << "\n";
            std::remove(tmp.c_str());
            return false;
        }
    }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::cerr << "error: could not rename " << tmp << " to " << path << ": " << std::strerror(errno) << "\n";
        std::remove(tmp.c_str());
        return false;
    }
    return true;
}

int run_dump(const std::string& workspace_filter, const std::string& out_file, bool pretty, bool verbose) {
    auto backend = detect_backend(kDefaultIpcTimeout);
    if (!backend) {
        log_wm_detection_failure();
        return 1;
    }
    if (verbose) std::cerr << "verbose: detected wm=" << backend->wm_name() << "\n";

    std::vector<WorkspaceSession> workspaces;
    try {
        workspaces = backend->dump(workspace_filter);
    } catch (const std::exception& e) {
        log_ipc_failure(e);
        return 1;
    }

    if (pretty) {
        for (const auto& ws : workspaces) std::cout << render_pretty(ws);
    }

    if (!out_file.empty() || !pretty) {
        SessionFile session{backend->wm_name(), workspaces};
        std::string json_str = to_json(session).dump(2);
        if (!out_file.empty()) {
            if (verbose) std::cerr << "verbose: writing " << json_str.size() << " bytes to " << out_file << "\n";
            if (!atomic_write(out_file, json_str)) return 1;
        } else if (!pretty) {
            std::cout << json_str << "\n";
        }
    }
    return 0;
}

// Recursively collects every window leaf from `node`, remembering the
// workspace it belongs to via `slot_workspace` (parallel to the returned
// vector by index) — WindowMatcher::PlaceFn needs this to move a
// relaunched window to the right workspace before positioning it.
// `needs_placement` records whether place_window() should still run for
// this slot: false when prepare_tree_layout() already put the WM's own
// native placeholder-matching in charge of this window's position, true
// when it needs the geometry-based fallback (Hyprland, or tree-layout
// failing for some reason). Every slot collected here is tiled (from
// ws.layout, not ws.floating), so it always needs floating explicitly OFF.
void collect_slots(const LayoutNode& node, const std::string& ws_name, bool needs_placement,
                    std::vector<WindowInfo>& slots, std::vector<std::string>& slot_workspace,
                    std::vector<bool>& slot_needs_placement, std::vector<bool>& slot_is_floating,
                    std::vector<size_t>* leaf_slots) {
    if (node.type == LayoutNode::Type::Window) {
        if (leaf_slots) leaf_slots->push_back(slots.size());
        slots.push_back(*node.window);
        slot_workspace.push_back(ws_name);
        slot_needs_placement.push_back(needs_placement);
        slot_is_floating.push_back(false);
        return;
    }
    for (const auto& child : node.children) {
        collect_slots(child, ws_name, needs_placement, slots, slot_workspace, slot_needs_placement,
                      slot_is_floating, leaf_slots);
    }
}

int run_restore(const std::string& file_arg, bool dry_run, std::chrono::milliseconds match_timeout,
                bool verbose) {
    std::string path = file_arg.empty() ? "session.json" : file_arg;
    SessionFile session;
    std::string load_err;
    switch (load_session_file(path, session, load_err)) {
        case SessionLoadStatus::NotFound:
            std::cerr << "error: session file not found: " << path << "\n";
            return 1;
        case SessionLoadStatus::ParseError:
            std::cerr << "error: malformed session file: " << load_err << "\n";
            return 1;
        case SessionLoadStatus::SchemaError:
            std::cerr << "error: " << load_err << "\n";
            return 1;
        case SessionLoadStatus::Ok:
            break;
    }

    auto current = detect_backend(kDefaultIpcTimeout);
    if (!current) {
        log_wm_detection_failure();
        return 1;
    }
    if (current->wm_name() != session.wm) {
        std::cerr << "error: session was saved for " << session.wm << ", but " << current->wm_name()
                   << " is running\n";
        return 1;
    }
    if (verbose) std::cerr << "verbose: wm matches (" << session.wm << "), " << session.workspaces.size()
                            << " workspace(s) in session\n";

    // Refuse up front if ANY target workspace already has windows — fetch all
    // live workspaces once instead of issuing one IPC round-trip per workspace.
    std::vector<WorkspaceSession> live_all;
    try {
        live_all = current->dump("");
    } catch (const std::exception& e) {
        log_ipc_failure(e, "error: could not query live workspaces: ");
        return 1;
    }
    std::unordered_set<std::string> occupied_workspaces;
    for (const auto& lws : live_all) {
        if (lws.layout.has_value() || !lws.floating.empty()) {
            occupied_workspaces.insert(lws.name);
        }
    }
    for (const auto& ws : session.workspaces) {
        if (occupied_workspaces.count(ws.name)) {
            std::cerr << "error: target workspace already has windows: " << ws.name << "\n";
            return 1;
        }
    }

    if (dry_run) {
        for (const auto& ws : session.workspaces) {
            std::cout << "would restore workspace " << ws.name << ":\n" << render_pretty(ws);
        }
        return 0;
    }

    // Capture the user's originally focused workspace before prepare_tree_layout
    // switches through target workspaces; restore it at the end of both the i3
    // append_layout path and the Sway/i3 reconstruction path.
    const std::string original_workspace = current->focused_workspace();
    auto restore_original_focus = [&]() {
        if (original_workspace.empty()) return;
        if (!current->focus_workspace(original_workspace)) {
            std::cerr << "warning: could not restore previously focused workspace `" << original_workspace
                      << "`\n";
        }
    };

    std::vector<WindowInfo> slots;
    std::vector<std::string> slot_workspace;
    std::vector<bool> slot_needs_placement;
    std::vector<bool> slot_is_floating;
    struct WorkspaceRestoreTask {
        const WorkspaceSession* ws = nullptr;
        std::vector<size_t> leaf_slots;
    };
    std::vector<WorkspaceRestoreTask> tree_tasks;
    for (const auto& ws : session.workspaces) {
        if (ws.layout) {
            // Try the WM's native tree-reconstruction mechanism first
            // (i3/sway's append_layout) — if it works, place_window() is
            // skipped for this workspace's tiled slots below, since the WM
            // itself will place relaunched windows correctly via swallow
            // matching. Falls back to per-window geometry placement
            // (place_window) if unsupported (Hyprland) or, for sway/i3, to
            // post-match tree reconstruction via build_tree_restore_commands.
            bool tree_ready = current->prepare_tree_layout(*ws.layout, ws.name);
            const bool can_reconstruct = current->supports_tree_reconstruction();
            const bool post_reconstruct = !tree_ready && can_reconstruct;
            const bool tiled_needs_placement = !tree_ready && !can_reconstruct;
            if (verbose) {
                std::cerr << "verbose: tree layout for workspace " << ws.name << ": "
                          << (tree_ready ? "prepared"
                                         : (post_reconstruct ? "will reconstruct after matching"
                                                             : "unavailable, using geometry placement"))
                          << "\n";
            }
            WorkspaceRestoreTask task;
            task.ws = &ws;
            collect_slots(*ws.layout, ws.name, tiled_needs_placement, slots, slot_workspace,
                          slot_needs_placement, slot_is_floating,
                          post_reconstruct ? &task.leaf_slots : nullptr);
            if (post_reconstruct) tree_tasks.push_back(std::move(task));
        }
        for (const auto& w : ws.floating) {
            slots.push_back(w);
            slot_workspace.push_back(ws.name);
            slot_needs_placement.push_back(true);  // floating windows are never part of the tiled tree-layout
            slot_is_floating.push_back(true);
        }
    }
    restore_original_focus();
    std::vector<bool> slot_deferred_tree(slots.size(), false);
    for (const auto& planned : tree_tasks) {
        for (size_t slot_idx : planned.leaf_slots) {
            if (slot_idx < slot_deferred_tree.size()) slot_deferred_tree[slot_idx] = true;
        }
    }
    if (slots.empty()) {
        std::cout << "nothing to restore\n";
        return 0;
    }

    // Snapshot already-open windows per unique wm_class so pre-existing
    // windows on other workspaces are never claimed or stolen during restore.
    std::unordered_set<std::string> pre_existing;
    {
        std::unordered_set<std::string> seen_classes;
        try {
            for (const auto& slot : slots) {
                if (seen_classes.insert(slot.wm_class).second) {
                    for (const auto& id : current->list_windows(slot.wm_class)) {
                        pre_existing.insert(id);
                    }
                }
            }
        } catch (const std::exception& e) {
            log_ipc_failure(e, "error: could not list existing windows: ");
            return 1;
        }
    }

    std::signal(SIGINT, handle_sigint);  // Section 4A

    WindowMatcher::Config cfg;
    cfg.timeout = match_timeout;
    bool placement_error = false;
    std::vector<bool> slot_placement_failed(slots.size(), false);
    WindowMatcher matcher(
        cfg, [&](const std::string& wm_class) { return current->list_windows(wm_class); },
        [&](const std::string& window_id, size_t slot_index, const WindowInfo& slot) {
            if (slot_needs_placement[slot_index]) {
                try {
                    if (!current->place_window(window_id, slot, slot_workspace[slot_index],
                                               slot_is_floating[slot_index])) {
                        placement_error = true;
                        slot_placement_failed[slot_index] = true;
                    }
                } catch (const std::exception& e) {
                    placement_error = true;
                    slot_placement_failed[slot_index] = true;
                    log_ipc_failure(e, "warning: could not place window: ");
                }
            }
        });

    std::vector<WindowMatcher::Result> results;
    try {
        results = matcher.restore_all(slots, &g_interrupted, pre_existing);
    } catch (const std::exception& e) {
        log_ipc_failure(e, "error: window matching failed: ");
        return 1;
    }

    bool reconstruct_ok = true;
    if (!g_interrupted.load() && !tree_tasks.empty()) {
        std::vector<WorkspaceTreeRestore> tasks;
        tasks.reserve(tree_tasks.size());
        for (const auto& planned : tree_tasks) {
            WorkspaceTreeRestore task;
            task.layout = planned.ws->layout ? &*planned.ws->layout : nullptr;
            task.workspace = planned.ws->name;
            task.output = planned.ws->output;
            task.matched_ids.reserve(planned.leaf_slots.size());
            for (size_t slot_idx : planned.leaf_slots) {
                const auto& r = results[slot_idx];
                task.matched_ids.push_back(r.status == WindowMatcher::Status::Placed ? r.window_id
                                                                                     : std::string());
            }
            tasks.push_back(std::move(task));
        }
        try {
            if (verbose) {
                std::cerr << "verbose: reconstructing tiled tree for " << tasks.size() << " workspace(s)\n";
            }
            reconstruct_ok = current->reconstruct_tree_layouts(tasks);
            if (!reconstruct_ok) std::cerr << "warning: some layout reconstruction commands failed\n";
        } catch (const std::exception& e) {
            reconstruct_ok = false;
            log_ipc_failure(e, "error: could not reconstruct workspace layout: ");
        }
    }

    // Output binding is independent of tree reconstruction: bind every
    // workspace that actually received at least one restored window (tiled or
    // floating, i3 append_layout success or Sway/i3 fallback reconstruction).
    std::vector<bool> slot_restored(slots.size(), false);
    const bool interrupted_now = g_interrupted.load();
    for (size_t i = 0; i < results.size(); ++i) {
        if (results[i].status == WindowMatcher::Status::Placed && !slot_placement_failed[i] &&
            !(interrupted_now && slot_deferred_tree[i])) {
            slot_restored[i] = true;
        }
    }
    try {
        for (const auto& target : collect_output_bind_targets(session, slot_workspace, slot_restored)) {
            if (verbose) {
                std::cerr << "verbose: binding workspace " << target.workspace << " to output " << target.output
                          << "\n";
            }
            current->bind_workspace_output(target.workspace, target.output);
        }
    } catch (const std::exception& e) {
        log_ipc_failure(e, "warning: could not bind workspace output: ");
    }
    restore_original_focus();

    int placed = 0, failed = 0, matched_unplaced = 0;
    for (size_t i = 0; i < results.size(); ++i) {
        const auto& r = results[i];
        switch (r.status) {
            case WindowMatcher::Status::Placed:
                if (slot_placement_failed[i]) {
                    ++failed;
                    std::cerr << "warning: could not place window for " << r.wm_class << "\n";
                } else if (interrupted_now && slot_deferred_tree[i]) {
                    ++matched_unplaced;
                } else {
                    ++placed;
                    if (verbose) std::cerr << "verbose: placed " << r.wm_class << " -> " << r.window_id << "\n";
                }
                break;
            case WindowMatcher::Status::LaunchFailed:
                ++failed;
                std::cerr << "warning: could not launch process for " << r.wm_class << "\n";
                break;
            case WindowMatcher::Status::TimedOut:
                ++failed;
                std::cerr << "warning: window matching " << r.wm_class << " not found, skipping\n";
                break;
            case WindowMatcher::Status::Interrupted:
                ++failed;
                break;
        }
    }

    if (interrupted_now) {
        std::cerr << placed << " of " << results.size() << " windows restored before interrupt\n";
        if (matched_unplaced > 0) {
            std::cerr << "warning: " << matched_unplaced
                      << " matched tiled window(s) were not moved because layout reconstruction was skipped after "
                         "interrupt\n";
        }
        return 1;
    }
    std::cout << placed << " of " << results.size() << " windows restored\n";
    if (!reconstruct_ok) std::cerr << "warning: layout reconstruction failed; restored layout may be incomplete\n";
    return (failed > 0 || placement_error || !reconstruct_ok) ? 1 : 0;  // Section 1B partial failure
}

// Runs every precondition restore itself would check (WM detected, IPC
// reachable, session file parses, wm matches, target workspaces free) and
// reports each one instead of stopping at the first failure like restore
// does — the point is to tell you *why* a restore would fail before you run
// it, not to restore anything. Reuses detect_backend/log_wm_detection_failure
// /log_ipc_failure/load_session_file rather than re-deriving any of it.
int run_doctor(const std::string& file_arg) {
    bool all_ok = true;
    auto check = [&](bool ok, const std::string& label) {
        std::cout << (ok ? "[ok]   " : "[FAIL] ") << label << "\n";
        if (!ok) all_ok = false;
    };

    auto backend = detect_backend(kDefaultIpcTimeout);
    check(backend != nullptr, backend ? ("window manager detected: " + backend->wm_name())
                                       : "window manager detected");
    if (!backend) {
        log_wm_detection_failure();
        return 1;
    }

    bool ipc_ok = false;
    std::vector<WorkspaceSession> live_all;
    try {
        live_all = backend->dump("");
        ipc_ok = true;
        check(true, backend->wm_name() + " IPC socket is reachable");
    } catch (const std::exception& e) {
        check(false, backend->wm_name() + " IPC socket is reachable");
        log_ipc_failure(e, "  ");
    }

    std::string path = file_arg.empty() ? "session.json" : file_arg;
    SessionFile session;
    std::string load_err;
    auto load_status = load_session_file(path, session, load_err);
    if (load_status == SessionLoadStatus::NotFound) {
        if (file_arg.empty()) {
            std::cout << "[skip] no session.json in the current directory (nothing to restore yet)\n";
            return all_ok ? 0 : 1;
        }
        check(false, "session file exists: " + path);
        return 1;
    }
    check(load_status == SessionLoadStatus::Ok, "session file is valid: " + path);
    if (load_status != SessionLoadStatus::Ok) {
        std::cout << "  " << load_err << "\n";
        return 1;
    }

    bool wm_match = backend->wm_name() == session.wm;
    check(wm_match, "session matches the running window manager (" + backend->wm_name() + ")");
    if (!wm_match) std::cout << "  session was saved for " << session.wm << "\n";

    if (!ipc_ok) {
        return 1;
    }

    std::unordered_set<std::string> occupied_workspaces;
    for (const auto& lws : live_all) {
        if (lws.layout.has_value() || !lws.floating.empty()) {
            occupied_workspaces.insert(lws.name);
        }
    }
    for (const auto& ws : session.workspaces) {
        bool occupied = occupied_workspaces.count(ws.name) > 0;
        check(!occupied, "workspace " + ws.name + " is free to restore into");
        if (occupied) std::cout << "  already has windows -- restore will refuse this workspace\n";
    }

    return all_ok ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    if (args.empty()) {
        print_usage();
        return 1;
    }
    if (args[0] == "--help" || args[0] == "-h") {
        print_usage();
        return 0;
    }
    if (args[0] == "--version") {
        std::cout << "tileroot 0.5.1\n";
        return 0;
    }

    std::string command = args[0];
    if (command == "dump") {
        std::string workspace_filter, out_file;
        bool pretty = false, verbose = false;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--workspace" && i + 1 < args.size()) {
                workspace_filter = args[++i];
            } else if (args[i] == "-o" && i + 1 < args.size()) {
                out_file = args[++i];
            } else if (args[i] == "--pretty") {
                pretty = true;
            } else if (args[i] == "--verbose") {
                verbose = true;
            } else {
                std::cerr << "error: unrecognized argument: " << args[i] << "\n";
                print_usage();
                return 1;
            }
        }
        return run_dump(workspace_filter, out_file, pretty, verbose);
    }

    if (command == "restore") {
        std::string file_arg;
        bool dry_run = false, verbose = false;
        std::chrono::milliseconds match_timeout = kDefaultMatchTimeout;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--dry-run") {
                dry_run = true;
            } else if (args[i] == "--verbose") {
                verbose = true;
            } else if (args[i] == "--timeout") {
                if (i + 1 >= args.size()) {
                    std::cerr << "error: --timeout requires a positive integer number of seconds\n";
                    print_usage();
                    return 1;
                }
                const std::string value = args[++i];
                if (!parse_positive_seconds(value, match_timeout)) {
                    std::cerr << "error: invalid --timeout value: " << value
                              << " (expected positive integer seconds, max " << kMaxRestoreTimeoutSeconds
                              << ")\n";
                    print_usage();
                    return 1;
                }
            } else if (args[i][0] != '-') {
                file_arg = args[i];
            } else {
                std::cerr << "error: unrecognized argument: " << args[i] << "\n";
                print_usage();
                return 1;
            }
        }
        return run_restore(file_arg, dry_run, match_timeout, verbose);
    }

    if (command == "doctor") {
        std::string file_arg;
        for (size_t i = 1; i < args.size(); ++i) {
            if (args[i][0] != '-') {
                file_arg = args[i];
            } else {
                std::cerr << "error: unrecognized argument: " << args[i] << "\n";
                print_usage();
                return 1;
            }
        }
        return run_doctor(file_arg);
    }

    std::cerr << "error: unknown command: " << command << "\n";
    print_usage();
    return 1;
}
