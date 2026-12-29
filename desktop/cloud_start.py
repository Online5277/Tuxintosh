# SPDX-License-Identifier: GPL-3.0-or-later
"""Boot-scoped Intel GUI events. Caller holds the guest boot lock throughout."""

from contextlib import contextmanager
import ctypes
import hashlib
import os
import plistlib
from pathlib import Path
import runpy
import stat
import sys
import tempfile


_CACHE = "xpc/launchd.plist"
# Some Intel installations have a crashing per-user ctkd agent. It shadows
# the working system token-client endpoint, leaving TKTokenWatcher blocked
# during browser startup. Only opt in for affected packages. Both endpoints
# and the one-field change below were verified against these Intel jobs.
_CTK_AGENT = "LaunchAgents/com.apple.ctkd.plist"
_CTK_PINS = (
    "d07afc21263d668d0cfa061e75432e2f0b402b458dbb6726180f776c8b20679c",
    "e17138babeec07a04e2360b8aa0423f5e672d809bbe3e23617fba437f9efba09",
)
_CTK_DAEMON = "3287aeea495e41402728e86a1a60b5e1f4f8275316d6a26fecff6c0d16f30f3a"
# Baseline, verified patched output, original Apple disk file.
_PINS = {
    'xpc/launchd.plist': (
        '333454ce8da238922227d6cdc4347a28159dfda7eaa5812c0eac28ba8254e2e6',
        '151d360cde14e75502e29fc680c48372529507c0078a2185768d55cc81110b66',
        'ef428082d73a6c1174d13750d34dac504574b2acaf8c7339fd94f83d62637ce1',
    ),
    'LaunchAgents/com.apple.cdpd.plist': (
        '6c1a40bb4718d95e8913b3352e6ce384897ca06ee71f8addcba62c9a86da3f91',
        'de73629d1ce0e5224508b1bea34c69207d7694445f0eb485918968df88f716e0',
        'c5d94d6dab92034f65c3170557ab202c00d23a2c80d9c6295f0b79af1d377126',
    ),
    'LaunchAgents/com.apple.accountsd.plist': (
        '956b859b494a768acb63261fc479da62c8f195d6ee2d296fc0e465e34b9b490c',
        '2b0865a8ad0260dd215c0494eb368c2b4959085c28c151bff47f8fccc0df1f93',
        'ccb29d01a3baba26ca938016690eb5ab508d2c44ce8bedd84d6ef9b89b1f41fb',
    ),
    'LaunchAgents/com.apple.appleaccounttransparencyd.plist': (
        '8d378ab13204226a65d90029913d4c5374cbcdc3c2e36e6082c38338b53bceb8',
        'a1f7ea78730fd16c93e9b174920b890a04d4d11014624b478d7dcfcc04c83220',
        '8d02ddf0a2681945ca2a57fa25b37770d5aefa94909992c6387c04874a6f06ad',
    ),
    'LaunchAgents/com.apple.iCloudUserNotifications.plist': (
        'd3ec682fdc1ef6b8e45afdcd6719a9903f2ecd3ec255b8c576fc83dda196a2c6',
        '6c2a4866fd1ed1219b5902109a1f31a80678725bc50b8f3b22dc6bb3693c86e6',
        'dcce2394fb9359aa850e6e27db0fafd8fff15ab61490398dd5abe7668f8ee9ea',
    ),
    'LaunchAgents/com.apple.icloudwebd.plist': (
        '8b2bb79f0c026bd550d41166c37a7d9c8c47c0bcdd0812c4499c13f6ac60df48',
        'd4a2ad5e23b88aa7c79b614bcccbb18a67915ba94ab68b25c6f9dc974294a768',
        '777c57b71abaed180a6ac3f19eebfde7f6c7ad7fee8e62f7c986409f27afcd45',
    ),
    'LaunchAgents/com.apple.FileProvider.plist': (
        'decb10a9163ec42c7852205149aec4ac23754623423efd1b70a506d6e6696974',
        'f22c21d3602a1045497a4f0e6abef88505e6b99babd46a5c9b92db868ddad26e',
        'f83c9cac94a98a215a56e88d061466d84acb9d705caa57024cff523b197eaa1c',
    ),
}


def _check(condition, reason):
    if not condition:
        raise RuntimeError("Apple event overlay refused — " + reason)


def _digest(data):
    return hashlib.sha256(data).hexdigest()


def _read(path, expected, *, original=False):
    # Never follow links or block on a FIFO. Include metadata in the recovery
    # receipt so a later touch, replacement, chmod or xattr change is a conflict.
    with os.fdopen(os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK), 'rb') as f:
        fd = f.fileno()
        st = os.fstat(fd)
        # An immutable Apple source definition may have another hard link
        # in the firmware backup. It is read only and content-pinned. Swapped
        # paths and recovery receipts must retain a single unique inode.
        links = st.st_nlink == 1 or (original and st.st_nlink > 1 and not st.st_mode & 0o222)
        _check(stat.S_ISREG(st.st_mode) and links and
               st.st_uid == os.getuid() and not st.st_mode & 0o7022 and
               st.st_size <= 4 << 20, "unsafe " + path.name)
        data = f.read((4 << 20) + 1)
        attrs = {k: os.getxattr(fd, k) for k in sorted(os.listxattr(fd))}
        _check(_digest(data) == expected, "unrecognized " + path.name)
        _check(st.st_ctime_ns == os.fstat(fd).st_ctime_ns, "concurrent change")
    stamp = (st.st_dev, st.st_ino, st.st_uid, st.st_gid, st.st_mode, st.st_mtime_ns, attrs)
    return data, st, attrs, _digest(repr(stamp).encode())


def _move(src, dst):
    # Linux renameat2(RENAME_NOREPLACE) is essential on install and rollback.
    # A file created concurrently is never overwritten.
    fn = ctypes.CDLL(None, use_errno=True).renameat2
    if fn(-100, os.fsencode(src), -100, os.fsencode(dst), 1):
        err = ctypes.get_errno()
        raise OSError(err, os.strerror(err), dst.name)


def _sync(folder):
    fd = os.open(folder, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def _prefix(p):
    return ".tux-events-v1-" + p.name + "."


def _restore(path, pins, expected):
    # Backup names identify both original and staged inodes, timestamps and
    # attributes. Retain the backup if either file changed while the guest ran.
    found = list(path.parent.glob(_prefix(path) + "*"))
    if expected:
        _check(found == [expected] and os.path.lexists(path), "active files changed")
    if not found:
        return
    _check(len(found) == 1, "ambiguous backup")
    backup = found[0]
    stamps = backup.name[len(_prefix(path)):].split(".")
    _check(len(stamps) == 2 and all(len(s) == 64 and set(s) <= set("0123456789abcdef") for s in stamps), "invalid backup")
    _check(_read(backup, pins[0])[3] == stamps[0], "backup changed")
    parked = backup.with_name(".retired-" + stamps[1])
    if os.path.lexists(path):
        _check(_read(path, pins[1])[3] == stamps[1], "guest file changed")
        _move(path, parked)
        try:
            _check(_read(parked, pins[1])[3] == stamps[1], "guest file changed during restore")
        except BaseException:
            _move(parked, path)
            raise
    _move(backup, path)
    _sync(path.parent)
    if os.path.lexists(parked) and _read(parked, pins[1])[3] == stamps[1]:
        parked.unlink()


def _secure(lib):
    for path in (lib, lib / "xpc", lib / "LaunchAgents"):
        st = path.lstat()
        _check(path.resolve(strict=True) == path and stat.S_ISDIR(st.st_mode) and
               st.st_uid == os.getuid() and not st.st_mode & 0o022, "unsafe directory")


def _recover(library, expected=None):
    errors = []
    try:
        _secure(library)
    except OSError as exc:
        raise RuntimeError("Apple event recovery directory conflict.") from exc
    for key, pins in _PINS.items():
        try:
            _restore(library / key, pins, (expected or {}).get(key))
        except Exception as exc:
            errors.append(exc)
    if errors:
        raise RuntimeError("Apple event recovery conflict. Originals retained.") from errors[0]


def _stage(path, pins, before, data):
    _, st, attrs, old = before
    fd, tmp = tempfile.mkstemp(dir=path.parent, prefix=".tux-event-tmp-")
    staged = Path(tmp)
    created = os.fstat(fd).st_ino
    try:
        with os.fdopen(fd, 'wb') as f:
            f.write(data)
            f.flush()
            if os.fstat(fd).st_gid != st.st_gid:
                os.fchown(fd, -1, st.st_gid)
            for key, value in attrs.items():
                os.setxattr(fd, key, value)
            os.fchmod(fd, stat.S_IMODE(st.st_mode))
            os.fsync(fd)
        _, newst, newattrs, new = _read(staged, pins[1])
        _check(st.st_mode == newst.st_mode and st.st_gid == newst.st_gid and
               newattrs == attrs, "cannot preserve metadata")
        backup = path.with_name(_prefix(path) + old + "." + new)
        _check(_read(path, pins[0])[3] == old, "original changed")
        _move(path, backup)
        try:
            _check(_read(backup, pins[0])[3] == old, "original replaced")
        except BaseException:
            _move(backup, path)
            raise
        _sync(path.parent)
        _move(staged, path)
        staged = None
        _sync(path.parent)
        _check(_read(path, pins[1])[3] == new, "active file changed")
        return backup
    finally:
        if staged is not None and os.path.lexists(staged) and staged.lstat().st_ino == created:
            staged.unlink()


def _prepare(lib):
    st = (lib / "LaunchAgents.orig").lstat()
    _check(stat.S_ISDIR(st.st_mode) and st.st_uid == os.getuid() and
           not st.st_mode & 0o022, "unsafe original agent directory")
    helpers = runpy.run_path(str(Path(__file__).with_name("cloud_events.py")))
    current = {k: _read(lib / k, pins[0]) for k, pins in _PINS.items()}
    cache, original = current[_CACHE][0], _read(lib / (_CACHE + ".orig"), _PINS[_CACHE][2])[0]
    disk = {Path(k).name: v[0] for k, v in current.items() if k != _CACHE}
    stock = {Path(k).name: _read(lib / "LaunchAgents.orig" / Path(k).name, v[2], original=True)[0]
             for k, v in _PINS.items() if k != _CACHE}
    agents = helpers["build_agents"](cache, original, disk, stock)
    replacements = {"LaunchAgents/" + k: v for k, v in agents.items()}
    replacements[_CACHE] = helpers["build"](cache, original)
    _check(replacements.keys() == _PINS.keys() and
           all(_digest(v) == _PINS[k][1] for k, v in replacements.items()), "unexpected output")
    return current, replacements


def _system_ctkd_enabled():
    mode = os.environ.get("TUX_CTK_MODE")
    if mode is not None:
        return mode == "system"
    config = Path(__file__).with_name("ctkd-mode")
    try:
        _read(config, _digest(b"system\n"))
    except (OSError, RuntimeError):
        return False
    return True


@contextmanager
def _token_service(lib):
    path = lib / _CTK_AGENT
    # Finish any interrupted restore even if the user has since opted out.
    _restore(path, _CTK_PINS, None)
    if not _system_ctkd_enabled():
        yield False
        return
    try:
        daemon = lib / "LaunchDaemons/com.apple.ctkd.plist"
        _check(daemon.resolve(strict=True) == daemon, "unexpected service path")
        _read(daemon, _CTK_DAEMON, original=True)
        cache = plistlib.loads(_read(lib / _CACHE, _PINS[_CACHE][0])[0])
        system = cache["LaunchDaemons"]["/System/Library/LaunchDaemons/com.apple.ctkd.plist"]
        _check(not system.get("Disabled") and
               system["MachServices"].get("com.apple.ctkd.token-client") is True,
               "system token service unavailable")
        current = _read(path, _CTK_PINS[0])
        job = plistlib.loads(current[0])
        job["Disabled"] = True
        data = plistlib.dumps(job, fmt=plistlib.FMT_BINARY, sort_keys=False)
        _check(_digest(data) == _CTK_PINS[1], "unexpected token agent output")
        backup = _stage(path, _CTK_PINS, current, data)
    except (OSError, RuntimeError, KeyError, ValueError) as exc:
        _restore(path, _CTK_PINS, None)
        print(f"Token service fallback skipped ({exc}).", file=sys.stderr)
        yield False
        return
    try:
        yield True
    finally:
        _restore(path, _CTK_PINS, backup)


@contextmanager
def selected_events(root):
    """Use only inside the caller's exclusive boot lock, with the guest stopped."""
    lib = Path(root).absolute() / "System/Library"
    try:
        _secure(lib)
    except (OSError, RuntimeError):
        print("Apple events skipped. No direct launch directories.", file=sys.stderr)
        yield False
        return
    _recover(lib)
    with _token_service(lib), _selected_events(lib) as active:
        yield active


@contextmanager
def _selected_events(lib):
    expected = {}
    try:
        current, replacements = _prepare(lib)
        for key, data in replacements.items():
            expected[key] = _stage(lib / key, _PINS[key], current[key], data)
        del data, current, replacements
    except BaseException as exc:
        _recover(lib, expected)
        if not isinstance(exc, Exception):
            raise
        print("Apple events skipped. Original launch files retained.", file=sys.stderr)
        yield False
        return
    try:
        yield True
    finally:
        _recover(lib, expected)
