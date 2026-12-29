-- Only loaded by the Tuxintosh login option. Leave other sessions alone.
hl.monitor({output="", mode="highrr", position="auto", scale=1})
hl.config({
    general={gaps_in=0, gaps_out=0, border_size=0},
    decoration={rounding=0, shadow={enabled=false}, blur={enabled=false}},
    animations={enabled=false},
    xwayland={enabled=true, force_zero_scaling=true},
    input={follow_mouse=0, accel_profile="flat"},
    misc={disable_autoreload=true, disable_hyprland_logo=true, disable_splash_rendering=true,
          background_color="rgb(0e1219)", enable_anr_dialog=false, vrr=1},
    render={direct_scanout=1},
    ecosystem={no_update_news=true, no_donation_nag=true},
    cursor={sync_gsettings_theme=false}
})
local control = '/usr/bin/python3 -IB "$TUX_CONTROLLER" '
local keys = {dont_inhibit=true, allow_input_capture=true, submap_universal=true}
hl.bind("CTRL + ALT + Escape", hl.dsp.exec_cmd(control .. "emergency"), keys)
hl.bind("CTRL + ALT + Delete", hl.dsp.exec_cmd(control .. "session"), keys)
hl.bind("CTRL + ALT + Home", hl.dsp.exec_cmd(control .. "outputs"), keys)
hl.bind("CTRL + ALT + T", hl.dsp.exec_cmd("sh -c 'command -v kitty >/dev/null && exec kitty || exec konsole'"), keys)
hl.bind("CTRL + ALT + A", hl.dsp.exec_cmd("antigravity"), keys)
hl.bind("XF86MonBrightnessUp", hl.dsp.exec_cmd(control .. "brightness +5"), keys)
hl.bind("XF86MonBrightnessDown", hl.dsp.exec_cmd(control .. "brightness -5"), keys)
hl.on("hyprland.start", function()
    hl.exec_cmd(control .. "ready")
end)
