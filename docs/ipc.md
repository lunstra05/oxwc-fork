# Shell and bar IPC

Connect to the Unix stream socket at `$OXWC_SOCKET`, or use
`$XDG_RUNTIME_DIR/oxwc-$WAYLAND_DISPLAY.sock` if the variable is unset.
The socket is accessible to the user running oxwc.

Send one UTF-8 command terminated by a newline per connection. Commands use
space-separated tokens and accept up to 1,022 bytes before the newline. The
versioned commands below return one JSON object per line. One-shot connections
close after the reply. Clients should read until a complete line arrives.

| Command | Reply |
| --- | --- |
| `get-version` | Protocol version and the list of versioned commands |
| `get-state` | A complete desktop snapshot |
| `watch` | An immediate snapshot followed by a snapshot whenever exposed state changes |
| `get-output OUTPUT [DETAIL]` | A snapshot limited to the named output |
| `watch-output OUTPUT [DETAIL]` | An initial filtered snapshot followed by changes to that view |
| `get-keybinds` | Bindings, actions, arguments, descriptions, and config generation |
| `control ACTION …` | A result with boolean `ok` and an `error` string on failure |

Keep watch connections open for reading and use separate connections for
controls and other queries. Replace your local state on each snapshot. Oxwc
coalesces updates in 16 ms batches and suppresses unchanged
snapshots. Slow clients can be disconnected if their queued replies exceed
4 MiB. Reconnect to get a fresh snapshot.

Desktop snapshots have `type: "state"` and `version: 1`. They include
`config_generation`, `gaps_enabled`, `locked`, `active_output`, and `outputs`.
Full snapshots also include `windows`. The `locked` flag updates when the Wayland
session locks or unlocks.
`active_output` is the output name or null. After a successful config reload,
`config_generation` increases. Refresh `get-keybinds` when that value changes.

- Each output has its name, logical position and size, pixel size, scale,
  refresh rate in millihertz, power state, active layout and symbol,
  `focused_window` ID, `focused_title`, `focused_app_id`, and an array of
  workspaces. Focused fields are null when unavailable. Refresh rate is
  zero when unavailable.
- `usable_area` is the output's logical rectangle after mapped layer surfaces
  reserve space. Output watches report changes when a panel maps, unmaps, or
  commits a new exclusive zone.
- Each workspace belongs to its containing output and has a one-based `id`,
  display name, `selected` state, `window_count`, `urgent`, and layout. More than one
  workspace may be selected at once.
- Each managed window has a session-local `id`, `app_id`, `title`, output name
  or null, workspace IDs, and `focused`, `visible`, `floating`, `fullscreen`,
  `urgent`, and `xwayland` flags. `visible` means the window belongs to a selected
  workspace. An off-screen column in the scrolling layout can still be visible
  by this definition. Geometry is the compositor's logical rectangle, or null
  for a window on an unselected workspace.

Strings are JSON-escaped and capped at 1,024 input bytes on a character boundary.
Keep window IDs until they disappear from the snapshot, then discard them.

For output queries, `summary` is the default. It includes the output, its
workspaces and focused window metadata. `windows` adds the window list without
geometry, and `geometry` adds each window's logical rectangle. The global
`active_output` and `locked` fields remain available in every view. A
`watch-output` connection stays open across disconnect and reconnect. While the
named output is absent, its filtered arrays are empty.

Urgency is currently reported from XWayland clients using the ICCCM `WM_HINTS`
urgency flag and clears when the window gains focus. A workspace is urgent if
any window assigned to it is urgent.

## Targeted controls

Pass the output's name, the workspace's one-based ID, or the window's
session-local ID from the snapshot.

| Action and arguments | Effect |
| --- | --- |
| `focus-window WINDOW` | Switch to the window's output and reveal its workspace if needed |
| `close-window WINDOW` | Ask the app to close the window |
| `move-window WINDOW OUTPUT WORKSPACE` | Send the window to the named output and workspace |
| `set-window-fullscreen WINDOW on\|off` | Set fullscreen for the target window |
| `set-window-floating WINDOW on\|off` | Set floating for the target window |
| `focus-output OUTPUT` | Make the named output active |
| `activate-workspace OUTPUT WORKSPACE` | Select one workspace and activate its output |
| `toggle-workspace OUTPUT WORKSPACE` | Add or remove a workspace from the output's selection |
| `set-layout OUTPUT scrolling\|tiling` | Change the layout for selected workspaces on that output |
| `set-output-power OUTPUT on\|off` | Change the named output's power state |
| `set-output-mode OUTPUT WIDTHxHEIGHT[@HZ]` | Change the named output's resolution and optional refresh rate |

Mode changes apply to the running session. A reload reapplies any mode set in
the Lua config. Omitting the refresh rate selects the highest available rate
for that resolution. Providing one selects the nearest available rate.

A close result acknowledges the request. Wait for a snapshot without that
window ID to confirm that the app closed it. Controls are unavailable while the
session is locked.

```sh
oxwc-msg get-state
oxwc-msg watch
oxwc-msg watch-output eDP-1
oxwc-msg watch-output eDP-1 windows
oxwc-msg control activate-workspace eDP-1 2
oxwc-msg control focus-window 12
oxwc-msg control set-output-mode eDP-1 1920x1200@60
```

The legacy `layout`, `outputs`, `windows`, `keybinds`, `reload`, `subscribe`,
and `dispatch` commands retain their text replies. Legacy dispatch workspace
indices remain zero-based.

In the scrolling layout, move focus vertically within the active column
with `dispatch scroll-focus-row -1` (up) or `1` (down). Use
`dispatch scroll-join-or-split -1` (left) or `1` (right) to move the
focused window into an adjacent column or split it out of a stack.
Joining requires the two windows to have the same tag assignments.

```sh
oxwc-msg dispatch scroll-focus-row 1
oxwc-msg dispatch scroll-join-or-split -1
```
