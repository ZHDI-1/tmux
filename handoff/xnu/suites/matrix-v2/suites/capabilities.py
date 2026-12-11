"""Platform and control-endpoint probes whose latency has a different contract."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time

from adapters.products import isolated
from instrumentation.proc import stop_owned
from run import BASE
from suites.latency import dump


def command(args, env, root):
    done=subprocess.run([str(x) for x in args],env=env,cwd=root,
                        capture_output=True,timeout=5,text=True)
    return dict(returncode=done.returncode,stdout=done.stdout,stderr=done.stderr)


def wezterm(root, output):
    binaries=BASE/"vendor/wezterm-fedora/usr/bin"
    env=isolated(root)
    socket=root/"runtime"/"wezterm-bench"
    env["WEZTERM_UNIX_SOCKET"]=str(socket)
    script=root/"config.lua"
    script.write_text("return {unix_domains = {{name = 'bench', socket_path = "
                      +json.dumps(str(socket))+"}}, check_for_updates = false}\n")
    client=binaries/"wezterm"
    server=binaries/"wezterm-mux-server"
    args=[client,"--config-file",script,"cli","--prefer-mux","--no-auto-start"]
    versions={p.name:command([p,"--version"],env,root) for p in (client,server)}
    with (output/"wezterm-server.log").open("w") as log:
        child=subprocess.Popen([server,"--config-file",script,"--","/bin/sh","-c",
                   "printf 'IO256-WEZTERM-READY\\n'; exec /bin/sleep 30"],env=env,cwd=root,
                   stdin=subprocess.DEVNULL,stdout=log,stderr=log)
        try:
            deadline=time.monotonic()+5
            while not socket.exists() and child.poll() is None and time.monotonic()<deadline:
                time.sleep(.025)
            listing=command(args+["list","--format","json"],env,root)
            values=json.loads(listing["stdout"]) if listing["returncode"]==0 else []
            known=values[0]["pane_id"] if values else None
            marker={}
            if known is not None:
                marker=command(args+["get-text","--pane-id",str(known)],env,root)
            return dict(status="PASS" if "IO256-WEZTERM-READY" in marker.get("stdout","") else "FAIL",
                        scope="Unix mux IPC list and get-text",versions=versions,
                        list=listing,marker=marker,gui_endpoint="NOT RUN")
        finally:
            stop_owned(root)
            child.wait(timeout=5)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output",type=Path)
    args=parser.parse_args()
    args.output.mkdir(parents=True)
    with tempfile.TemporaryDirectory(prefix="iob-wezterm-") as temp:
        root=Path(temp)
        results={}
        try:
            results["wezterm"]=wezterm(root,args.output)
        except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as exc:
            results["wezterm"]=dict(status="INVALID",reason=repr(exc))
        cs_root=root/"cs"
        cs_root.mkdir()
        results["claude-squad"]=command([BASE/"bin/cs","version"],isolated(cs_root),cs_root)
        with (BASE/"bin/cs").open("rb") as f:
            results["claude-squad"]["sha256"]=hashlib.file_digest(f,"sha256").hexdigest()
        dump(args.output/"raw.json",results)
        print(json.dumps(results,indent=2))


if __name__=="__main__":
    main()
