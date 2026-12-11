"""Bounded diagnostic for cumulative W1 history retirement under load."""
import argparse
import json
from pathlib import Path
import tempfile
import time

from adapters.products import Adapter
from harness.protocol import NS,writes
from harness.tty import now
from instrumentation.proc import limited_cgroup
from run import hash_file,roles
from suites.latency import dump
from workloads.program import wait_until


def rss(pid):
    fields=Path(f"/proc/{pid}/status").read_text().splitlines()
    return int(next(x.split()[1] for x in fields if x.startswith("VmRSS:")))*1024


def watermark(path):
    if not path.exists():
        return {}
    with path.open("rb") as f:
        length=f.seek(0,2)
        f.seek(max(0,length-(1<<20)))
        if f.tell()!=0:
            f.readline()
        values={}
        for line in f:
            if line.endswith(b"\n"):
                entry=json.loads(line)
                values[entry["kind"]]=entry.get("offset")
        return values


def run(role,out,args,folder):
    with tempfile.TemporaryDirectory(prefix="iob-mem-") as temp:
        root=Path(temp)
        mux=Adapter(role["product"],role["binary"],root,out,"34670815",120,40,args.history,
                    role["workers"])
        mux.env["TMUX_GRID_MEMORY"]="1"
        status="COMPLETE"
        readings=[]
        progress=[]
        try:
            mux.open(args.streams)
            ports=mux.ready(["fg",*range(args.streams)])
            assert all(p["size"]==[120,40] for p in ports.values())
            pid=int(mux.run(*mux.base,"display","-p","#{pid}"))
            own=(Path(f"/proc/{pid}/cgroup").read_text().strip().removeprefix("0::"))
            owning_scope=Path("/sys/fs/cgroup")/own.lstrip("/")
            if folder not in (owning_scope,*owning_scope.parents):
                raise RuntimeError("server escaped the benchmark memory scope")
            dump(out/"server.json",dict(pid=pid,root=str(root),binary=role["binary"],
                 sha256=hash_file(role["binary"]),workers=role["workers"]))
            start=now()+750_000_000
            end=start+args.seconds*NS
            dump(root/"start.json",dict(start_ns=start,warmup_ns=0,duration_ns=args.seconds*NS,
                 streams=args.streams,rate=args.rate_mib*(1<<20),phase="staggered"))
            wait_until(start)
            with (out/"telemetry.jsonl").open("w",buffering=1) as log:
                while now()<=end+5*NS:
                    timestamp=now()
                    resident=rss(pid)
                    headers=mux.run(*mux.base,"list-panes","-a","-F",
                                    "#{history_size} #{history_limit}").splitlines()
                    memory=json.loads(mux.run(*mux.base,"display","-p","#{grid_memory}"))
                    row=dict(t=(timestamp-start)/NS,rss=resident,memory=memory,
                        hsize=sum(int(x.split()[0]) for x in headers),
                        hlimit=sum(int(x.split()[1]) for x in headers))
                    log.write(json.dumps(row)+"\n")
                    readings.append(row)
                    if resident>args.soft_mib*(1<<20) or int(
                         (folder/"memory.current").read_text())>args.soft_mib*2*(1<<20):
                        status="PRESSURE_GUARD"
                        break
                    time.sleep(.25)
            for pane in range(args.streams):
                planned=0
                for _,planned in writes(pane,args.streams,args.rate_mib*(1<<20),args.seconds*NS):
                    pass
                progress.append(dict(pane=pane,planned=planned,
                    **watermark(root/f"app-{pane}.jsonl")))
        except (OSError,RuntimeError,ValueError) as error:
            status="INVALID"
            (out/"error.txt").write_text(repr(error)+"\n")
        finally:
            (root/"stop").touch()
            mux.close()
        return dict(status=status,samples=len(readings),peak=max(
            (x["rss"] for x in readings),default=None),last=readings[-1] if readings else None,
            progress=progress,cgroup_events=(folder/"memory.events").read_text())


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("output",type=Path)
    p.add_argument("--product",choices=("io256","io256-workers"),default="io256")
    p.add_argument("--streams",type=int,default=15)
    p.add_argument("--rate-mib",type=int,default=64)
    p.add_argument("--seconds",type=int,default=8)
    p.add_argument("--history",type=int,default=10000)
    p.add_argument("--soft-mib",type=int,default=900)
    args=p.parse_args()
    scope,maximum=limited_cgroup(4<<30)
    args.output.mkdir(parents=True)
    dump(args.output/"scope.json",dict(cgroup=str(scope),memory_max=maximum))
    result=run(roles()[args.product],args.output,args,scope)
    dump(args.output/"result.json",result)
    print(result)


if __name__=="__main__":
    main()
