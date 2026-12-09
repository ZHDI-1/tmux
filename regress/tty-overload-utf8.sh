#!/bin/sh

# A short client write must not leave an incomplete UTF-8 character when
# tmux coalesces updates under output pressure and redraws the screen.

PATH=/bin:/usr/bin:/usr/local/bin
export PATH
[ -z "$TEST_TMUX" ] && TEST_TMUX=../tmux
command -v python3 >/dev/null || exit 101

python3 -B - "$TEST_TMUX" <<'PY'
import fcntl
import os
from pathlib import Path
import pty
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time

tmux = str(Path(sys.argv[1]).resolve())
env = dict(os.environ, TERM="xterm-256color", LC_ALL="C.UTF-8")
env.pop("TMUX", None)
env.pop("TMUX_PANE", None)

with tempfile.TemporaryDirectory(prefix="tmux-utf8-") as temp:
    directory = Path(temp)
    env["HOME"] = temp
    config = directory / "conf"
    config.write_text("set -g status off\nset -g window-size manual\n")
    base = [tmux, "-S", str(directory / "s"), "-f", str(config)]
    app = """
import os, time, tty
from pathlib import Path
tty.setraw(0)
os.write(1,b'UTF8-READY\\r\\n')
for i in range(8):
    while not Path(str(i)).exists():
        time.sleep(.005)
    row=('ASCII ' + ' '*(i%4) + '\u65e5\u672c\u8a9e \u6c49\u5b57 e\u0301 \U0001f642 flag \U0001f1e8\U0001f1f3\\r\\n').encode()
    data = memoryview(row*6144)
    while data:
        data = data[os.write(1,data):]
    os.write(1,('UTF8-FINAL-%d' % i).encode())
time.sleep(10)
"""
    pid = master = None

    def command(*args, check=True):
        return subprocess.run(base + list(args), cwd=directory, env=env,
                              check=check, capture_output=True, timeout=5).stdout

    def read_until(marker, timeout):
        deadline = time.monotonic() + timeout
        received = bytearray()
        while marker not in received and time.monotonic() < deadline:
            if select.select([master], [], [], max(0, deadline-time.monotonic()))[0]:
                try:
                    received.extend(os.read(master, 65536))
                except OSError as error:
                    raise RuntimeError(f"PTY closed while waiting for {marker!r}: "
                                       f"{bytes(received[-256:])!r}") from error
        if marker not in received:
            raise RuntimeError(f"missing live marker {marker!r}")
        return received

    try:
        command("new-session", "-d", "-s", "bench", "-c", temp, "-x", "120", "-y", "40",
                "--", sys.executable, "-B", "-c", app)
        pid, master = pty.fork()
        if pid == 0:
            os.chdir(temp)
            fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 120, 0, 0))
            os.execve(tmux, base + ["attach-session", "-t", "bench"], env)
        stream = read_until(b"UTF8-READY", 5)
        for stage in range(8):
            (directory / str(stage)).touch()
            time.sleep(.16)
            stream.extend(read_until(f"UTF8-FINAL-{stage}".encode(), 5))
        stream.decode("utf-8")
        if int(command("list-clients", "-F", "#{client_discarded}")) == 0:
            raise RuntimeError("fixture did not reach output pressure")
    finally:
        command("kill-server", check=False)
        if master is not None:
            os.close(master)
            try:
                os.kill(pid, signal.SIGHUP)
            except ProcessLookupError:
                pass
            os.waitpid(pid, 0)
PY
