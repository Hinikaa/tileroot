#include "session.h"

#include <unistd.h>

#include <cctype>
#include <sstream>

using json = nlohmann::json;

namespace {

// Fetches a required field, throwing SchemaValidationError (naming the
// field) instead of letting nlohmann::json's generic type_error surface —
// this is what stands between a hand-edited/corrupted session.json and a
// crash (Section 2 GAP: SchemaValidationError).
template <typename T>
T require(const json& j, const char* field) {
    if (!j.is_object()) {
        throw SchemaValidationError(std::string("expected JSON object while reading field: ") + field);
    }
    auto it = j.find(field);
    if (it == j.end()) {
        throw SchemaValidationError(std::string("missing required field: ") + field);
    }
    try {
        return it->get<T>();
    } catch (const json::exception&) {
        throw SchemaValidationError(std::string("field has wrong type: ") + field);
    }
}

json window_to_json(const WindowInfo& w) {
    return json{
        {"class", w.wm_class},
        {"cmdline", w.cmdline},
        {"geometry", json{{"x", w.x}, {"y", w.y}, {"w", w.w}, {"h", w.h}}},
    };
}

WindowInfo window_from_json(const json& j) {
    WindowInfo w;
    w.wm_class = require<std::string>(j, "class");
    w.cmdline = require<std::vector<std::string>>(j, "cmdline");
    if (w.cmdline.empty()) {
        throw SchemaValidationError("window cmdline must not be empty");
    }
    const json& geom = require<json>(j, "geometry");
    w.x = require<int>(geom, "x");
    w.y = require<int>(geom, "y");
    w.w = require<int>(geom, "w");
    w.h = require<int>(geom, "h");
    return w;
}

json layout_to_json(const LayoutNode& node) {
    if (node.type == LayoutNode::Type::Window) {
        json j = window_to_json(*node.window);
        j["type"] = "window";
        return j;
    }
    json children = json::array();
    for (const auto& child : node.children) {
        children.push_back(layout_to_json(child));
    }
    return json{
        {"type", node.type == LayoutNode::Type::SplitH ? "split_h" : "split_v"},
        {"children", children},
    };
}

LayoutNode layout_from_json(const json& j) {
    std::string type = require<std::string>(j, "type");
    if (type == "window") {
        LayoutNode node;
        node.type = LayoutNode::Type::Window;
        node.window = window_from_json(j);
        return node;
    }
    if (type != "split_h" && type != "split_v") {
        throw SchemaValidationError("layout node has unknown type: " + type);
    }
    LayoutNode node;
    node.type = type == "split_h" ? LayoutNode::Type::SplitH : LayoutNode::Type::SplitV;
    const json& children = require<json>(j, "children");
    if (!children.is_array()) {
        throw SchemaValidationError("layout node children must be an array");
    }
    for (const auto& child : children) {
        node.children.push_back(layout_from_json(child));
    }
    return node;
}

}  // namespace

json to_json(const SessionFile& session) {
    json workspaces = json::array();
    for (const auto& ws : session.workspaces) {
        json floating = json::array();
        for (const auto& w : ws.floating) floating.push_back(window_to_json(w));
        json scratchpad = json::array();
        for (const auto& w : ws.scratchpad) scratchpad.push_back(window_to_json(w));

        workspaces.push_back(json{
            {"name", ws.name},
            {"output", ws.output},
            {"layout", ws.layout ? layout_to_json(*ws.layout) : json(nullptr)},
            {"floating", floating},
            {"scratchpad", scratchpad},
        });
    }
    return json{{"wm", session.wm}, {"workspaces", workspaces}};
}

SessionFile session_from_json(const json& j) {
    if (!j.is_object()) {
        throw SchemaValidationError("session root must be a JSON object");
    }
    SessionFile session;
    session.wm = require<std::string>(j, "wm");
    if (session.wm != "sway" && session.wm != "i3" && session.wm != "hyprland") {
        throw SchemaValidationError("wm field must be sway, i3, or hyprland, got: " + session.wm);
    }
    const json& workspaces = require<json>(j, "workspaces");
    if (!workspaces.is_array()) {
        throw SchemaValidationError("workspaces must be an array");
    }
    for (const auto& wsj : workspaces) {
        WorkspaceSession ws;
        ws.name = require<std::string>(wsj, "name");
        ws.output = require<std::string>(wsj, "output");

        auto layout_it = wsj.find("layout");
        if (layout_it == wsj.end()) {
            throw SchemaValidationError("missing required field: layout");
        }
        if (!layout_it->is_null()) {
            ws.layout = layout_from_json(*layout_it);
        }  // else: std::nullopt — empty workspace (Section 1 decision 1A)

        const json& floating = require<json>(wsj, "floating");
        if (!floating.is_array()) {
            throw SchemaValidationError("floating must be an array");
        }
        for (const auto& fj : floating) ws.floating.push_back(window_from_json(fj));
        const json& scratchpad = require<json>(wsj, "scratchpad");
        if (!scratchpad.is_array()) {
            throw SchemaValidationError("scratchpad must be an array");
        }
        for (const auto& sj : scratchpad) ws.scratchpad.push_back(window_from_json(sj));

        session.workspaces.push_back(std::move(ws));
    }
    return session;
}

namespace {

// Recursive box-drawing renderer. `prefix` accumulates the connector
// characters for ancestor levels; `is_last` controls this node's own
// connector (└── vs ├──) and whether it contributes "│   " or "    " to
// its children's prefix.
void render_node(const LayoutNode& node, const std::string& prefix, bool is_last, std::ostringstream& out) {
    out << prefix << (is_last ? "└── " : "├── ");
    if (node.type == LayoutNode::Type::Window) {
        out << node.window->wm_class << "\n";
        return;
    }
    out << (node.type == LayoutNode::Type::SplitH ? "split_h" : "split_v") << "\n";
    std::string child_prefix = prefix + (is_last ? "    " : "│   ");
    for (size_t i = 0; i < node.children.size(); ++i) {
        render_node(node.children[i], child_prefix, i + 1 == node.children.size(), out);
    }
}

}  // namespace

std::string render_pretty(const WorkspaceSession& ws) {
    std::ostringstream out;
    out << ws.name << " (" << ws.output << ")\n";
    if (!ws.layout) {
        out << "  (empty)\n";
    } else {
        render_node(*ws.layout, "", true, out);
    }
    if (!ws.floating.empty()) {
        out << "floating:\n";
        for (const auto& w : ws.floating) out << "  " << w.wm_class << "\n";
    }
    if (!ws.scratchpad.empty()) {
        out << "scratchpad:\n";
        for (const auto& w : ws.scratchpad) out << "  " << w.wm_class << "\n";
    }
    return out.str();
}

bool workspace_name_less(const WorkspaceSession& a, const WorkspaceSession& b) {
    auto leading_num = [](const std::string& name) -> std::optional<long> {
        size_t i = 0;
        while (i < name.size() && std::isdigit(static_cast<unsigned char>(name[i]))) ++i;
        if (i == 0) return std::nullopt;
        try {
            return std::stol(name.substr(0, i));
        } catch (const std::out_of_range&) {
            return std::nullopt;
        }
    };
    auto na = leading_num(a.name);
    auto nb = leading_num(b.name);
    if (na && nb) return *na != *nb ? *na < *nb : a.name < b.name;
    if (na && !nb) return true;
    if (!na && nb) return false;
    return a.name < b.name;
}

std::vector<std::string> normalize_proc_cmdline(std::vector<std::string> argv, const std::string& exe_path) {
    if (argv.empty()) return argv;

    std::string clean_exe = exe_path;
    static constexpr const char kDeleted[] = " (deleted)";
    static constexpr size_t kDeletedLen = sizeof(kDeleted) - 1;
    if (clean_exe.size() > kDeletedLen &&
        clean_exe.compare(clean_exe.size() - kDeletedLen, kDeletedLen, kDeleted) == 0) {
        clean_exe.erase(clean_exe.size() - kDeletedLen);
    }

    auto basename_of = [](const std::string& p) {
        const size_t slash = p.find_last_of('/');
        return slash == std::string::npos ? p : p.substr(slash + 1);
    };
    auto is_steamwebhelper = [&](const std::string& p) { return basename_of(p) == "steamwebhelper"; };
    auto split_ws = [](const std::string& s, std::vector<std::string>& out) {
        size_t i = 0;
        while (i < s.size()) {
            while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
            if (i >= s.size()) break;
            size_t j = i;
            while (j < s.size() && s[j] != ' ' && s[j] != '\t') ++j;
            out.push_back(s.substr(i, j - i));
            i = j;
        }
    };
    // A single element containing whitespace is either a legitimate path
    // with spaces (e.g. "/opt/My App/bin") or a Chromium/Electron-style
    // space-joined command line (e.g. "/usr/bin/app --flag"). Treat it as
    // the latter only when it clearly looks like executable + arguments:
    // the whole string is not itself an executable path, and either the
    // first token is executable or a later token looks like a `-flag`.
    // (This restores the old `access(argv[0], X_OK) != 0` split guard in a
    // form that also works for paths whose target is temporarily absent.)
    auto looks_like_space_joined = [&](const std::string& s) {
        if (::access(s.c_str(), X_OK) == 0) return false;
        std::vector<std::string> tokens;
        split_ws(s, tokens);
        if (tokens.size() < 2) return false;
        if (::access(tokens[0].c_str(), X_OK) == 0) return true;
        for (size_t i = 1; i < tokens.size(); ++i) {
            if (!tokens[i].empty() && tokens[i][0] == '-') return true;
        }
        return false;
    };

    if (argv.size() == 1 && argv[0].find_first_of(" \t") != std::string::npos) {
        const std::string a = argv[0];
        if (!clean_exe.empty() && a == clean_exe) {
            // Exact executable path (possibly containing spaces): keep it whole.
        } else if (!clean_exe.empty() && a.size() > clean_exe.size() &&
                   a.compare(0, clean_exe.size(), clean_exe) == 0 &&
                   (a[clean_exe.size()] == ' ' || a[clean_exe.size()] == '\t')) {
            std::vector<std::string> out;
            out.push_back(clean_exe);
            split_ws(a.substr(clean_exe.size()), out);
            argv = std::move(out);
        } else if (!clean_exe.empty() && is_relative_executable_path(a)) {
            // Resolve relative argv[0] before whitespace splitting. If the
            // first token names the same executable as /proc/<pid>/exe
            // (e.g. "./steamwebhelper --type=gpu"), split it into real argv;
            // otherwise the whole string is a relative path with spaces
            // (e.g. "./My App"), so resolving it yields exactly clean_exe
            // with no spurious trailing argument.
            std::vector<std::string> tokens;
            split_ws(a, tokens);
            if (!tokens.empty() && basename_of(tokens[0]) == basename_of(clean_exe)) {
                tokens[0] = clean_exe;
                argv = std::move(tokens);
            } else {
                argv = {clean_exe};
            }
        } else if (looks_like_space_joined(a)) {
            std::vector<std::string> out;
            split_ws(a, out);
            if (!out.empty()) argv = std::move(out);
        }
    }

    if (argv.empty()) return argv;
    if (is_steamwebhelper(argv[0])) return {"steam"};
    if (is_relative_executable_path(argv[0]) && !clean_exe.empty()) {
        argv[0] = clean_exe;
    }
    if (is_steamwebhelper(argv[0])) return {"steam"};
    return argv;
}

bool is_relative_executable_path(const std::string& argv0) {
    if (argv0.empty() || argv0[0] == '/') return false;
    if (argv0.rfind("./", 0) == 0 || argv0.rfind("../", 0) == 0) return true;
    return argv0.find('/') != std::string::npos;
}

std::vector<std::string> normalize_restore_cmdline(std::vector<std::string> argv) {
    if (argv.empty()) return argv;
    static constexpr const char kDeleted[] = " (deleted)";
    static constexpr size_t kDeletedLen = sizeof(kDeleted) - 1;
    auto strip_deleted = [](std::string s) {
        if (s.size() > kDeletedLen &&
            s.compare(s.size() - kDeletedLen, kDeletedLen, kDeleted) == 0) {
            s.erase(s.size() - kDeletedLen);
        }
        return s;
    };
    auto basename_of = [](const std::string& p) {
        const size_t slash = p.find_last_of('/');
        return slash == std::string::npos ? p : p.substr(slash + 1);
    };
    // Old saved sessions could contain a single space-joined element such as
    // ["/path/steamwebhelper --type=gpu"] or "steamwebhelper (deleted)".
    // Inspect only the leading whitespace-delimited token for the helper
    // basename; normal multi-element argv (including shell metacharacters)
    // is left untouched.
    std::string first = argv[0];
    if (argv.size() == 1) {
        const size_t ws = first.find_first_of(" \t");
        if (ws != std::string::npos) first = first.substr(0, ws);
    }
    if (basename_of(strip_deleted(first)) == "steamwebhelper") return {"steam"};
    if (basename_of(strip_deleted(argv[0])) == "steamwebhelper") return {"steam"};
    return argv;
}
