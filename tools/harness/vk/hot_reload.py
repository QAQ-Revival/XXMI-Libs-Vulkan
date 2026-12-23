"""python hot_reload.py <d3d11.dll> from Git Bash, with the built Vulkan harness.

Alternate two sets of DDS files during frame generation. Send ordinary reloads
to the harness through its Desktop channel and check the actual completion
events, the final picture and the automatic texture policy.
"""
import ctypes
import msvcrt
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import time


HERE = Path(__file__).resolve().parent
KERNEL = ctypes.WinDLL("kernel32", use_last_error=True)


def connect(proc):
    deadline = time.monotonic() + 6
    while proc.poll() is None and time.monotonic() < deadline:
        try:
            pipe = open(r"\\.\pipe\nahida-migoto-" + str(proc.pid), "r+b", buffering=0)
        except OSError:
            time.sleep(0.05)
            continue
        pid = ctypes.c_uint32()
        handle = ctypes.c_void_p(msvcrt.get_osfhandle(pipe.fileno()))
        if KERNEL.GetNamedPipeServerProcessId(handle, ctypes.byref(pid)) and pid.value == proc.pid:
            return pipe
        pipe.close()
        raise RuntimeError("The pipe does not belong to this harness")
    raise TimeoutError("No harness Desktop channel")


def send(pipe, kind, request, payload):
    pipe.write(struct.pack("<IHHI", len(payload) + 8, kind, 0, request) + payload)


def receive(pipe, kind, request):
    deadline = time.monotonic() + 4
    handle = ctypes.c_void_p(msvcrt.get_osfhandle(pipe.fileno()))

    def read(size):
        data = bytearray()
        while len(data) < size:
            if time.monotonic() >= deadline:
                raise TimeoutError(f"No reply for message {kind:#x}")
            count = ctypes.c_uint32()
            if not KERNEL.PeekNamedPipe(handle, None, 0, None, ctypes.byref(count), None):
                raise ctypes.WinError(ctypes.get_last_error())
            if count.value:
                data.extend(pipe.read(min(size - len(data), count.value)))
            else:
                time.sleep(0.005)
        return data

    while True:
        length, received, flags, seq = struct.unpack("<IHHI", read(12))
        assert 8 <= length <= 4194300 and not flags
        payload = read(length - 8)
        if received == 0xff:
            raise RuntimeError(f"Desktop error {payload!r}")
        if (received, seq) == (kind, request) and (kind != 0x20 or payload[:2] == b"\x01\x00"):
            return payload


def check(root, dll):
    subprocess.run(["bash", "setup.sh", root.name, dll.as_posix(), "Desktop.channel=1"], cwd=HERE, check=True)
    subprocess.run([sys.executable, HERE / "make_churn.py", root / "Mods"], check=True)
    source = (HERE / "case/tests/churn_textures.ini").read_text(encoding="utf-8")

    def install(group):
        text = re.sub(r"churn_[ab]", "churn_" + group, source)
        (root / "Mods/test.ini").write_text(text, encoding="utf-8")

    install("a")
    args = [root / "harness.exe", "--frames", "320", "--min-seconds", "12",
            "--pool", "--generated", "2", "--overlay", "--submits", "3"]
    with (root / "output.log").open("w") as log, subprocess.Popen(
            args, cwd=root, stdout=log, stderr=subprocess.STDOUT) as proc:
        try:
            with connect(proc) as pipe:
                send(pipe, 1, 1, struct.pack("<H4sHH", 4, b"test", 1, 1))
                hello = receive(pipe, 2, 1)
                assert struct.unpack_from("<Q", hello, len(hello) - 8)[0] & (1 << 6)
                time.sleep(1)
                for request, group in enumerate("babab", 2):
                    install(group)
                    send(pipe, 0x60, request, b"\0")
                    receive(pipe, 0x61, request)
                    _, frame = struct.unpack("<HQ", receive(pipe, 0x20, 0))
                    print(f"Reloaded {group} at frame {frame}")
                    time.sleep(1.25)
            if proc.wait(timeout=25):
                raise RuntimeError("Harness failed")
        finally:
            if proc.poll() is None:
                proc.terminate()

    out = (root / "output.log").read_text(errors="replace")
    events = (root / "vk_events.txt").read_text(errors="replace")
    perf = (root / "vk_perf.txt").read_text(errors="replace")
    # The first is of the start
    assert events.count("The configuration was read in") == 6 and "***" not in events, events
    assert "middle: 90 75 50 255" in out and "corner: 90 75 50 255" in out, out[-500:]
    assert len(re.findall(r"8 pending retirement", events)) >= 5, events
    if "vendor 0x10de" in events:
        assert "pooled Vulkan copies (automatic" in events, events
        assert re.search(r"0 textures \(0 MB\) read by the game", perf)
        assert not re.search(r"\([1-9]\d* MB of that the memory of textures", perf)
    print("PASS five hot reloads with generated frames")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(dir=HERE, prefix="reload-") as folder:
        check(Path(folder), Path(sys.argv[1]).resolve(strict=True))
