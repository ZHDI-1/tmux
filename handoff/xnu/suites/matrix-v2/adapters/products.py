"""Product adapters. Control calls complete before ordinary TTY input is timed."""
import getpass
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import time

from harness.tty import Client
from instrumentation.proc import stop_owned

BASE = Path(__file__).resolve().parents[1]
PROGRAM = BASE / "workloads/program.py"


class UnsupportedTopology(RuntimeError):
    pass


def isolated(root):
    for d in ("home","cfg","data","cache","runtime","tmp"):
        (root/d).mkdir(mode=0o700)
    user=getpass.getuser()
    return dict(HOME=str(root/"home"),XDG_CONFIG_HOME=str(root/"cfg"),
        XDG_DATA_HOME=str(root/"data"),XDG_CACHE_HOME=str(root/"cache"),
        XDG_STATE_HOME=str(root/"data"),XDG_RUNTIME_DIR=str(root/"runtime"),
        TMPDIR=str(root/"tmp"),TMUX_TMPDIR=str(root/"tmp"),SHELL="/bin/sh",
        LANG="C.UTF-8",LC_ALL="C.UTF-8",TERM="xterm-256color",
        PATH="/usr/bin:/bin",USER=user,LOGNAME=user,
        IO256_BENCH_ROOT=str(root))


class Adapter:
    def __init__(self, product, binary, root, output, token, cols, rows, history, workers):
        self.product=product
        self.binary=str(binary)
        self.root,self.output,self.token=root,output,token
        self.cols,self.rows,self.history=cols,rows,history
        self.env=isolated(root)
        for variable in ("ASAN_OPTIONS","LSAN_OPTIONS","TSAN_OPTIONS","UBSAN_OPTIONS"):
            if variable in os.environ:
                self.env[variable]=os.environ[variable]
        self.workers=workers
        self.client=None
        self.cleanup=None
        self.calls=(output/"adapter.jsonl").open("w",buffering=1)

    def app(self,role):
        return [sys.executable,"-B",str(PROGRAM),str(self.root),str(role),self.token]

    def run(self,*args,check=True,log_output=True):
        command=[str(x) for x in args]
        try:
            r=subprocess.run(command,cwd=self.root,env=self.env,capture_output=True,timeout=15)
        except subprocess.TimeoutExpired as error:
            self.calls.write(json.dumps(dict(command=command,error="15-second control timeout"))+"\n")
            raise TimeoutError(f"{self.product} control timed out: {command}") from error
        logged=dict(command=command,code=r.returncode,stderr=r.stderr.decode(errors="replace"))
        if log_output:
            logged["stdout"]=r.stdout.decode(errors="replace")
        else:
            logged["stdout_bytes"]=len(r.stdout)
        self.calls.write(json.dumps(logged)+"\n")
        if check and r.returncode:
            raise RuntimeError((command,r.returncode,r.stderr[-2000:]))
        return r.stdout

    def attach(self,args,cols=None,rows=None,output=None):
        client=Client([str(x) for x in args],self.env,str(self.root),output or self.output,
                      cols or self.cols,rows or self.rows,self.token)
        return client

    def open(self,streams,role="fg",visible=False):
        method=getattr(self,"start_"+self.product)
        if visible:
            if self.product!="tmux" or streams!=1:
                raise UnsupportedTopology("visible split adapter requires one background pane and tmux")
            method(streams,role,visible=True)
        else:
            method(streams,role)
        self.client.wait(lambda s: b"READY-"+self.token.encode() in s,12)
        return self.client

    def start_direct(self,streams,role):
        if streams:
            raise ValueError("Direct PTY baseline is a single terminal")
        self.client=self.attach(self.app(role))

    def start_tmux(self,streams,role,visible=False):
        config=self.root/"tmux.conf"
        config.write_text(f"""set -g status off
set -g history-limit {self.history}
set -g default-shell /bin/sh
set -g window-size manual
setw -g automatic-rename off
setw -g mode-keys vi
""")
        self.env["TMUX_PANE_WORKERS"]=str(self.workers)
        base=[self.binary,"-S",str(self.root/"tm"),"-f",str(config)]
        self.base=base
        self.cleanup=base+["kill-server"]
        self.reconnect=base+["attach","-t","bench"]
        outer_rows=2*self.rows+1 if visible else self.rows
        self.run(*base,"new","-d","-s","bench","-n","fore","-x",self.cols,"-y",outer_rows,
                 "--",*self.app(role))
        for pane in range(streams):
            if visible:
                self.run(*base,"split-window","-d","-v","-t","bench:fore","-l",self.rows,
                         "--",*self.app("freshness"))
            else:
                self.run(*base,"new-window","-d","-t","bench","-n",f"bg{pane}",
                         "--",*self.app(pane))
        self.client=self.attach(self.reconnect,rows=outer_rows)

    def start_zellij(self,streams,role):
        self.env["ZELLIJ_SOCKET_DIR"]=str(self.root/"zs")
        Path(self.env["ZELLIJ_SOCKET_DIR"]).mkdir(mode=0o700)
        layout=self.root/"layout.kdl"
        config=self.root/"config.kdl"
        config.write_text(f"""pane_frames false
session_name "bench"
session_serialization false
show_setup_screen false
show_startup_tips false
show_release_notes false
default_layout "{layout}"
scroll_buffer_size {self.history}
""")
        layout.write_text("layout { pane; }\n")
        base=[self.binary,"--config",str(config)]
        self.base=base
        self.cleanup=base+["delete-session","bench","--force"]
        self.reconnect=base+["attach","bench"]
        self.client=self.attach(base+["--layout",str(layout),"attach","--create","bench",
                                      "--",*self.app(role)],self.cols,self.rows+2)
        self.client.wait(lambda s: b"READY-"+self.token.encode() in s or
                         b"Don't Show Again" in s,12)
        if b"Don't Show Again" in self.client.published:
            self.client.send(b"\x03")
        self.client.wait(lambda s: b"READY-"+self.token.encode() in s,12)
        for pane in range(streams):
            self.run(*base,"--session","bench","action","new-tab","--name",f"bg{pane}",
                     "--no-focus","--",*self.app(pane))

    def start_herdr(self,streams,role):
        path=self.root/"cfg"/"herdr"
        path.mkdir()
        shell=self.root/"herdr-shell"
        shell.write_text("#!/bin/sh\nexec "+
            shlex.join([sys.executable,"-B",str(PROGRAM),str(self.root)])+
            ' "${BENCH_ROLE:-'+role+'}" '+shlex.quote(self.token)+"\n")
        shell.chmod(0o700)
        (path/"config.toml").write_text(f"""onboarding = false
[terminal]
default_shell = "{shell}"
shell_mode = "non_login"
[ui]
sidebar_start_collapsed = true
sidebar_collapsed_mode = "hidden"
hide_tab_bar_when_single_tab = false
[advanced]
scrollback_limit_bytes = {max(1000000,self.history*256)}
""")
        base=[self.binary,"--session","bench"]
        self.base=base
        self.cleanup=base+["server","stop"]
        self.reconnect=base
        self.client=self.attach(base,self.cols+1,self.rows+1)
        self.client.wait(lambda s: b"READY-"+self.token.encode() in s,12)
        for pane in range(streams):
            self.run(*base,"tab","create","--label",f"bg{pane}",
                     "--env",f"BENCH_ROLE={pane}","--no-focus")

    def start_tuios(self,streams,role):
        if streams>8:
            raise UnsupportedTopology("this build exposes nine workspaces for the one-pane-per-workspace fixture")
        switch=["--server","bench"]
        chrome=["--dockbar-position","hidden","--border-style","hidden",
                "--window-title-position","hidden","--no-animations"]
        self.base=[self.binary,*switch]
        self.cleanup=[*self.base,"kill-server"]
        self.reconnect=[*self.base,"attach","bench",*chrome,"--terminal-mode"]
        # The initial window uses a deterministic shell wrapper to avoid
        # keystrokes and shell startup noise in the measured foreground.
        shell=self.root/"tuios-shell"
        shell.write_text("#!/bin/sh\nexec "+shlex.join(self.app(role))+"\n")
        shell.chmod(0o700)
        self.env["SHELL"]=str(shell)
        directory=self.root/"cfg"/"tuios"
        directory.mkdir()
        (directory/"config.toml").write_text(
            "[startup]\ntiled = true\ndaemon = true\n"
            "open_default_window = true\nstart_in_terminal_mode = true\n"
            "[appearance.sidebar]\nenabled = false\n")
        self.client=self.attach([*self.base,"new","bench",*chrome,
                     "--scrollback-lines",str(self.history)],self.cols+2,self.rows+2)
        self.client.wait(lambda s: b"READY-"+self.token.encode() in s,12)
        state=json.loads(self.run(*self.base,"list-windows","-s","bench","--json"))
        front=state["focused_window_id"]
        for pane in range(streams):
            self.run(*self.base,"new-window",f"bg{pane}","-s","bench",
                     "--workspace",pane+2,"--no-focus","--shell-integration","off",
                     "--",*self.app(pane))
            self.run(*self.base,"focus-window",f"bg{pane}","-s","bench")
            port=self.ready([pane])[str(pane)]["pid"]
            end=time.monotonic()+2
            while self.pty_size(port)!=[self.cols,self.rows] and time.monotonic()<end:
                time.sleep(.03)
        if streams:
            self.run(*self.base,"focus-window",front,"-s","bench")

    def pty_size(self,pid):
        import os
        fd=os.open(f"/proc/{pid}/fd/0",os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
        try:
            return list(os.get_terminal_size(fd))
        finally:
            os.close(fd)

    def ready(self,roles,timeout=10):
        deadline=time.monotonic()+timeout
        while time.monotonic()<deadline:
            if all((self.root/f"{r}.ready").exists() for r in roles):
                result={}
                for role in roles:
                    data=json.loads((self.root/f"{role}.ready").read_text())
                    data["size"]=self.pty_size(data["pid"])
                    result[str(role)]=data
                return result
            time.sleep(.025)
        raise TimeoutError(("pane-readiness",roles,list(self.root.glob("*.ready"))))

    def close(self):
        if self.cleanup:
            try:
                self.run(*self.cleanup,check=False)
            except Exception as error:
                self.calls.write(json.dumps({"cleanup_error":repr(error)})+"\n")
        if self.client:
            self.client.close()
        stop_owned(self.root)
        self.calls.close()

