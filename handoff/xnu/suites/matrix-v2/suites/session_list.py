"""B03 CLI list microbench, using isolated deterministic session names."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

from adapters.products import BASE, isolated
from harness.protocol import order_stat
from instrumentation.proc import stop_owned
from run import roles
from suites.latency import dump


def listed_names(label, data):
    if label in ("tmux","zellij"):
        return data.decode().splitlines()
    field="name" if label=="tuios" else "title"
    return [item[field] for item in json.loads(data)]


def trial(label, scale, repetitions, output):
    output.mkdir(parents=True)
    with tempfile.TemporaryDirectory(prefix="iob-b03-") as temp:
        root=Path(temp)
        env=isolated(root)
        env["GIT_CONFIG_NOSYSTEM"]="1"
        tool=root/"executable"
        tool.mkdir()
        (tool/"tmux").symlink_to(roles()["io256"]["binary"])
        env["PATH"]=f"{tool}:/usr/bin:/bin"
        if label=="zellij":
            env["ZELLIJ_SOCKET_DIR"]=str(root/"zs")
            (root/"zs").mkdir()
        log=(output/"setup.jsonl").open("w",buffering=1)

        def call(command,checked=True):
            at=time.monotonic_ns()
            r=subprocess.run([str(x) for x in command],cwd=root,env=env,
                           capture_output=True,timeout=10)
            ns=time.monotonic_ns()-at
            log.write(json.dumps(dict(command=command,exit=r.returncode,
                         stderr=r.stderr.decode(errors="replace"),output=r.stdout.decode(errors="replace"),
                         elapsed_ns=ns))+"\n")
            if checked and r.returncode:
                raise RuntimeError((command,r.returncode,r.stderr[-1000:]))
            return r.stdout,ns/1e6

        runtime_base=[str(tool/"tmux"),"-f","/dev/null"]
        close=[runtime_base+["kill-server"]]
        names=[f"fixture-{i:04d}" for i in range(scale)]
        try:
            if label=="tmux":
                for title in names:
                    call(runtime_base+["new","-d","-s",title,"--","/bin/sleep","3600"])
                command=runtime_base+["list-sessions","-F","#{session_name}"]
                dataset="live tmux sessions"
            elif label in ("agent-deck","aoe"):
                exe=str(BASE/"bin"/label)
                if label=="aoe":
                    close.append([exe,"serve","--stop"])
                    codex=shutil.which("codex")
                    if not codex:
                        raise RuntimeError("AoE validates the configured tool executable")
                    (tool/"codex").symlink_to(codex)
                for title in names:
                    cmd=[exe,"add",str(root),"-t",title]
                    cmd+=(["--tool","codex"] if label=="aoe" else ["-c","/bin/true"])
                    call(cmd)
                command=[exe,"list","--json"]
                dataset="registered synthetic session records; execution not launched"
            elif label=="tuios":
                exe=str(BASE/"bin/tuios")
                prefix=[exe,"--server","b03"]
                close.append(prefix+["kill-server"])
                for title in names:
                    call(prefix+["new",title,"--detach"])
                command=prefix+["ls","--json"]
                dataset="live detached TUIOS sessions"
            elif label=="zellij":
                exe=str(BASE/"bin/zellij")
                close.append([exe,"delete-all-sessions","--yes","--force"])
                for title in names:
                    call([exe,"attach","--create-background",title,"--","/bin/sleep","3600"])
                command=[exe,"list-sessions","--short"]
                dataset="live detached Zellij sessions"
            else:
                raise ValueError(label)
            samples=[]
            sample_sizes=[]
            for i in range(repetitions+1):
                data,ms=call(command)
                actual=listed_names(label,data)
                if sorted(actual)!=names:
                    raise AssertionError((label,"listed identity/count mismatch",actual))
                if i:
                    samples.append(ms)
                    sample_sizes.append(len(data))
            return dict(product=label,scale=scale,scope=dataset,status="PASS",samples_ms=samples,
                        p50_ms=order_stat(samples,.5),p95_ms=order_stat(samples,.95),
                        produced_bytes=sample_sizes[0])
        finally:
            for cmd in reversed(close):
                try:
                    call(cmd,checked=False)
                except (OSError,subprocess.SubprocessError):
                    pass
            stop_owned(root)
            log.close()


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("output",type=Path)
    p.add_argument("--scale",default=[10,50],type=int,nargs="+")
    p.add_argument("--products",default=["tmux","agent-deck","aoe","tuios","zellij"],nargs="+")
    p.add_argument("--samples",default=15,type=int)
    args=p.parse_args()
    args.output.mkdir(parents=True)
    results=[]
    for scale in args.scale:
        for label in args.products:
            try:
                row=trial(label,scale,args.samples,args.output/f"{label}-{scale}")
            except (OSError,RuntimeError,AssertionError,ValueError,subprocess.SubprocessError) as exc:
                row=dict(product=label,scale=scale,status="INVALID",error=repr(exc))
            results.append(row)
            dump(args.output/"raw.json",results)
            print({k:v for k,v in row.items() if k!="samples_ms"},flush=True)


if __name__=="__main__":
    main()

