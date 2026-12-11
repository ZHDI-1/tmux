"""Natural A34b pressure. A separate deterministic worker barrier remains necessary."""
import argparse
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

from adapters.products import Adapter
from harness.protocol import NS, foreground, scored_quantile
from harness.tty import now
from run import roles
from suites.latency import dump, jsonl, rows
from workloads.program import wait_until


def execute(role,out,count,trace):
    out.mkdir(parents=True)
    with tempfile.TemporaryDirectory(prefix="iob-pressure-") as temp:
        root=Path(temp)
        mux=Adapter(role["product"],role["binary"],root,out,"pressure",222,40,count+12000,role["workers"])
        if trace:
            mux.env["TMUX_IO_TRACE"]=str(root/"trace")
        sibling=None
        resizing=[]
        try:
            tty=mux.open(0,role="resize-pressure")
            source=mux.ready(["resize-pressure"])["resize-pressure"]["pid"]
            mux.run(*mux.base,"new","-d","-s","other","-x","120","-y","40","--",*mux.app("fg"))
            (out/"sibling").mkdir()
            sibling=mux.attach(mux.base+["attach","-t","other"],120,40,output=out/"sibling")
            sibling.wait(lambda screen:b"READY-pressure" in screen,8)
            dump(root/"start.json",dict(rows=count+38))
            tty.wait(lambda screen:b"PRESSURE-READY-pressure" in screen,60)
            prefill=int(mux.run(*mux.base,"display-message","-p","-t","bench:fore","#{history_size}"))
            start=now()+350_000_000
            config=dict(start_ns=start,batches=75,interval_ns=40_000_000,records=48)
            dump(root/"pressure.json",config)
            work=[(start+t,"key",i,key) for i,(t,key) in enumerate(foreground("pressure",4))]
            work.extend((start+500_000_000+i*85_000_000,"resize",i,74 if i%2==0 else 222)
                        for i in range(20))
            probes=[]
            for deadline,kind,i,item in sorted(work):
                wait_until(deadline)
                if kind=="resize":
                    submitted=now()
                    process=subprocess.Popen(mux.base+["resize-window","-t","bench:fore",
                        "-x",str(item),"-y","40"],cwd=root,env=mux.env,
                        stdout=subprocess.DEVNULL,stderr=subprocess.PIPE)
                    resizing.append((process,dict(index=i,planned_ns=deadline,submitted_ns=submitted,width=item)))
                else:
                    attempt,accepted,n=sibling.send(bytes([item]),deadline+NS)
                    probes.append(dict(id=i,key=item,scheduled_ns=deadline,attempt_ns=attempt,
                                       accepted_ns=accepted,accepted_bytes=n,deadline_ns=deadline+NS))
            changes=[]
            for proc,record in resizing:
                _,stderr=proc.communicate(timeout=10)
                changes.append(dict(record,code=proc.returncode,stderr=stderr.decode(errors="replace")))
            tty.wait(lambda screen:b"PRESSURE-DONE-pressure" in screen,25)
            final_width=mux.pty_size(source)
            data=mux.run(*mux.base,"capture-pane","-p","-J","-S","-","-t","bench:fore",log_output=False)
            sequence=re.compile(rb"^00000007:([0-9a-f]{16})\.{37}$",re.M)
            observed=[int(x,16) for x in sequence.findall(data)]
            observed_count=len(observed)
            expected=config["batches"]*config["records"]
            (out/"w11-observed-indices.json").write_text(json.dumps(observed)+"\n")
            producer=rows(root/"app-resize-pressure.jsonl")
            with sibling.condition:
                replies=dict(sibling.acks)
            for probe in probes:
                reply=replies.get(probe["id"])
                probe["visible_ns"]=reply[1].time_ns if reply and reply[0]==probe["key"] else None
                probe["observed_until_ns"]=now()
            failures=sum(p["visible_ns"] is None for p in probes)
            jsonl(out/"resize-requests.jsonl",changes)
            jsonl(out/"sibling.jsonl",probes)
            jsonl(out/"producer.jsonl",producer)
            correct=(prefill>=count-5 and final_width==[222,40] and
                     all(x["code"]==0 for x in changes) and not failures and
                     observed==list(range(expected)) and len(producer)==config["batches"])
            return dict(status="PASS" if correct else "FAIL",prefill=prefill,
                expected_records=expected,observed_records=observed_count,ordered=observed==list(range(expected)),
                final_geometry=final_width,sibling_probes=len(probes),sibling_missing=failures,
                sibling_p99_ms=scored_quantile(probes,.99),requests=len(changes),trace=trace)
        finally:
            (root/"stop").touch()
            for child,_ in resizing:
                if child.poll() is None:
                    child.kill()
                    child.wait()
            if sibling:
                sibling.close()
            mux.close()
            if trace:
                diag=out/"diagnostics"
                diag.mkdir()
                for path in root.glob("trace.*"):
                    shutil.copy2(path,diag/path.name)


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("output",type=Path)
    p.add_argument("--rows",type=int,default=500000)
    p.add_argument("--trace",action="store_true")
    products=("io256","io256-workers","tmux-stable")
    p.add_argument("--products",nargs="+",choices=products,default=products)
    args=p.parse_args()
    args.output.mkdir(parents=True)
    results=[]
    for label in args.products:
        try:
            row=execute(roles()[label],args.output/label,args.rows,args.trace)
        except (OSError,RuntimeError,ValueError,subprocess.SubprocessError) as error:
            row=dict(status="INVALID",reason=repr(error))
        results.append(dict(row,role=label))
        print(results[-1],flush=True)
        dump(args.output/"raw.json",results)


if __name__=="__main__":
    main()
