# SPDX-License-Identifier: GPL-3.0-or-later
"""An app maps before binding the mouse, then releases and rebinds it."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time


with tempfile.TemporaryDirectory(prefix="pointer-check-") as tmp:
    base = Path(tmp)
    env = dict(HOME=tmp, PATH=os.environ["PATH"], XDG_RUNTIME_DIR=tmp, TUX_SESSION_DIR=tmp,
               APFELKERN_SHM_ONLY="1", QT_QPA_PLATFORM="offscreen")
    server = subprocess.Popen([sys.argv[1], tmp], env=env)
    client = None

    def wait(check):
        deadline = time.monotonic() + 3
        while not check():
            assert server.poll() is None, ("compositor stopped", server.returncode)
            assert not client or client.poll() is None
            if time.monotonic() > deadline:
                raise TimeoutError("display did not acknowledge event")
            time.sleep(.01)

    def step(cmd):
        client.stdin.write(cmd.encode())
        wait(lambda: json.loads(window.read_bytes())["title"] == cmd)

    try:
        wait(lambda: (base / "apfelkern-0").is_socket())
        client = subprocess.Popen([sys.argv[2], "pointer-lifecycle"], env=env,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
        window = base / "win-1.json"
        wait(window.exists)
        cursor = base / "cursor.json"
        with (base / "input/events").open("wb", buffering=0) as fifo:
            click = b"1 move 18 20\n1 button 272 1 18 20\n1 button 272 0 18 20\n1 scroll 0 1 18 20\n"
            fifo.write(b"1 focus 1\n" + click)
            time.sleep(.12)
            for cmd in ("a", "b"):
                step(cmd)
                fifo.write(click)
                time.sleep(.12)
                step("t")
                if cmd == "a":
                    step("h")
                    wait(cursor.exists)
                    assert json.loads(cursor.read_bytes())["mode"] == "hidden"
                    step("r")
                    wait(lambda: not cursor.exists())
                    fifo.write(click + b"1 leave\n1 move 19 20\n")
                    time.sleep(.12)
                else:
                    step("s")  # Old enter serial from the released binding.
                    step("t")  # Let the next display tick publish any stale hide.
                    assert not cursor.exists(), "a stale client hid the pointer"
            # An ungrabbed popup is visible when the parent is clicked.
            # Touching the owner outside the popup must still deliver a pair.
            step("p")
            wait((base / "win-2.json").exists)
            fifo.write(b"1 button 272 1 130 80\n1 button 272 0 130 80\n")
            time.sleep(.12)
            step("t")
            step("h")
            wait(cursor.exists)
        output = client.communicate(b"q", timeout=3)[0].decode().splitlines()
        assert not client.returncode and server.poll() is None, output
        assert output.count("enter") >= 2 and output.count("frame") >= 6, output
        assert [x for x in output if x.startswith("button")] == ["button 272 1", "button 272 0"] * 3, output
        assert output.count("axis 0 -10.000") == 2, output
        client = None
        wait(lambda: not cursor.exists())
        print("PASS cursor restoration on pointer release and client exit, stale hide rejected")
        print("PASS clicks and scrolling after delayed mouse binding, release, rebind and popups")
    finally:
        for p in (client, server):
            if p and p.poll() is None:
                p.terminate()
                p.wait(timeout=3)
