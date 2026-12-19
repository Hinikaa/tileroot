#include "ipc_hyprland.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <unordered_map>

#include "ipc_socket.h"

using json = nlohmann::json;

namespace {
// Hyprland versions this backend has been written/checked against. Not
// exhaustive — Hyprland's plaintext/JSON IPC shape has been observed to
// shift between releases (Section 1D), so anything outside this list gets
// a warning, not a hard failure.
const std::vector<std::string> kTestedVersions = {"0.55", "0.56", "0.57"};
}  // namespace

std::string HyprlandBackend::socket_dir() {
    const char* sig = std::getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!sig) return "";
    const char* runtime_dir = std::getenv("XDG_RUNTIME_DIR");
    std::string base = runtime_dir ? runtime_dir : "/tmp";
    return base + "/hypr/" + sig;
}

std::string hyprland_workspace_target(const std::string& workspace) {
    if (workspace.empty()) return "";
    if (workspace.rfind("special:", 0) == 0) return workspace;
    const bool negative = workspace[0] == '-';
    const size_t start = negative ? 1 : 0;
    if (start < workspace.size() &&
        std::all_of(workspace.begin() + static_cast<std::ptrdiff_t>(start), workspace.end(),
                    [](unsigned char c) { return c >= '0' && c <= '9'; })) {
        return workspace;
    }
    return "name:" + workspace;
}

bool hyprland_command_reply_ok(const std::string& reply) {
    auto is_space = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; };
    size_t begin = 0;
    while (begin < reply.size() && is_space(static_cast<unsigned char>(reply[begin]))) ++begin;
    size_t end = reply.size();
    while (end > begin && is_space(static_cast<unsigned char>(reply[end - 1]))) --end;
    return reply.compare(begin, end - begin, "ok") == 0;
}

HyprlandBackend::HyprlandBackend(std::chrono::milliseconds ipc_timeout) : timeout_(ipc_timeout) {
    std::string dir = socket_dir();
    if (dir.empty()) {
        throw IpcConnectionError("HYPRLAND_INSTANCE_SIGNATURE is not set — is Hyprland running?");
    }
    command_socket_path_ = dir + "/.socket.sock";
    check_version();
}

std::string HyprlandBackend::send_command(const std::string& cmd) {
    UnixSocket sock(command_socket_path_, timeout_);
    sock.write_all(cmd);
    return sock.read_until_eof();
}

bool HyprlandBackend::dispatch(const std::string& cmd) {
    try {
        const std::string reply = send_command(cmd);
        if (hyprland_command_reply_ok(reply)) return true;
        std::string detail = reply;
        while (!detail.empty() && (detail.back() == '\n' || detail.back() == '\r' || detail.back() == ' ')) {
            detail.pop_back();
        }
        std::cerr << "warning: Hyprland rejected command `" << cmd << "`";
        if (!detail.empty()) std::cerr << " (" << detail << ")";
        std::cerr << "\n";
        return false;
    } catch (const std::exception& e) {
        std::cerr << "warning: Hyprland IPC failed for `" << cmd << "`: " << e.what() << "\n";
        return false;
    }
}

void HyprlandBackend::check_version() {
    std::string raw;
    try {
        raw = send_command("j/version");
    } catch (const std::exception&) {
        return;  // version check is advisory — never block dump/restore on it
    }
    try {
        json v = json::parse(raw);
        std::string version = v.value("version", "");
        bool known = std::any_of(kTestedVersions.begin(), kTestedVersions.end(), [&](const std::string& t) {
            return version.rfind(t, 0) == 0;  // version starts with a tested major.minor
        });
        if (!known && !version.empty()) {
            std::string tested;
            for (size_t i = 0; i < kTestedVersions.size(); ++i) {
                if (i > 0) tested += ", ";
                tested += kTestedVersions[i] + ".x";
            }
            std::cerr << "warning: running Hyprland " << version
                      << " has not been tested with this tool — dump/restore may misparse. "
                         "Tested versions: " << tested << "\n";
        }
    } catch (const json::parse_error&) {
        // Advisory only — a malformed version response doesn't block the real command.
    }
}

namespace {

// Builds one WorkspaceSession from pre-filtered `ws_clients` belonging to
// `target_name`. Shared by both dump() paths (explicit --workspace filter
// and the all-workspaces enumeration) so the clients-to-session translation
// exists exactly once.
WorkspaceSession build_hypr_workspace(const std::vector<const json*>& ws_clients, const std::string& target_name,
                                       const std::string& output_name) {
    WorkspaceSession ws;
    ws.name = target_name;
    ws.output = output_name;

    std::vector<WindowInfo> tiled;
    for (const json* cp : ws_clients) {
        const json& c = *cp;
        WindowInfo w;
        w.wm_class = c.value("class", "");
        long pid = c.value("pid", 0L);
        bool open_failed = false;
        w.cmdline = read_proc_cmdline(pid, &open_failed);
        if (w.cmdline.empty()) {
            std::cerr << "warning: couldn't recover cmdline for window ("
                       << (w.wm_class.empty() ? "unknown class" : w.wm_class) << ") -- it will be skipped: ";
            if (pid <= 0) {
                std::cerr << "no pid reported by Hyprland\n";
            } else if (open_failed) {
                std::cerr << "process already exited, or /proc access denied\n";
            } else {
                std::cerr << "/proc/" << pid << "/cmdline was empty\n";
            }
            continue;
        }

        auto at = c.value("at", std::vector<int>{0, 0});
        auto size = c.value("size", std::vector<int>{0, 0});
        w.x = at.size() > 0 ? at[0] : 0;
        w.y = at.size() > 1 ? at[1] : 0;
        w.w = size.size() > 0 ? size[0] : 0;
        w.h = size.size() > 1 ? size[1] : 0;

        if (c.value("floating", false)) {
            ws.floating.push_back(w);
        } else {
            tiled.push_back(w);
        }
    }

    // No real split tree available (design doc): geometry-order flat
    // split_h, left to right (Section "Data & CLI Surface").
    std::sort(tiled.begin(), tiled.end(), [](const WindowInfo& a, const WindowInfo& b) { return a.x < b.x; });

    if (!tiled.empty()) {
        LayoutNode root;
        root.type = LayoutNode::Type::SplitH;
        for (const auto& w : tiled) {
            LayoutNode leaf;
            leaf.type = LayoutNode::Type::Window;
            leaf.window = w;
            root.children.push_back(std::move(leaf));
        }
        ws.layout = std::move(root);
    }  // else: std::nullopt — Section 1A empty-workspace convention

    return ws;
}

}  // namespace

std::vector<WorkspaceSession> HyprlandBackend::dump(const std::string& workspace_filter) {
    json clients = json::parse(send_command("j/clients"), nullptr, false);
    if (!clients.is_array()) {
        throw IpcMalformedResponseError("clients reply was not a JSON array");
    }

    json workspaces = json::parse(send_command("j/workspaces"), nullptr, false);
    if (!workspaces.is_array()) {
        throw IpcMalformedResponseError("workspaces reply was not a JSON array");
    }

    // Group clients by workspace name in a single O(C) pass rather than
    // scanning every client for every workspace.
    std::unordered_map<std::string, std::vector<const json*>> by_ws;
    for (const auto& c : clients) {
        std::string ws_name = c.value("workspace", json::object()).value("name", "");
        if (!ws_name.empty()) {
            by_ws[ws_name].push_back(&c);
        }
    }

    static const std::vector<const json*> kEmptyClients;
    std::vector<WorkspaceSession> result;

    if (!workspace_filter.empty()) {
        std::string output_name;
        for (const auto& w : workspaces) {
            if (w.value("name", "") == workspace_filter) {
                output_name = w.value("monitor", "");
                break;
            }
        }
        auto it = by_ws.find(workspace_filter);
        const auto& ws_clients = it != by_ws.end() ? it->second : kEmptyClients;
        result.push_back(build_hypr_workspace(ws_clients, workspace_filter, output_name));
        return result;
    }

    // No filter: dump every workspace on every monitor — a user with
    // multiple monitors wants their whole session captured, not just
    // whichever one has focus. `j/workspaces` already enumerates every
    // workspace with windows on it, across all monitors.
    for (const auto& w : workspaces) {
        std::string ws_name = w.value("name", "");
        auto it = by_ws.find(ws_name);
        const auto& ws_clients = it != by_ws.end() ? it->second : kEmptyClients;
        result.push_back(build_hypr_workspace(ws_clients, ws_name, w.value("monitor", "")));
    }
    std::sort(result.begin(), result.end(), workspace_name_less);
    return result;
}

std::vector<std::string> HyprlandBackend::list_windows(const std::string& wm_class) {
    json clients = json::parse(send_command("j/clients"), nullptr, false);
    std::vector<std::string> ids;
    if (!clients.is_array()) return ids;
    for (const auto& c : clients) {
        if (c.value("class", "") == wm_class) {
            ids.push_back(c.value("address", ""));
        }
    }
    return ids;
}

bool HyprlandBackend::place_window(const std::string& window_id, const WindowInfo& slot,
                                    const std::string& target_workspace, bool is_floating) {
    // window_id is a client "address" we parsed ourselves from our own IPC
    // response — safe to interpolate (Section 3B: structured, not
    // string-built from arbitrary/untrusted data). Workspace move (silent —
    // doesn't switch the user's focus) must happen before positioning, same
    // reasoning as the sway/i3 backend.
    const std::string target = hyprland_workspace_target(target_workspace);
    if (target.empty()) {
        std::cerr << "warning: cannot place window " << window_id << ": empty target workspace name\n";
        return false;
    }
    if (!dispatch("dispatch movetoworkspacesilent " + target + ",address:" + window_id)) return false;
    // Applying the same fix confirmed live on i3 (a relaunched window
    // defaults to tiled, floating state must be forced explicitly) by
    // analogy — Hyprland's `setfloating` dispatcher sets floating state on
    // (as opposed to `togglefloating`, which would risk going the wrong way
    // if the window somehow already floated by default). NOT live-verified
    // against a real Hyprland session — see README Status.
    if (is_floating) {
        if (!dispatch("dispatch setfloating address:" + window_id)) return false;
        if (!dispatch("dispatch movewindowpixel exact " + std::to_string(slot.x) + " " +
                      std::to_string(slot.y) + ",address:" + window_id)) {
            return false;
        }
        if (slot.w > 0 && slot.h > 0) {
            if (!dispatch("dispatch resizewindowpixel exact " + std::to_string(slot.w) + " " +
                          std::to_string(slot.h) + ",address:" + window_id)) {
                return false;
            }
        }
    } else {
        // movewindowpixel/resizewindowpixel only apply to floating windows;
        // tiled windows are laid out by Hyprland itself.
        if (!dispatch("dispatch settiled address:" + window_id)) return false;
    }
    return true;
}
