# SPDX-License-Identifier: GPL-3.0-or-later
import base64
from pathlib import Path
import runpy
import struct
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
BATTERY = runpy.run_path(str(ROOT / "scripts/host-battery.py"))
BRIGHTNESS = runpy.run_path(str(ROOT / "scripts/host-brightness.py"))
CONTROLS = runpy.run_path(str(ROOT / "desktop/system_controls.py"))


class TestHostBattery(unittest.TestCase):
    def test_reads_system_battery_and_ignores_peripheral(self):
        with tempfile.TemporaryDirectory() as tmp:
            sysfs = Path(tmp)
            # Peripheral mouse battery (must be ignored)
            mouse = sysfs / "hidpp_battery_0"
            mouse.mkdir()
            (mouse / "type").write_text("Battery\n")
            (mouse / "scope").write_text("Device\n")
            (mouse / "capacity").write_text("20\n")

            # System laptop battery + AC adapter
            bat = sysfs / "BAT1"
            bat.mkdir()
            (bat / "type").write_text("Battery\n")
            (bat / "present").write_text("1\n")
            (bat / "capacity").write_text("87\n")
            (bat / "status").write_text("Discharging\n")
            (bat / "voltage_now").write_text("16200000\n")
            (bat / "current_now").write_text("1850000\n")
            (bat / "charge_now").write_text("4500000\n")
            (bat / "cycle_count").write_text("14\n")

            ac = sysfs / "ACAD"
            ac.mkdir()
            (ac / "type").write_text("Mains\n")
            (ac / "online").write_text("0\n")

            rep = BATTERY["read_battery_report"](sysfs)
            self.assertIsNotNone(rep)
            self.assertEqual(rep["percent"], 87)
            self.assertEqual(rep["status"], 3)
            self.assertEqual(rep["plugged"], 0)
            self.assertEqual(rep["present"], 1)
            self.assertEqual(rep["voltage"], 16200)
            self.assertEqual(rep["current"], -1850)
            self.assertEqual(rep["charge"], 4500)
            self.assertEqual(rep["cycles"], 14)

            pkt = BATTERY["encode_report"](rep)
            self.assertEqual(len(pkt), 40)
            self.assertEqual(pkt[:4], b"IDBT")
            unpacked = struct.unpack("<I9i", pkt)
            self.assertEqual(unpacked[1], 87)
            self.assertEqual(unpacked[7], -1850)

    def test_no_battery_returns_none(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assertFalse(BATTERY["has_system_battery"](Path(tmp)))
            self.assertIsNone(BATTERY["read_battery_report"](Path(tmp)))


class TestHostBrightness(unittest.TestCase):
    def test_prefers_raw_backlight_and_clamps(self):
        with tempfile.TemporaryDirectory() as tmp:
            bl = Path(tmp)
            fw = bl / "acpi_video0"
            fw.mkdir()
            (fw / "type").write_text("firmware\n")
            (fw / "max_brightness").write_text("100\n")
            (fw / "brightness").write_text("50\n")

            raw = bl / "nvidia_wmi_ec_backlight"
            raw.mkdir()
            (raw / "type").write_text("raw\n")
            (raw / "max_brightness").write_text("200\n")
            (raw / "brightness").write_text("150\n")

            info = BRIGHTNESS["read_brightness"](bl)
            self.assertEqual(info, ("nvidia_wmi_ec_backlight", 150, 200, 75))
            self.assertEqual(BRIGHTNESS["clamp_raw_for_percent"](0, 200, min_percent=2), 4)
            self.assertEqual(BRIGHTNESS["clamp_raw_for_percent"](150, 200, min_percent=2), 200)


class TestSystemControlsParsers(unittest.TestCase):
    def test_nmcli_escaped_colons_and_dedup(self):
        raw_devs = (
            "eno1:ethernet:connected:Wired connection 1\n"
            "lo:loopback:connected (externally):lo\n"
            "wlan0:wifi:disconnected:\n"
        )
        devs = CONTROLS["parse_nmcli_devices"](raw_devs)
        self.assertEqual(devs["wifi_dev"], "wlan0")
        self.assertEqual(devs["wifi_state"], "disconnected")
        self.assertEqual(devs["eth_conn"], "Wired connection 1")

        raw_wifi = (
            " :Home\\:5G:54:WPA2:wlan0\n"
            " :Home\\:5G:78:WPA2:wlan0\n"
            "*:CafeGuest:42:--:wlan0\n"
            " : :90:WPA2:wlan0\n"
        )
        nets = CONTROLS["parse_nmcli_wifi_list"](raw_wifi)
        self.assertEqual(len(nets), 2)
        self.assertEqual(nets[0]["ssid"], "CafeGuest")
        self.assertTrue(nets[0]["in_use"])
        self.assertEqual(nets[0]["security"], "")
        self.assertEqual(nets[1]["ssid"], "Home:5G")
        self.assertEqual(nets[1]["signal"], 78)

    def test_wpctl_sinks_parser(self):
        sample = """\
Audio
 ├─ Devices:
 │      46. G435 Wireless Gaming Headset        [alsa]
 ├─ Sinks:
 │      58. G435 Wireless Gaming Headset Analog Stereo [vol: 0.40]
 │  *   60. Built-in Audio Analog Stereo        [vol: 0.70 MUTED]
 ├─ Sources:
 │  *   61. Built-in Audio Analog Stereo        [vol: 1.00]
 ├─ Filters:
 │      79. tux.playback.deadbeef               [Audio/Sink]
Video
 ├─ Sinks:
 │      99. Fake Video Sink                     [vol: 1.00]
"""
        sinks = CONTROLS["parse_wpctl_sinks"](sample)
        self.assertEqual(len(sinks), 2)
        self.assertEqual(sinks[0], {
            "id": 58,
            "name": "G435 Wireless Gaming Headset Analog Stereo",
            "default": False,
            "volume": 40,
            "muted": False,
        })
        self.assertEqual(sinks[1], {
            "id": 60,
            "name": "Built-in Audio Analog Stereo",
            "default": True,
            "volume": 70,
            "muted": True,
        })

    def test_png_icons_valid_for_tray_inc(self):
        for encoded in (
            CONTROLS["make_wifi_icon"](3, True, True),
            CONTROLS["make_wifi_icon"](0, False, False),
            CONTROLS["make_brightness_icon"](2),
            CONTROLS["make_audio_icon"](3, False),
            CONTROLS["make_audio_icon"](0, True),
        ):
            raw = base64.b64decode(encoded)
            self.assertEqual(raw[:16], b"\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR")
            w, h = struct.unpack(">II", raw[16:24])
            self.assertEqual((w, h), (36, 36))
            self.assertLessEqual(len(raw), 131072)


class TestSessionHotkeys(unittest.TestCase):
    def test_desktop_lua_contains_asus_hotkeys(self):
        lua = (ROOT / "session/desktop.lua").read_text()
        for sym in (
            "XF86AudioRaiseVolume",
            "XF86AudioLowerVolume",
            "XF86AudioMute",
            "XF86AudioMicMute",
            "XF86MonBrightnessUp",
            "XF86MonBrightnessDown",
            "XF86TouchpadToggle",
            "XF86KbdBrightnessUp",
            "XF86KbdBrightnessDown",
            "XF86Launch3",
            "XF86Launch4",
            "XF86Fn_F5",
        ):
            self.assertIn(sym, lua)
        self.assertNotIn("XF86Launch1", lua)

    def test_session_module_exposes_hotkey_handlers(self):
        mod = runpy.run_path(str(ROOT / "session/session.py"))
        for fn in (
            "adjust_brightness",
            "handle_volume",
            "handle_touchpad",
            "handle_kbd_backlight",
            "handle_asus",
            "is_asus_auto_brightness",
        ):
            self.assertIn(fn, mod)

    def test_liquid_glass_hud_renders_all_icons(self):
        import cairo
        hud = runpy.run_path(str(ROOT / "session/hud.py"))
        surface = cairo.ImageSurface(cairo.FORMAT_ARGB32, 64, 64)
        ctx = cairo.Context(surface)
        for icon in ("volume", "mic", "brightness", "touchpad", "kbd", "profile", "aura", "rog"):
            for muted in (False, True):
                hud["_draw_icon"](ctx, icon, 32.0, 32.0, 0.72, muted, hud["ACCENTS"]["blue"], 0.4, 0.5)
        self.assertTrue(hud["hud_socket_path"]({"XDG_RUNTIME_DIR": "/tmp"}).endswith("/tuxintosh-hud.sock"))


if __name__ == "__main__":
    unittest.main()
