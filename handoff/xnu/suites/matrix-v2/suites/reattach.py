"""C08 outer-terminal-close and reattach continuity variant."""
import argparse
import json
from pathlib import Path
import tempfile
import time

from adapters.products import Adapter
from harness.tty import now
from run import roles
from suites.latency import dump, rows


def test(role,out):
    out.mkdir(parents=True)
    with tempfile.TemporaryDirectory(prefix="iob-resume-") as temp:
        root=Path(temp)
        app=Adapter(role["product"],role["binary"],root,out,"attach",120,40,10000,role["workers"])
        try:
            first=app.open(0,role="history")
            before=app.ready(["history"])["history"]
            dump(root/"history-command.json",{"generation":1,"rows":128})
            first.wait(lambda s:b"HISTORY-attach-000000128" in s,5)
            dims=first.console.cols,first.console.rows
            first.close()
            app.client=None
            start_write=now()
            dump(root/"history-command.json",{"generation":2,"rows":8192})
            until=time.monotonic()+12
            while time.monotonic()<until:
                completed=[r for r in rows(root/"app-history.jsonl") if r["generation"]==2]
                if completed:
                    break
                time.sleep(.03)
            if not completed:
                raise TimeoutError("producer did not progress while detached")
            later=out/"reattach"
            later.mkdir()
            start=now()
            app.client=app.attach(app.reconnect,*dims,output=later)
            point=app.client.wait(lambda s:b"HISTORY-attach-000008320" in s,12)
            after=app.ready(["history"])["history"]
            start_key=now()
            app.client.send(b"~")
            key=app.client.wait(lambda s:b"LIVE-attach" in s,4)
            return dict(status="PASS" if before["pid"]==after["pid"] and
                 before["size"]==after["size"]==[120,40] else "FAIL",
                 same_pid=before["pid"]==after["pid"],before=before,after=after,
                 reattach_ms=(point.time_ns-start)/1e6,key_ms=(key.time_ns-start_key)/1e6,
                 detached_writer_ms=(completed[0]["written_ns"]-start_write)/1e6,
                 proof="same producer, 8192 detached records followed by outer visible marker and acknowledged input")
        finally:
            app.close()


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("output",type=Path)
    p.add_argument("--products",nargs="+",choices=roles(),
        default=["io256","io256-workers","tmux-ancestor","tmux-stable","herdr","tuios","zellij"])
    args=p.parse_args()
    args.output.mkdir(parents=True)
    results={}
    for label in args.products:
        try:
            results[label]=test(roles()[label],args.output/label)
        except (OSError,ValueError,RuntimeError,AssertionError) as exc:
            results[label]={"status":"INVALID","error":repr(exc)}
        print(label,results[label],flush=True)
        dump(args.output/"raw.json",results)


if __name__=="__main__":
    main()

