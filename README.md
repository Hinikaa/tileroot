# tileroot

Save and restore your tiling window manager's layout across a reboot or crash — sway, Hyprland, and i3, all with one tool.

## Overview

Every sway/Hyprland/i3 user eventually hand-rolls a shell script that calls `swaymsg`/`hyprctl` + `jq` to save their window layout, and every one of those scripts breaks the next time the WM updates. The one existing attempt at a real tool, [`hypr-session-restore`](https://github.com/UpayanChatterjee/hypr-session-restore), is Hyprland-only and — by its own README — can't reconstruct the actual tiling layout tree, because Hyprland's IPC doesn't expose one. [`i3-resurrect`](https://github.com/JonnyHaystack/i3-resurrect) solves this well for i3, but nothing unifies i3, sway, and Hyprland in one tool.

`tileroot` does. Sway and i3 implement the *same* IPC wire protocol (`GET_TREE`, `GET_WORKSPACES`, `RUN_COMMAND`), so `dump` captures the exact split tree for both. On i3, `append_layout` pre-builds a placeholder container tree with per-window match criteria, which relaunched processes then "swallow" into automatically — live-verified: dump a nested layout, close everything, restore, dump again, byte-for-byte identical structure for matched windows. Sway intentionally omits `append_layout`, so after windows are matched `restore` rebuilds their nested `split_h`/`split_v` tree with marks, split commands, and exact nested/3+-sibling resize correction, and binds each workspace back to its saved output. Both paths also bind every workspace that actually received restored windows (including floating-only workspaces and the i3 `append_layout` path) to its saved output and restore the originally focused workspace. Hyprland's IPC genuinely doesn't expose a split tree at all, so there `tileroot` is honest about the ceiling: `dump` records every tiled window's exact geometry in left-to-right order and `restore` replays that geometry for floating windows while tiled windows are moved to their saved workspace (never sent floating-only geometry commands).

![demo](demo.gif)

*Recorded live against a real running Hyprland session — not staged.*

## Install

**AUR (Arch, recommended for this audience):**
```
paru -S tileroot
```

**Manual (any distro):**
```
curl -sL https://github.com/Hinikaa/tileroot/releases/latest/download/install.sh | sh
```

**From source:**
```
git clone https://github.com/Hinikaa/tileroot
cd tileroot
make tileroot
```
Requires a C++17 compiler, the `nlohmann-json` header (`nlohmann-json` on Arch, `nlohmann-json3-dev` on Debian/Ubuntu, `json-devel` on Fedora), and `libX11` (`libx11` on Arch, `libx11-dev` on Debian/Ubuntu, `libX11-devel` on Fedora — used only to resolve a window's PID via `_NET_WM_PID` on i3, which doesn't include it in `GET_TREE` the way sway does; already present on any system that can run i3 as its WM).

## Usage

```
tileroot dump [--workspace NAME] [-o FILE] [--pretty] [--verbose]
tileroot restore [FILE] [--dry-run] [--timeout SECONDS] [--verbose]
tileroot doctor [FILE]
```

`dump` with no `-o` prints session JSON to stdout; `-o FILE` writes it atomically (a crash or Ctrl-C mid-write never corrupts an existing save). `--pretty` prints a human-readable box-drawing tree instead — good for a screenshot, not meant to be parsed. `restore` reads `session.json` in the current directory by default, or a path you give it; `--dry-run` shows what it *would* do without launching anything.

`restore` refuses to run if the target workspace already has windows — it never merges or clobbers. If some windows can't be matched within 15 seconds (override with `--timeout SECONDS`, capped at 86400; app didn't start in time, binary went missing) it logs a warning, places everything it could, and exits non-zero so scripts can detect a partial restore. On the Sway/i3 post-match reconstruction fallback, unmatched leaves are pruned from the reconstructed tree and single-child splits collapse. On i3's native `append_layout` path, placeholders for unmatched/failed leaves are *not* currently pruned, so an empty placeholder container can remain after a partial failure (known limitation; the README does not claim otherwise).

`doctor` checks every precondition a `restore` would need — WM detected, IPC socket reachable, session file present and valid, `wm` field matches what's running, and each target workspace is free — and reports pass/fail on all of them instead of stopping at the first problem, so you know *why* a restore would fail before running it:
```
$ tileroot doctor
[ok]   window manager detected: hyprland
[ok]   hyprland IPC socket is reachable
[ok]   session file is valid: session.json
[ok]   session matches the running window manager (hyprland)
[FAIL] workspace 1 is free to restore into
  already has windows -- restore will refuse this workspace
```

## Example

```
# On workspace 1: a browser on the left, a terminal on the right
$ tileroot dump -o ~/.config/tileroot/work.json

# ...reboot, or close everything...

$ tileroot restore ~/.config/tileroot/work.json
2 of 2 windows restored
```

## License note on i3-resurrect

`i3-resurrect` is GPLv3, which is not compatible with this project's MITNC-1.0 license — no code from it is used here. `tileroot`'s sway/i3 backend is a clean-room implementation against the *public* i3-ipc wire protocol specification (the framing and message types sway/i3 themselves document, not `i3-resurrect`'s source), and the window-matching logic is independently designed.

## Security

`restore` launches processes from the saved `cmdline` in your session file. Because sharing session files (dotfiles, "here's my rice") is exactly what this tool is for, `cmdline` is stored as an argument array and executed directly via `posix_spawn` — **never** through a shell. A session file with something like `["echo", "; rm -rf ~"]` in it prints that string literally; it does not run `rm`. See `test_matcher.cpp::test_spawn_does_not_shell_interpret_cmdline` for the regression test that guards this.

## Status

- **Hyprland backend: live-validated across 0.55.x–0.57.x, including multi-monitor (v0.5.0).** Tested end-to-end against real running Hyprland sessions (including Hyprland 0.57.2) — `dump` across multiple real workspaces and monitors, `--pretty`, atomic `-o` writes, `doctor`, and the wm-mismatch/occupied-workspace refusal paths all confirmed working against real windows.
- **i3 backend (`I3ProtocolBackend`): live-validated against a real headless i3 session, including multi-monitor (v0.3.0 / v0.5.0).** Not just "should work" — actually tested: `dump` across 4 workspaces spread over two real (fake-output) monitors, `--pretty`, `doctor`, and a full `restore` round-trip putting every window back on its original workspace name, including the `append_layout` tree reconstruction and floating-window restoration, verified byte-for-byte against the original layout. Several real bugs were found and fixed in the process (see below) that no amount of reading the protocol spec would have caught.
- **Sway backend: shares the same `I3ProtocolBackend` IPC path as i3** for `dump`, window listing, and post-match tree reconstruction. Since Sway does not implement i3's `append_layout` command, `restore` reconstructs the saved nested split tree after matching using marks, `splith`/`splitv`, `--no-auto-back-and-forth` workspace moves, decoupled output binding, and exact nested/3+-sibling resize correction (split wrapper marks for nested splits, then adjacent-sibling grow/shrink correction against live sizes); unmatched leaves are pruned and single-child splits collapse. The command plan and resize strategy are live-validated against i3's shared tree semantics and covered by unit tests, and Sway command quoting is WM-aware for Sway's runtime IPC parser. Not independently re-verified end-to-end against a live Sway session by the maintainer — no sway binary available in this environment. If you run Sway, testing this version is genuinely useful (see [issue #1](https://github.com/Hinikaa/tileroot/issues/1)).
- **What got fixed getting i3 working, in order of discovery:**
  1. A real sway user reported `dump` only capturing scratchpad windows (v0.1.1) — `GET_TREE`'s `focused` flag lives on the focused leaf window, not its ancestor workspace, so detection silently fell through to sway's internal `__i3` pseudo-output. Fixed via `GET_WORKSPACES` instead of inferring focus from `GET_TREE`.
  2. Testing against real i3 found workspaces aren't direct children of an output in `GET_TREE` — they're nested inside a `"content"` wrapper alongside dock areas for bars. Fixed with a recursive search instead of assuming a fixed nesting depth.
  3. i3's `GET_TREE` doesn't include a `"pid"` field on window nodes the way sway's does, so cmdline recovery silently failed for every window. Fixed by resolving the PID via the X11 `_NET_WM_PID` property instead (see the `libX11` dependency above).
  4. `restore` was only doing geometry-based placement (position + resize) for all three backends — true for Hyprland by necessity, but sway/i3 don't need that limitation. Rebuilt to use `append_layout` for real tree reconstruction, and separately found that a relaunched window defaults to tiled regardless of how it was saved — floating state now has to be set explicitly.
  5. `dump` with no `--workspace` filter only ever returned workspaces on one output/monitor — the one the command was run from — instead of every workspace on every monitor (v0.3.0). Fixed for both the i3/sway and Hyprland backends: `dump` now enumerates every real output/monitor and returns all of its workspaces, sorted the way i3/sway/Hyprland bars order them (by leading workspace number). `restore` already distributed windows to their saved workspace names correctly — verified live rather than assumed.
- **Multi-monitor / multi-workspace on sway/i3/Hyprland:** now live-tested (v0.3.0) — see above. `restore` refuses per-workspace if occupied, and reconstructs each workspace independently.
- **Scratchpad windows (sway/i3) are still not captured** by `dump` — the `__i3_scratch` workspace is now correctly excluded from being mistaken for a real workspace, but its contents aren't read into the session yet. Separate from the bugs above; a real feature gap, not a bug.
- **`tileroot doctor` (v0.4.0):** checks WM detection, IPC reachability, session-file validity, wm match, and per-workspace occupancy up front and reports pass/fail on each, instead of restore stopping at the first failure. Live-tested against a real running Hyprland desktop, including the occupied-workspace and malformed-file/missing-file paths.
- **`dump` warns instead of silently dropping unrecoverable windows (v0.4.0)** — when `/proc/<pid>/cmdline` cannot be read (process exited, `/proc` access denied, or no pid at all), `dump` prints which reason applies on both backends.
- **Performance, safety & packaging polish (v0.5.0):**
  - `restore` snapshots pre-existing windows per class before launching so existing windows on other workspaces are never claimed or stolen, and caches per-class `list_windows` lookups once per poll tick.
  - `restore` and `doctor` issue a single `dump("")` IPC query instead of one query per workspace; `HyprlandBackend::dump` groups clients by workspace in a single O(C) pass; `I3ProtocolBackend::dump` resolves `/proc` & X11 only for selected target workspaces; `X11PidResolver` opens `$DISPLAY` lazily (skipped completely on Wayland/sway).
  - Sockets use `SOCK_CLOEXEC` + `SO_SNDTIMEO`/`SO_RCVTIMEO` + `EINTR` retries; `atomic_write` uses PID-scoped temp paths and cleans up on error; i3 workspace names are escaped in IPC commands; schema validation catches non-array/non-object payloads cleanly.
  - `Makefile` adds incremental builds, `LDFLAGS` support, and `install`/`uninstall` targets; completions include `doctor`; `release.yml` publishes `install.sh` directly to GitHub Releases.

- **Chromium/Electron cmdline normalization & Sway restore polish (v0.5.1):**
  - Chromium, Brave, and Electron apps often overwrite `/proc/<pid>/cmdline` NUL separators with spaces in place, producing an unlaunchable single-element `cmdline` like `["/opt/brave-bin/brave --app-id=..."]`. `dump` now resolves `/proc/<pid>/exe` and splits those into real `argv` tokens (live-verified on Vesktop and Helium Browser).
  - `I3ProtocolBackend::prepare_tree_layout()` returns early on `sway` instead of switching focus and sending an unsupported `append_layout`, and `node_wm_class()` falls back to `window_properties.class` when `app_id` is empty `""` (common for XWayland windows on Sway).
- **Audit hardening (post-v0.5.1):**
  - Nested split resizes target each split wrapper's temporary mark, all marks stay until resizing finishes, and 3+-sibling splits are corrected exactly with adjacent-sibling grow/shrink against live sizes (live-validated against headless i3 for Adam's `split_v(A, split_h(B, C))`, 3-level nested splits, and a 3-child `split_h`).
  - Reconstruction is preflighted against a fresh `GET_TREE` and fail-fast per workspace, with cleanup unmarks still issued after failures; matched tiled windows are never silently reported as placed after a SIGINT skipped reconstruction.
  - Output binding is decoupled from reconstruction and covers every workspace with restored windows (including floating-only and i3 `append_layout`), using `workspace --no-auto-back-and-forth` + `move workspace to output` with disconnected outputs as warnings. The originally focused workspace is captured before `prepare_tree_layout` and restored at the end of both paths.
  - `workspace_auto_back_and_forth yes` can no longer redirect restore moves/switches/focus/output binding; all restore workspace/move commands carry `--no-auto-back-and-forth` (live-validated on i3).
  - Placement failures are propagated to a non-zero restore exit code, including Hyprland dispatcher replies; Hyprland workspace targets pass `special:...` through verbatim and accept negative numeric IDs, while empty workspace names are skipped.
  - `--timeout` is capped at 86400 seconds and the matcher deadline saturates rather than overflowing; Chrome/Electron path-with-spaces, relative-with-spaces, space-joined `steamwebhelper`, and `(deleted)` cmdline cases are handled without corrupting literal arguments.
  - i3's `append_layout` still does not prune placeholders for unmatched/failed leaves (see Usage note above); Sway quoting is covered by unit tests but Sway itself was not available for live re-verification.

None of this is silent — every gap above is either a loud error at runtime or a documented limitation, never a quiet wrong answer.

## Stats for nerds

| | |
|---|---|
| Lines of C++ (core + tests) | 4,444 |
| Test functions / assertions | 27 / 233 |
| Runtime dependencies | 2 (`nlohmann/json` header-only at build time, `libX11`) |
| Binary size (release, unstripped) | 594 KB |
| Binary size (stripped) | 483 KB |
| Compiler warnings (`-Wall -Wextra`) | 0 |
| Shells that never see your `cmdline` | all of them (see [Security](#security)) |
| Design-review rounds before implementation | 3 rounds, 14 issues caught before a line of code existed |
| Real bugs found by real testing vs. by reading the spec | 5 vs. 0 |

## License

[MIT + NO CLAUDE License (MITNC-1.0)](LICENSE) — permissive MIT-style terms for everyone except Anthropic, PBC and Claude (changed from MIT on 2026-12-21; prior commits remain under MIT).
