# SPDX-License-Identifier: GPL-3.0-or-later
"""Display policy for the private login. Only the guest clock is synthesized."""
import json
import os
from pathlib import Path
import re
import subprocess
import time
from typing import NamedTuple

HERE = Path(__file__).resolve().parent


def valid_name(value):
    # Only connector names can enter Lua rules or launcher arguments.
    return isinstance(value, str) and bool(re.fullmatch(r"[A-Za-z][A-Za-z0-9_.-]{0,62}", value))


class Screen(NamedTuple):
    name: str
    width: int
    height: int
    hz: int
    x: int
    y: int


def screen(row):
    if not isinstance(row, dict) or not valid_name(row.get("name")):
        return None
    if (row.get("disabled") or row.get("mirrorOf") not in (None, "none", "") or
            row.get("scale") != 1 or row.get("transform", 0) != 0):
        return None
    w, h, x, y = (row.get(k) for k in ("width", "height", "x", "y"))
    if any(type(v) is not int for v in (w, h, x, y)):
        return None
    if not (320 <= w <= 4095 and 320 <= h <= 4095):
        return None
    rate = row.get("refreshRate")
    if type(rate) not in (int, float) or not 10 <= rate <= 1000:
        return None
    # See kernel/intel_timing.h and fit_edid_rate in scripts/tuxintosh-launch.
    hz = min(round(rate), 300, 655350000 // ((w + 60) * (h + 20)))
    return Screen(row["name"], w, h, hz, x, y)


def select_outputs(rows, primary=None, secondary=None, single=False):
    if not isinstance(rows, list):
        return ()
    active = [s for s in map(screen, rows) if s]
    active.sort(key=lambda s: (s.x, s.y, s.name))
    by_name = {s.name: s for s in active}
    if not active or len(by_name) != len(active):
        return ()
    if ((primary is not None and not valid_name(primary)) or
            (secondary is not None and not valid_name(secondary))):
        return (active[0],)
    first = by_name.get(primary)
    if first is None:
        first = next((s for s in active if s.name != secondary), active[0])
    if (single or len(rows) != 2 or len(active) != 2 or
            (primary and primary != first.name) or
            (secondary and (secondary == first.name or secondary not in by_name))):
        return (first,)
    second = next(s for s in active if s != first)
    if (first.width, first.height) != (second.width, second.height):
        return (first,)
    return first, second


def vrr_target_rate(hz):
    """Cap high-refresh VRR outputs slightly below panel max (default 5 Hz, e.g. 165 -> 160 Hz)
    so frames stay permanently inside the VRR window (zero tearing + minimal latency)."""
    if hz < 120:
        return hz
    raw = os.environ.get("TUX_VRR_HEADROOM", "5").strip()
    try:
        headroom = max(0, min(20, int(raw)))
    except ValueError:
        headroom = 5
    return max(60, hz - headroom)


def arguments(screens):
    if not screens:
        return ["--size", "1920x1080", "--rate", "60"]
    first = screens[0]
    rate = vrr_target_rate(min(s.hz for s in screens))
    args = ["--primary", first.name, "--size", f"{first.width}x{first.height}",
            "--rate", str(rate)]
    if len(screens) == 2:
        args.extend(["--secondary", screens[1].name])
    return args


def best_mode_hz(row):
    """Return the highest available refresh rate matching this output's size."""
    modes = row.get("availableModes") if isinstance(row, dict) else None
    w, h = (row.get("width"), row.get("height")) if isinstance(row, dict) else (None, None)
    if not isinstance(modes, list) or type(w) is not int or type(h) is not int:
        return None
    best = None
    prefix = f"{w}x{h}@"
    for mode in modes:
        if not isinstance(mode, str) or not mode.startswith(prefix):
            continue
        match = re.fullmatch(r"([0-9]+(?:\.[0-9]+)?)Hz", mode[len(prefix):])
        if not match:
            continue
        rate = float(match[1])
        if 10 <= rate <= 1000:
            hz = min(round(rate), 300, 655350000 // ((w + 60) * (h + 20)))
            if best is None or hz > best:
                best = hz
    return best


def render(screens):
    text = (HERE / "desktop.lua").read_text()
    for index, output in enumerate(screens):
        if not valid_name(output.name):
            raise ValueError("Invalid connector name")
        # Request the highest supported refresh rate at the native resolution
        # (some GPU drivers list 60 Hz ahead of 165 Hz as the EDID "preferred" mode).
        text += (f'hl.monitor({{output="{output.name}", mode="highrr", '
                 f'position="{index * output.width}x0", scale=1}})\n')
        if index == 0:
            text += f'hl.config({{cursor={{default_monitor="{output.name}"}}}})\n'
        title = "Apfelkern" if index == 0 else "Apfelkern — Display 2"
        text += (f'hl.workspace_rule({{workspace="{index+1}", monitor="{output.name}", default=true}})\n'
                 f'hl.window_rule({{name="tuxintosh-{index+1}", match={{initial_title="^{title}$"}}, '
                 f'monitor="{output.name}", fullscreen=true}})\n')
    return text


class Layout:
    def __init__(self, run, log, config):
        self.path = Path(run) / "desktop.lua"
        self.log = log
        self.primary = config.get("primary")
        self.secondary = config.get("secondary")
        self.single = config.get("single", False)
        self.env = None
        self.write(())

    def write(self, screens):
        staged = self.path.with_suffix(".next")
        staged.write_text(render(screens))
        staged.replace(self.path)

    def ctl(self, *args):
        env = self.env or {}
        name = env.get("HYPRLAND_INSTANCE_SIGNATURE", "")
        if not (env.get("TUX_PRIVATE_BUS") == "1" and
                env.get("XDG_SESSION_DESKTOP") == "Tuxintosh" and env.get("WAYLAND_DISPLAY") and
                re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.-]{8,}", name) and not name.isdigit()):
            return None
        try:
            return subprocess.check_output(
                ["/usr/bin/hyprctl", "-i", name, *args], env=env,
                timeout=1.5, stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL, text=True)
        except (OSError, subprocess.SubprocessError, UnicodeError):
            return None

    def outputs(self):
        try:
            rows = json.loads(self.ctl("-j", "monitors") or "[]")
        except (ValueError, RecursionError):
            return []
        return rows if isinstance(rows, list) else []

    def restore(self):
        self.single = True
        self.write(())
        self.ctl("reload")
        self.log("Requested default output layout and one display on next boot")

    def launch_args(self, allow_dual):
        # Query again on every guest boot, including after a cable change.
        # A cold compositor may report the first output before its neighbor.
        previous = ()
        for _ in range(5):
            rows = self.outputs()
            current = select_outputs(rows, self.primary, self.secondary)
            if current and current == previous:
                break
            previous = current
            time.sleep(.2)
        selected = select_outputs(rows, self.primary, self.secondary, self.single or not allow_dual)
        want_hz = None
        if len(selected) == 1:
            row = next((r for r in rows if isinstance(r, dict) and r.get("name") == selected[0].name), None)
            best = best_mode_hz(row)
            if best and best > selected[0].hz:
                want_hz = best
        self.write(selected)
        loaded = self.ctl("reload") is not None
        if len(selected) == 1 and loaded and want_hz:
            # Wait briefly for Hyprland to apply highrr (e.g. 60 Hz -> 165 Hz)
            # before passing --rate to tuxintosh-launch.
            for _ in range(6):
                time.sleep(.15)
                refreshed = select_outputs(self.outputs(), selected[0].name, single=True)
                if refreshed and refreshed[0].name == selected[0].name:
                    selected = refreshed
                    if refreshed[0].hz >= want_hz:
                        break
        if len(selected) == 2:
            left, right = selected
            expected = (left._replace(x=0, y=0), right._replace(x=left.width, y=0))
            if loaded:
                consecutive = 0
                for _ in range(6):
                    time.sleep(.2)
                    current = select_outputs(self.outputs(), left.name, right.name)
                    consecutive = consecutive + 1 if current == expected else 0
                    if consecutive == 2:
                        self.log("Verified two aligned outputs")
                        return arguments(current)
            self.log("Could not confirm dual layout")
            self.restore()
            selected = select_outputs(self.outputs(), self.primary, single=True)
        self.log("Using one detected display" if selected else "Using fallback guest mode")
        return arguments(selected)
