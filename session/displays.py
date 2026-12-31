# SPDX-License-Identifier: GPL-3.0-or-later
"""Display policy for the private login. Only the guest clock is synthesized."""
import configparser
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
    # The compositor starts at the preferred resolution. Only use a faster
    # advertised timing at exactly that size. Never interpolate a modeline.
    mode: str = "preferred"


def native_mode(row, width, height):
    modes = row.get("availableModes")
    if not isinstance(modes, list):
        return "preferred"
    size = f"{width}x{height}"
    fastest = 0
    chosen = "preferred"
    for mode in modes:
        if not isinstance(mode, str) or len(mode) > 40:
            continue
        match = re.fullmatch(size + r"@([0-9]{1,4}(?:\.[0-9]{1,6})?)Hz", mode)
        if match:
            hz = float(match[1])
            if fastest < hz and 10 <= hz <= 1000:
                fastest, chosen = hz, mode[:-2]
    return chosen if fastest + 0.01 >= row["refreshRate"] else "preferred"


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
    hz = min(round(rate), 300)
    return Screen(row["name"], w, h, hz, x, y, native_mode(row, w, h))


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
    """Cap high-refresh VRR outputs slightly below panel max so frames stay
    inside the VRR window. Default headroom is 5 Hz (165 -> 160); set
    TUX_VRR_HEADROOM=0 to keep the panel's maximum rate."""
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


def mouse_rules(path):
    """Translate Plasma's per-device libinput preferences into private Lua rules."""
    prefs = configparser.ConfigParser(interpolation=None, strict=False)
    try:
        prefs.read(path, encoding="utf-8")
    except (configparser.Error, UnicodeError):
        return ""
    rules = []
    for section in prefs.sections():
        match = re.fullmatch(r"Libinput\]\[[0-9]+\]\[[0-9]+\]\[([a-zA-Z0-9 ._+-]{1,128})", section)
        if not match:
            continue
        name = match[1].lower().replace(" ", "-")
        device = prefs[section]
        values = []
        try:
            speed = device.getfloat("PointerAcceleration")
            if speed is not None and -1 <= speed <= 1:
                values.append(f"sensitivity={speed}")
        except ValueError:
            pass
        profile = {"1": "flat", "2": "adaptive"}.get(device.get("PointerAccelerationProfile"))
        if profile:
            values.append(f'accel_profile="{profile}"')
        for setting, option in (("NaturalScroll", "natural_scroll"), ("LeftHanded", "left_handed")):
            value = device.get(setting, "").lower()
            if value in ("true", "false"):
                values.append(f"{option}={value}")
        if values:
            rules.append(f'hl.device({{name="{name}", {", ".join(values)}}})\n')
    return "".join(rules)


def render(screens, mouse=""):
    text = (HERE / "desktop.lua").read_text() + mouse
    for index, output in enumerate(screens):
        if not valid_name(output.name):
            raise ValueError("Invalid connector name")
        mode = output.mode
        if mode != "preferred" and not re.fullmatch(
                rf"{output.width}x{output.height}@[0-9]{{1,4}}(?:\.[0-9]{{1,6}})?", mode):
            raise ValueError("Invalid monitor mode")
        text += (f'hl.monitor({{output="{output.name}", mode="{mode}", '
                 f'position="{index * output.width}x0", scale=1}})\n')
        if index == 0:
            text += f'hl.config({{cursor={{default_monitor="{output.name}"}}}})\n'
        # Keep previous releases on the same monitors during recovery.
        title = "(Tuxintosh|Apfelkern)" + ("" if index == 0 else " — Display 2")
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
        config_home = Path(os.environ.get("XDG_CONFIG_HOME") or Path.home() / ".config")
        self.mouse = mouse_rules(config_home / "kcminputrc") if config_home.is_absolute() else ""
        self.env = None
        self.write(())

    def write(self, screens):
        staged = self.path.with_suffix(".next")
        staged.write_text(render(screens, self.mouse))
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

    def _default_layout(self):
        self.write(())
        self.ctl("reload")

    def restore(self):
        # An explicit Ctrl+Alt+Home persists for the rest of this login.
        self.single = True
        self._default_layout()
        self.log("Requested default output layout and one display on next boot")

    def launch_args(self, allow_dual):
        # Query again on every guest boot, including after a cable change.
        # Two identical reports of just the first output can arrive before
        # its neighbor. Give the pair a full second unless single was requested.
        single = self.single or not allow_dual
        previous = ()
        for attempt in range(6):
            if attempt:
                time.sleep(.2)
            selected = select_outputs(self.outputs(), self.primary, self.secondary, single)
            if selected and selected == previous and (single or len(selected) == 2):
                break
            previous = selected
        self.write(selected)
        loaded = self.ctl("reload") is not None
        if len(selected) == 2:
            left, right = selected
            for fallback in (False, True):
                if fallback:
                    if all(s.mode == "preferred" for s in selected):
                        break
                    self.write(tuple(s._replace(mode="preferred") for s in selected))
                    loaded = self.ctl("reload") is not None
                if not loaded:
                    continue
                # Confirm the settled pair, retrying preferred timings before
                # allowing an unsupported refresh to cost the second screen.
                previous = ()
                for _ in range(6):
                    time.sleep(.2)
                    current = select_outputs(self.outputs(), left.name, right.name)
                    if (len(current) == 2 and current == previous and
                            (current[0].width, current[0].height) == (left.width, left.height) and
                            (current[0].x, current[0].y) == (0, 0) and
                            (current[1].x, current[1].y) == (current[0].width, 0)):
                        self.log("Verified two aligned outputs")
                        return arguments(current)
                    previous = current
            # A transient alignment failure only affects this guest boot.
            self.log("Could not confirm dual layout, retrying on next boot")
            self._default_layout()
        if loaded or len(selected) == 2:
            # A mode reload can also change a lone output. Keep
            # the selected connector if present, and never promote a late
            # second display during an explicitly single guest boot.
            primary = selected[0].name if len(selected) == 1 else self.primary
            previous = selected = ()
            for _ in range(6):
                time.sleep(.2)
                current = select_outputs(self.outputs(), primary, self.secondary, single=True)
                if current and current == previous:
                    selected = current
                    break
                previous = current
        self.log("Using one detected display" if selected else "Using fallback guest mode")
        return arguments(selected)
