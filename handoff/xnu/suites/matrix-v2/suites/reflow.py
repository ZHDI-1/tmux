"""A24 retained-content and application-input checks for tmux manual resize."""
import argparse
import hashlib
from pathlib import Path
import tempfile
import time

from adapters.products import Adapter
from harness.tty import now
from run import roles
from suites.latency import dump
from workloads.program import reflow_row


def execute(role,out,count):
    out.mkdir(parents=True)
    expected=hashlib.sha256()
    for i in range(count):
        expected.update(reflow_row(i)+b"\n")
    with tempfile.TemporaryDirectory(prefix="iob-reflow-") as temp:
        root=Path(temp)
        mux=Adapter(role["product"],role["binary"],root,out,"resize",222,40,2_000_000,role["workers"])
        try:
            tty=mux.open(0,role="reflow")
            pid=mux.ready(["reflow"])["reflow"]["pid"]
            dump(root/"start.json",dict(rows=count))
            tty.wait(lambda s:b"REFLOW-LOADED-resize" in s,45)
            measurements=[]
            for i,width in enumerate((222,74,222)):
                start=now()
                if i:
                    mux.run(*mux.base,"resize-window","-t","bench:fore","-x",width,"-y",40)
                command_done=now()
                deadline=time.monotonic()+10
                while mux.pty_size(pid)!=[width,40] and time.monotonic()<deadline:
                    time.sleep(.001)
                if mux.pty_size(pid)!=[width,40]:
                    raise TimeoutError(("inner winsize",width))
                applied=now()
                mark=f"REFLOW-resize-{i+1}-{width}x40".encode()
                tty.send(b"r")
                point=tty.wait(lambda s:mark in s,10)
                body=mux.run(*mux.base,"capture-pane","-p","-J","-S","-","-t","bench:fore",
                             log_output=False)
                actual=hashlib.sha256()
                retained=0
                for line in body.splitlines():
                    if line.startswith(b"ROW-"):
                        actual.update(line.rstrip()+b"\n")
                        retained+=1
                measurements.append(dict(width=width,bytes=len(body),retained=retained,
                    payload_sha256=actual.hexdigest(),expected_sha256=expected.hexdigest(),
                    command_ms=(command_done-start)/1e6,inner_size_ms=(applied-start)/1e6,
                    input_visible_ms=(point.time_ns-start)/1e6,
                    capture_ok=retained==count and actual.digest()==expected.digest()))
            return dict(status="PASS" if all(x["capture_ok"] for x in measurements) else "FAIL",
                        rows=count,measurements=measurements,outer_cols=222,
                        scope="manual resize-window, joined logical rows and attached ordinary input")
        finally:
            mux.close()


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("output",type=Path)
    names=["io256","io256-workers","tmux-stable","tmux-ancestor"]
    p.add_argument("--products",nargs="+",default=names,choices=names)
    p.add_argument("--rows",nargs="+",type=int,default=[10000,150000])
    args=p.parse_args()
    args.output.mkdir(parents=True)
    results=[]
    for count in args.rows:
        for name in args.products:
            try:
                result=execute(roles()[name],args.output/f"{name}-{count}",count)
            except (OSError,RuntimeError,ValueError) as error:
                result=dict(status="INVALID",rows=count,reason=repr(error))
            results.append(dict(result,role=name))
            print(results[-1],flush=True)
            dump(args.output/"raw.json",results)


if __name__=="__main__":
    main()
