#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""Auto-mount removable USB filesystems via udisks2 and bridge them into macOS /Volumes."""
import contextlib
import json
import os
from pathlib import Path
import re
import select
import stat
import subprocess
import sys
import time

MOUNTABLE_FS = frozenset({
    "exfat", "vfat", "fat32", "msdos", "ntfs", "ntfs3",
    "ext4", "ext3", "ext2", "btrfs", "xfs", "hfsplus", "hfs", "apfs", "iso9660", "udf",
})
UDISKSCTL = "/usr/bin/udisksctl"
LSBLK = "/usr/bin/lsblk"
FUSERMOUNT3 = "/usr/bin/fusermount3"


def _safe_label(raw, fallback):
    label = re.sub(r'[/:\\\x00-\x1f\x7f]+', ' ', (raw or '').strip()).strip('. ')
    if not label or label.endswith(('.app', '.pkg')) or len(os.fsencode(label)) > 96:
        label = re.sub(r'[/:\\\x00-\x1f\x7f]+', ' ', (fallback or '').strip()).strip('. ')
    return label or "USB Drive"


def _is_truthy(val):
    if isinstance(val, bool):
        return val
    if isinstance(val, (int, float)):
        return val != 0
    if isinstance(val, str):
        return val.strip().lower() in ("1", "true", "yes")
    return False


def discover_usb_partitions():
    """Return list of removable/USB filesystem partitions via lsblk."""
    if not os.access(LSBLK, os.X_OK):
        return []
    try:
        out = subprocess.check_output(
            [LSBLK, "-J", "-b", "-o",
             "NAME,PATH,RM,HOTPLUG,TRAN,TYPE,FSTYPE,LABEL,UUID,MOUNTPOINT,MODEL"],
            stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=3, text=True,
        )
        data = json.loads(out)
    except (OSError, ValueError, subprocess.SubprocessError):
        return []

    found = []

    def walk(node, parent_removable=False, parent_model="", parent_tran=""):
        tran = (node.get("tran") or parent_tran or "").lower()
        rm = _is_truthy(node.get("rm")) or _is_truthy(node.get("hotplug")) or tran == "usb"
        is_removable = rm or parent_removable
        model = (node.get("model") or parent_model or "").strip()
        children = node.get("children") or []
        fstype = (node.get("fstype") or "").lower()
        dev_path = node.get("path") or ""
        node_type = (node.get("type") or "").lower()
        if (is_removable and fstype in MOUNTABLE_FS and dev_path.startswith("/dev/")
                and node_type in ("part", "disk") and not children):
            found.append({
                "dev": dev_path,
                "name": node.get("name") or Path(dev_path).name,
                "fstype": fstype,
                "label": (node.get("label") or "").strip(),
                "uuid": (node.get("uuid") or "").strip(),
                "model": model,
                "mountpoint": (node.get("mountpoint") or "").strip(),
            })
        for child in children:
            walk(child, is_removable, model, tran)

    for top in data.get("blockdevices", []):
        walk(top)
    return found


def udisks_mount(dev):
    if not os.access(UDISKSCTL, os.X_OK):
        return None
    try:
        proc = subprocess.run(
            [UDISKSCTL, "mount", "--no-user-interaction", "-b", dev],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            timeout=15, text=True,
        )
        if proc.returncode == 0:
            m = re.search(r"\bat\s+(/\S.*?)[\.\s]*$", proc.stdout.strip())
            return m.group(1) if m else ""
    except (OSError, subprocess.SubprocessError):
        pass
    return None


def udisks_unmount(dev, force=False):
    if not os.access(UDISKSCTL, os.X_OK):
        return False
    args = [UDISKSCTL, "unmount", "--no-user-interaction", "-b", dev]
    if force:
        args.append("--force")
    try:
        r = subprocess.run(
            args, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL, timeout=10,
        )
        return r.returncode == 0
    except (OSError, subprocess.SubprocessError):
        return False


class UsbVolumes:
    """Auto-mount removable USB partitions and bridge them into guest /Volumes."""

    def __init__(self, root, volume_bin):
        self.root = Path(root).resolve(strict=True)
        self.vols = self.root / "Volumes"
        self.desktop = self.root / "Users" / "darwin" / "Desktop"
        self.volume_bin = Path(volume_bin)
        self.live = {}       # key=(dev, uuid) -> dict
        self.ejected = set() # set of (dev, uuid) keys ejected by user while still plugged
        self.failed = {}     # key -> retry_after monotonic timestamp
        self.next_tag = 800001
        self.last_scan = 0.0
        self._pruned_stale = False

    def _create_desktop_link(self, vol_name):
        if not self.desktop.is_dir():
            return None
        target = f"/Volumes/{vol_name}"
        candidates = [vol_name, f"{vol_name} (USB)"] + [
            f"{vol_name} (USB {idx})" for idx in range(2, 20)
        ]
        for cand in candidates:
            link = self.desktop / cand
            try:
                if link.is_symlink():
                    if os.readlink(link) == target:
                        return link
                    continue
                if link.exists():
                    continue
                os.symlink(target, link)
                return link
            except OSError:
                continue
        return None

    @staticmethod
    def _remove_desktop_link(link, target_mount):
        if not link:
            return
        with contextlib.suppress(OSError):
            if link.is_symlink() and os.readlink(link) == target_mount:
                link.unlink()

    def _prune_stale_desktop_links(self):
        if self._pruned_stale or not self.desktop.is_dir():
            return
        self._pruned_stale = True
        live_mounts = {item["mount"] for item in self.live.values()}
        with contextlib.suppress(OSError):
            for entry in self.desktop.iterdir():
                if not entry.is_symlink():
                    continue
                try:
                    target = os.readlink(entry)
                except OSError:
                    continue
                if not target.startswith("/Volumes/") or target in live_mounts:
                    continue
                host_target = self.root / target.lstrip("/")
                if not host_target.exists():
                    with contextlib.suppress(OSError):
                        entry.unlink()

    def available(self):
        return (self.volume_bin.is_file() and os.access(self.volume_bin, os.X_OK)
                and os.access(FUSERMOUNT3, os.X_OK) and os.access("/dev/fuse", os.R_OK | os.W_OK))

    @staticmethod
    def _mount_active(path, tag):
        escaped = (str(path).replace("\\", "\\134").replace(" ", "\\040")
                   .replace("\t", "\\011").replace("\n", "\\012")).encode()
        needle = f"fuse.apfelusb apfelusb-{tag} ".encode()
        try:
            with open("/proc/self/mountinfo", "rb") as f:
                for line in f:
                    left, sep, right = line.partition(b" - ")
                    if not sep:
                        continue
                    fields = left.split()
                    if len(fields) >= 5 and fields[4] == escaped and right.startswith(needle):
                        return True
        except OSError:
            pass
        return False

    @staticmethod
    def _stop_worker(worker):
        if worker.poll() is None:
            worker.terminate()
            try:
                worker.wait(timeout=1.5)
            except subprocess.TimeoutExpired:
                worker.kill()
                worker.wait(timeout=1.5)
        with contextlib.suppress(OSError):
            if worker.stdout:
                worker.stdout.close()

    def _teardown_bridge(self, item, lazy=False):
        point = item["path"]
        tag = item["tag"]
        for pause in ((0,) if lazy else (0, 0.05, 0.15)):
            if pause:
                time.sleep(pause)
            if not self._mount_active(point, tag):
                break
            subprocess.run(
                [FUSERMOUNT3, "-uz" if lazy else "-u", "--", str(point)],
                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                env={"PATH": "/usr/bin:/bin"}, timeout=4,
            )
        if not lazy and self._mount_active(point, tag):
            return False
        self._stop_worker(item["worker"])
        self._remove_desktop_link(item.get("desktop_link"), item.get("mount"))
        with contextlib.suppress(OSError):
            if point.exists() and not self._mount_active(point, tag):
                point.rmdir()
        return True

    def _bridge(self, key, info, host_mount):
        if not self.available():
            return
        self.vols.mkdir(mode=0o755, exist_ok=True)
        base_name = _safe_label(info["label"], info["model"] or info["uuid"] or info["name"])
        point = None
        for idx in range(50):
            cand = base_name if idx == 0 else f"{base_name} {idx + 1}"
            target = self.vols / cand
            try:
                target.mkdir(mode=0o755)
                point = target
                break
            except FileExistsError:
                continue
            except OSError:
                return
        if point is None:
            return
        self.next_tag += 1
        tag = self.next_tag
        worker = None
        try:
            worker = subprocess.Popen(
                [str(self.volume_bin), "usb",
                 "--source", host_mount,
                 "--mount", str(point),
                 "--tag", str(tag)],
                stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                bufsize=0,
            )
            ready = (select.select([worker.stdout], [], [], 5.0)[0]
                     and worker.stdout.readline(64) == b"READY\n"
                     and self._mount_active(point, tag))
            if not ready:
                raise RuntimeError("usb bridge not ready")
            desktop_link = self._create_desktop_link(point.name)
            item = {
                "key": key,
                "dev": info["dev"],
                "host_mount": host_mount,
                "tag": tag,
                "guest_dev": f"/dev/disk{tag}",
                "mount": f"/Volumes/{point.name}",
                "path": point,
                "desktop_link": desktop_link,
                "worker": worker,
            }
            self.live[key] = item
            print(f"Apfelkern USB volume mounted: {info['dev']} -> {item['mount']} ({host_mount})",
                  flush=True)
        except Exception:
            if worker is not None:
                self._stop_worker(worker)
            if self._mount_active(point, tag):
                subprocess.run([FUSERMOUNT3, "-uz", "--", str(point)],
                               stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL, timeout=4)
            with contextlib.suppress(OSError):
                point.rmdir()
            self.failed[key] = time.monotonic() + 10.0

    def sync(self, force=False):
        now = time.monotonic()
        if not force and now - self.last_scan < 1.2:
            return
        self.last_scan = now
        self._prune_stale_desktop_links()
        parts = discover_usb_partitions()
        present = {}
        for info in parts:
            key = (info["dev"], info["uuid"])
            present[key] = info

        # Clear ejected/failed memory once a drive is physically unplugged.
        self.ejected &= set(present.keys())
        for k in list(self.failed):
            if k not in present:
                self.failed.pop(k, None)

        # Clean up bridges whose physical device or host mount vanished, or worker died.
        for key, item in list(self.live.items()):
            info = present.get(key)
            gone = (info is None
                    or not info["mountpoint"]
                    or info["mountpoint"] != item["host_mount"]
                    or item["worker"].poll() is not None
                    or not self._mount_active(item["path"], item["tag"]))
            if gone:
                self._teardown_bridge(item, lazy=True)
                self.live.pop(key, None)
                print(f"Apfelkern USB volume detached: {item['mount']}", flush=True)

        # Auto-mount and bridge newly plugged or already-mounted USB drives.
        for key, info in present.items():
            if key in self.live or key in self.ejected:
                continue
            if now < self.failed.get(key, 0.0):
                continue
            host_mount = info["mountpoint"]
            if not host_mount:
                mounted_at = udisks_mount(info["dev"])
                if mounted_at is None:
                    self.failed[key] = now + 8.0
                    continue
                if mounted_at:
                    host_mount = mounted_at
                else:
                    # Re-query lsblk to get the exact mountpoint udisks2 chose.
                    refreshed = {
                        (p["dev"], p["uuid"]): p for p in discover_usb_partitions()
                    }.get(key)
                    host_mount = refreshed["mountpoint"] if refreshed else ""
            if host_mount and os.path.isdir(host_mount):
                self._bridge(key, info, host_mount)

    def owns_target(self, target):
        clean = target.rstrip("/")
        return any(clean in (i["mount"], i["guest_dev"]) for i in self.live.values())

    def detach(self, target, force=False):
        clean = target.rstrip("/")
        item = next((i for i in self.live.values() if clean in (i["mount"], i["guest_dev"])), None)
        if item is None:
            return None
        if not self._teardown_bridge(item, lazy=force):
            return False
        self.live.pop(item["key"], None)
        self.ejected.add(item["key"])
        udisks_unmount(item["dev"], force=force)
        print(f"Apfelkern USB volume ejected: {item['dev']} ({item['mount']})", flush=True)
        return {"dev-entry": item["guest_dev"]}

    def close(self):
        for key, item in list(self.live.items()):
            self._teardown_bridge(item, lazy=True)
            self.live.pop(key, None)
