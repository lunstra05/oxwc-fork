---@module 'oxwc'
-- Saving this file reloads it. A Lua error keeps the previous config running
-- and shows a notification.

-- Session
-- Mod1 is Alt. Use Mod4 for Super.
local modkey = "Mod1"
oxwc.set_terminal("foot")
oxwc.set_modkey(modkey)
-- Uncomment and customize these entries if you use an external bar or wallpaper.
-- oxwc.autostart({ "waybar", "swaybg -i /path/to/wallpaper.jpg" })

-- Tags and layout
local tags = { "1", "2", "3", "4", "5", "6", "7", "8", "9" }
oxwc.set_tags(tags)
oxwc.set_tag_back_and_forth(true)
oxwc.set_layout("tiling")
oxwc.set_layout_symbol("scrolling", "[S]")
oxwc.set_layout_symbol("tiling", "[T]")
oxwc.layout.set_master_factor(0.55)
oxwc.layout.set_num_master(1)
oxwc.set_floating_position("center")

-- Appearance
oxwc.animations.set_duration(160) -- Milliseconds. Zero disables animations.
-- oxwc.scroll.set_center("on-overflow") -- Center when the previous and focused columns cannot fit together.
oxwc.border.set_width(2)
oxwc.border.set_radius(8) -- Set to 0 for square corners.
-- oxwc.shadow.set({ radius = 16, opacity = 0.24 }) -- Floating windows.
-- oxwc.inactive_dim.set(0.12) -- Reduce inactive window brightness by 12%.
oxwc.border.set_focused_color("#afada3")
oxwc.border.set_unfocused_color("#4d4d4d")
oxwc.gaps.set(10, 10) -- Inner and outer gaps.
oxwc.gaps.set_smart(false)
-- Blur applies to windows with blur = true and a translucent app background.
oxwc.blur.set_strength(2) -- Range 0–2. Zero disables blur.
oxwc.blur.set_passes(1)

-- Layer effects match the namespace exactly. Blur shows through translucent backgrounds.
-- oxwc.layer.rule({ namespace = "waybar", radius = 8, blur = true })
-- oxwc.layer.rule({ namespace = "fuzzel", radius = 12, shadow = true, blur = true })

-- Input and focus
oxwc.set_warp_cursor(true)
oxwc.set_warp_cursor_on_send(true)
oxwc.set_focus_follows_mouse(true)
oxwc.set_repeat_rate(35, 200)
oxwc.input.keyboard({ layout = "us", variant = "", options = "" })
oxwc.input.touchpad({ tap = true, natural_scroll = false, accel_profile = "adaptive" })
-- oxwc.input.mouse({ scroll_factor = 1.5 })
-- oxwc.set_cursor_theme("Adwaita", 24)

-- Displays
-- oxwc.output.set("DP-1", { mode = "2560x1440@144", position = { x = 0, y = 0 }, scale = 1 })
-- oxwc.output.set("eDP-1", { position = { x = 2560, y = 0 }, transform = "90", off = false })
-- Draw X11 apps at native pixel size on scaled monitors.
-- oxwc.set_xwayland_unscaled(true)

-- Window rules match by app_id, X11 class, or title.
oxwc.rule.add({ app_id = "foot", blur = true })
oxwc.rule.add({ app_id = "pavucontrol", floating = true })
oxwc.rule.add({ app_id = "mpv", width = 0.66 })
-- oxwc.rule.add({ app_id = "firefox", tag = 2 })
-- oxwc.rule.add({ title = "Picture-in-Picture", floating = true })

-- Keybindings: oxwc.key.bind(modifiers, key, action [, description])
-- Actions come from the oxwc.* tables or are plain Lua functions.
local key = oxwc.key

-- Applications and session
key.bind({ modkey }, "Return", oxwc.spawn_terminal(), "Open terminal")
key.bind({ modkey }, "D", oxwc.spawn("fuzzel"), "Launcher")
key.bind({ modkey }, "Q", oxwc.client.kill(), "Close window")
key.bind({ modkey, "Shift" }, "Q", oxwc.quit(), "Quit oxwc")
key.bind({ modkey, "Shift" }, "R", oxwc.reload(), "Reload config")

-- Brightness and audio
key.bind({}, "XF86MonBrightnessUp", oxwc.spawn("brightnessctl set 5%+"), "Increase brightness")
key.bind({}, "XF86MonBrightnessDown", oxwc.spawn("brightnessctl set 5%-"), "Decrease brightness")
key.bind({}, "XF86AudioRaiseVolume", oxwc.spawn("wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ 5%+"), "Increase volume")
key.bind({}, "XF86AudioLowerVolume", oxwc.spawn("wpctl set-volume @DEFAULT_AUDIO_SINK@ 5%-"), "Decrease volume")
key.bind({}, "XF86AudioMute", oxwc.spawn("wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle"), "Toggle mute")

-- Window management
key.bind({ modkey }, "H", oxwc.client.focus_stack(-1), "Focus previous")
key.bind({ modkey }, "L", oxwc.client.focus_stack(1), "Focus next")
key.bind({ modkey, "Shift" }, "H", oxwc.client.move_stack(-1), "Move window back")
key.bind({ modkey, "Shift" }, "L", oxwc.client.move_stack(1), "Move window forward")

-- Scrolling columns
key.bind({ modkey }, "K", oxwc.scroll.focus_row(-1), "Focus window above")
key.bind({ modkey }, "J", oxwc.scroll.focus_row(1), "Focus window below")
key.bind({ modkey, "Shift" }, "BracketLeft", oxwc.scroll.join_or_split(-1), "Join or split column left")
key.bind({ modkey, "Shift" }, "BracketRight", oxwc.scroll.join_or_split(1), "Join or split column right")

key.bind({ modkey }, "Space", oxwc.client.toggle_floating(), "Toggle floating")
key.bind({ modkey, "Shift" }, "F", oxwc.client.toggle_fullscreen(), "Toggle fullscreen")
key.bind({ modkey }, "F", oxwc.layout.maximize(), "Maximize column")
key.bind({ modkey }, "Minus", oxwc.layout.cycle_width(-1), "Narrower column")
key.bind({ modkey }, "Equal", oxwc.layout.cycle_width(1), "Wider column")

-- Layout controls
key.bind({ modkey }, "S", oxwc.layout.set("scrolling"), "Scrolling layout")
key.bind({ modkey }, "T", oxwc.layout.set("tiling"), "Tiling layout")
key.bind({ modkey }, "N", oxwc.layout.cycle(), "Next layout")
key.bind({ modkey }, "BracketLeft", oxwc.set_master_factor(-5), "Shrink master")
key.bind({ modkey }, "BracketRight", oxwc.set_master_factor(5), "Grow master")
key.bind({ modkey }, "I", oxwc.inc_num_master(1), "More masters")
key.bind({ modkey }, "O", oxwc.inc_num_master(-1), "Fewer masters")
key.bind({ modkey }, "A", oxwc.toggle_gaps(), "Toggle gaps")

-- Monitors
key.bind({ modkey }, "Comma", oxwc.monitor.focus(-1), "Focus previous monitor")
key.bind({ modkey }, "Period", oxwc.monitor.focus(1), "Focus next monitor")
key.bind({ modkey, "Shift" }, "Comma", oxwc.monitor.tag(-1), "Send to previous monitor")
key.bind({ modkey, "Shift" }, "Period", oxwc.monitor.tag(1), "Send to next monitor")

-- Tags
key.bind({ modkey }, "Tab", oxwc.tag.view_next_nonempty(), "Next occupied tag")
key.bind({ modkey, "Shift" }, "Tab", oxwc.tag.view_prev_nonempty(), "Previous occupied tag")

key.bind({ modkey }, "B", oxwc.spawn("pkill -SIGUSR1 -x waybar || waybar"), "Toggle waybar")

-- Tags are 0-indexed in the API, so tag "1" is index 0
for i = 1, #tags do
    local k = tostring(i % 10)
    key.bind({ modkey }, k, oxwc.tag.view(i - 1))
    key.bind({ modkey, "Shift" }, k, oxwc.tag.move_to(i - 1))
    key.bind({ modkey, "Control" }, k, oxwc.tag.toggle_view(i - 1))
    key.bind({ modkey, "Control", "Shift" }, k, oxwc.tag.toggle(i - 1))
end

-- Chords: press the first key with its modifiers, then the rest within two seconds
key.chord({ modkey }, "X", "F", oxwc.spawn("firefox"), "Launch firefox")
key.chord({ modkey }, "X", "T", oxwc.spawn_terminal(), "Launch terminal")

-- Screenshot
key.bind({ modkey, "Shift" }, "S", function()
    os.execute("grim ~/Photos/Screenshot-$(date +%s).png &")
end, "Screenshot")
