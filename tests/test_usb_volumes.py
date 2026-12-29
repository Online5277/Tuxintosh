import importlib.util
import json
import pathlib
import unittest
from unittest import mock

REPO = pathlib.Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("usb_volumes", REPO / "scripts/usb_volumes.py")
usb_volumes = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(usb_volumes)


class TestUsbVolumes(unittest.TestCase):
    def test_discover_usb_partitions_filters_internal_disks(self):
        sample = {
            "blockdevices": [
                {
                    "name": "nvme0n1",
                    "path": "/dev/nvme0n1",
                    "rm": False,
                    "hotplug": False,
                    "tran": "nvme",
                    "type": "disk",
                    "fstype": None,
                    "model": "WD PC SN5000S",
                    "children": [
                        {
                            "name": "nvme0n1p1",
                            "path": "/dev/nvme0n1p1",
                            "rm": False,
                            "hotplug": False,
                            "tran": None,
                            "type": "part",
                            "fstype": "vfat",
                            "label": "",
                            "uuid": "ABCD-1234",
                            "mountpoint": "/boot",
                        }
                    ],
                },
                {
                    "name": "sda",
                    "path": "/dev/sda",
                    "rm": True,
                    "hotplug": True,
                    "tran": "usb",
                    "type": "disk",
                    "fstype": None,
                    "model": "USB SanDisk 3.2Gen1",
                    "children": [
                        {
                            "name": "sda1",
                            "path": "/dev/sda1",
                            "rm": True,
                            "hotplug": True,
                            "tran": None,
                            "type": "part",
                            "fstype": "exfat",
                            "label": "",
                            "uuid": "7F7A-C416",
                            "mountpoint": None,
                        }
                    ],
                },
            ]
        }
        with mock.patch("os.access", return_value=True), \
             mock.patch("subprocess.check_output", return_value=json.dumps(sample)):
            found = usb_volumes.discover_usb_partitions()
        self.assertEqual(len(found), 1)
        self.assertEqual(found[0]["dev"], "/dev/sda1")
        self.assertEqual(found[0]["fstype"], "exfat")
        self.assertEqual(found[0]["model"], "USB SanDisk 3.2Gen1")
        self.assertEqual(found[0]["uuid"], "7F7A-C416")

    def test_safe_label_sanitizes_slashes_and_bundle_suffixes(self):
        self.assertEqual(usb_volumes._safe_label("My/USB:Drive", "fallback"), "My USB Drive")
        self.assertEqual(usb_volumes._safe_label("Sneaky.app", "USB SanDisk"), "USB SanDisk")
        self.assertEqual(usb_volumes._safe_label("", "7F7A-C416"), "7F7A-C416")


if __name__ == "__main__":
    unittest.main()
