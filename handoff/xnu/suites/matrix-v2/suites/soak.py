"""Persistent W1 soak with snapshot, width, window and detach/attach cycles."""
import argparse
import json
from pathlib import Path
import signal
import tempfile
import time

from adapters.products import Adapter
from harness.protocol import NS,foreground,scored_quantile
from harness.tty import now
from instrumentation.proc import sample
from run import hash_file,roles
from suites.latency import dump,jsonl
from workloads.program import wait_until


def execute(role,out,seconds,window,streams):
    with tempfile.TemporaryDirectory(prefix="iob-soak-") as temp:
        root=Path(temp)
        mux=Adapter(role["product"],role["binary"],root,out,"soak",120,40,10000,role["workers"])
        phases=[]
        history=None
        inputs_seen=0
        consumed=[0]*streams
        positions=[0]*streams
        try:
            client=mux.open(0)
            for pane in range(streams):
                mux.run(*mux.base,"new-window","-d","-t","bench","-n",f"bg{pane}",
                        "--",*mux.app(f"soak-{pane}"))
            mux.ready(["fg",*[f"soak-{i}" for i in range(streams)]])
            mux.run(*mux.base,"new-session","-d","-t","bench","-s","history")
            mux.run(*mux.base,"select-window","-t","history:bg0")
            extra=out/"history-0"
            extra.mkdir()
            history=mux.attach(mux.base+["attach","-t","history"],output=extra)
            start=now()+500_000_000
            dump(out/"manifest.json",dict(scope="persistent synthetic W1 and lifecycle cycles",
                geometry=[120,40],seconds=seconds,window_seconds=window,streams=streams,
                bytes_per_second_per_background_pane=256<<10,sha256=hash_file(role["binary"]),
                build=role,clock="CLOCK_MONOTONIC"))
            dump(root/"start.json",dict(start_ns=start,batch_interval_ns=15_625_000,checkpoint_batches=64))
            stop=min(start+seconds*NS,start+window*NS)
            with (out/"windows.jsonl").open("w",buffering=1) as result:
                begin=start
                for round_index in range((seconds+window-1)//window):
                    held=bool(round_index%2==0)
                    if held:
                        mux.run(*mux.base,"copy-mode","-t","history:bg0")
                    if round_index>0:
                        wide=74 if round_index%2 else 120
                        mux.run(*mux.base,"resize-window","-x",wide,"-y","40","-t","bench:bg0")
                        mux.run(*mux.base,"new-window","-d","-t","bench","-n","churn",
                                "--","/bin/sleep","60")
                        mux.run(*mux.base,"kill-window","-t","bench:churn")
                    events=[]
                    probe_seconds=max(1,(stop-begin)/NS-1)
                    for index,(offset,key) in enumerate(foreground(round_index+256,probe_seconds)):
                        due=begin+offset
                        wait_until(due)
                        attempt,accepted,count=client.send(bytes([key]),due+NS)
                        events.append(dict(seq=inputs_seen+index,key=key,scheduled_ns=due,
                                           attempt_ns=attempt,accepted_ns=accepted,accepted_bytes=count))
                    wait_until(begin+int(probe_seconds*NS)+200_000_000)
                    endpoint=now()
                    with client.condition:
                        for e in events:
                            hit=client.acks.pop(e["seq"],None)
                            e["visible_ns"]=hit[1].time_ns if hit and hit[0]==e["key"] else None
                            e["deadline_ns"]=e["scheduled_ns"]+NS
                            e["observed_until_ns"]=endpoint
                        for seq in [seq for seq in client.acks if seq<inputs_seen+len(events)]:
                            del client.acks[seq]
                    inputs_seen+=len(events)
                    overdue=[]
                    misses=sum(x["visible_ns"] is None for x in events)
                    checkpoint_drop=0
                    for i in range(streams):
                        log=root/f"app-soak-{i}.jsonl"
                        with log.open() as source:
                            source.seek(positions[i])
                            while (line:=source.readline()).endswith("\n"):
                                row=json.loads(line)
                                positions[i]=source.tell()
                                checkpoint_drop+=row["confirmed_ns"] is None
                                if row["confirmed_ns"] is not None:
                                    consumed[i]=row["batch"]
                        expected=max(0,(stop-start)//15_625_000-128)
                        if consumed[i]<expected:
                            overdue.append(i)
                    if held:
                        mux.run(*mux.base,"send-keys","-X","-t","history:bg0","cancel")
                    if round_index%4==3:
                        history.close()
                        next_attach=out/f"history-{round_index+1}"
                        next_attach.mkdir()
                        history=mux.attach(mux.base+["attach","-t","history"],output=next_attach)
                    phases.append(dict(index=round_index,seconds=(stop-begin)/NS,input=len(events),
                        missing=misses,p99_ms=scored_quantile(events,.99),checkpoint_timeouts=checkpoint_drop,
                        overdue=overdue,watermarks=list(consumed),snapshot=held,
                        processes=sample(root,client.pid),observer_failure=client.failure))
                    result.write(json.dumps(phases[-1])+"\n")
                    if misses or overdue or checkpoint_drop or client.failure:
                        jsonl(out/f"window-{round_index}-fault.jsonl",events)
                    dump(out/"status.json",dict(status="RUNNING",completed_windows=len(phases),
                         planned_input=inputs_seen,failures=sum(bool(p["missing"] or p["overdue"] or
                            p["checkpoint_timeouts"] or p["observer_failure"]) for p in phases)))
                    begin=stop
                    stop=min(start+seconds*NS,begin+window*NS)
            return phases
        finally:
            (root/"stop").touch()
            if history:
                history.close()
            mux.close()


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("output",type=Path)
    p.add_argument("--product",choices=("io256","io256-workers","tmux-stable"),default="io256-workers")
    p.add_argument("--seconds",type=int,default=72*3600)
    p.add_argument("--window",type=int,default=300)
    p.add_argument("--streams",type=int,default=4)
    args=p.parse_args()
    if args.seconds<3 or args.window<3 or args.streams<1:
        p.error("durations must be at least three seconds and stream count positive")
    args.output.mkdir(parents=True)
    def stop(_signum,_frame):
        raise KeyboardInterrupt
    signal.signal(signal.SIGTERM,stop)
    try:
        phases=execute(roles()[args.product],args.output,args.seconds,args.window,args.streams)
        failed=sum(bool(x["missing"] or x["overdue"] or x["checkpoint_timeouts"] or x["observer_failure"])
                   for x in phases)
        dump(args.output/"status.json",dict(status="FAIL" if failed else "PASS",
            failures=failed,completed_windows=len(phases),planned_input=sum(x["input"] for x in phases)))
    except (OSError, RuntimeError, ValueError, KeyboardInterrupt) as error:
        dump(args.output/"status.json",dict(status="INVALID",error=repr(error)))
        raise


if __name__=="__main__":
    main()
