"""A15/A29/A30. A real attached terminal stops reading during Unicode output."""
import argparse
import os
from pathlib import Path
import tempfile

from adapters.products import Adapter
from correctness.wire_utf8 import invalid_spans
from harness.protocol import NS, foreground, scored_quantile
from harness.tty import now
from run import roles
from suites.latency import dump, jsonl, rows
from suites.terminal import UNICODE_TEXT, workload
from workloads.program import wait_until


def exercise(role, out, paused_seconds, work):
    out.mkdir(parents=True)
    with tempfile.TemporaryDirectory(prefix="iob-client-pressure-") as temp:
        root=Path(temp)
        mux=Adapter(role["product"],role["binary"],root,out,"pressure",120,40,10000,role["workers"])
        slow=sibling=None
        evidence={}
        try:
            fast=mux.open(0,role="runtime")
            (out/"slow").mkdir()
            slow=mux.attach(mux.reconnect,output=out/"slow")
            slow.wait(lambda frame:b"READY-pressure" in frame,6)
            slow_tty=os.readlink(f"/proc/{slow.pid}/fd/0")
            mux.run(*mux.base,"new","-d","-s","sibling","-x","120","-y","40","--",*mux.app("fg"))
            (out/"sibling").mkdir()
            sibling=mux.attach(mux.base+["attach","-t","sibling"],output=out/"sibling")
            sibling.wait(lambda frame:b"READY-pressure" in frame,6)
            mux.ready(["runtime","fg"])
            (root/"runtime.ansi").write_bytes(workload(work,96))
            if work=="W11":
                (root/"completion-row").write_text("37")
            slow.paused.set()
            start=now()+350_000_000
            resume_after=start+int(paused_seconds*NS)
            resumed=0
            measurements=[]
            wait_until(start)
            (root/"start-runtime").touch()
            for i,(offset,key) in enumerate(foreground(256,3)):
                planned=start+offset
                if not resumed and planned>=resume_after:
                    wait_until(resume_after)
                    resumed=now()
                    slow.paused.clear()
                wait_until(planned)
                attempt,accepted,count=sibling.send(bytes([key]),planned+NS)
                measurements.append(dict(probe_id=i,key=key,scheduled_ns=planned,attempt_ns=attempt,
                                         accepted_ns=accepted,accepted_bytes=count,deadline_ns=planned+NS))
            print_end=b"RUNTIME-DONE-pressure"
            target=(lambda frame: print_end in frame and frame.count(UNICODE_TEXT)==38
                    if work=="W2f" else
                    print_end in frame and b"updated-a 0000767" in frame)
            if not resumed:
                slow.paused.clear()
                resumed=now()
            wait_until(start+4*NS)
            final={}
            for name,client in (("fast",fast),("slow",slow)):
                try:
                    point=client.wait(target,3)
                    final[name]=dict(visible_ns=point.time_ns,status="PASS")
                except TimeoutError:
                    screen=client.published
                    final[name]=dict(visible_ns=None,status="FAIL",
                                     full_unicode_rows=screen.count(UNICODE_TEXT),marker=print_end in screen)
                (out/f"{name}-visible.txt").write_bytes(client.published)
            with sibling.condition:
                seen=dict(sibling.acks)
            end=now()
            for probe in measurements:
                hit=seen.get(probe["probe_id"])
                probe["visible_ns"]=hit[1].time_ns if hit and hit[0]==probe["key"] else None
                probe["observed_until_ns"]=end
            jsonl(out/"sibling.jsonl",measurements)
            discarded=mux.run(*mux.base,"list-clients","-F","#{client_tty} #{client_discarded}")
            evidence=dict(case=work,final=final,
                same_window_slow_tty=slow_tty,discarded=discarded.decode(),
                started_ns=start,resumed_ns=resumed,
                p99_ms=scored_quantile(measurements,.99),
                sibling_confirmed=sum(x["visible_ns"] is not None for x in measurements),
                sibling_planned=len(measurements),
                producer=rows(root/"app-runtime.jsonl"))
        finally:
            if slow:
                slow.close()
            if sibling:
                sibling.close()
            mux.close()
    for name,path in (("fast",out/"tty_stream.bin"),("slow",out/"slow"/"tty_stream.bin")):
        wire=path.read_bytes()
        # Detach emits independent teardown controls. Test the observed live frame.
        marker=wire.rfind(b"RUNTIME-DONE-pressure")
        if marker>=0:
            wire=wire[:marker+len(b"RUNTIME-DONE-pressure")]
        evidence[f"{name}_raw_invalid"]=invalid_spans(wire)
    correct=(all(x["status"]=="PASS" for x in evidence["final"].values()) and
             evidence["sibling_confirmed"]==evidence["sibling_planned"] and
             not evidence["fast_raw_invalid"] and not evidence["slow_raw_invalid"])
    return dict(evidence,status="PASS" if correct else "FAIL")


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output",type=Path)
    parser.add_argument("--products",nargs="+",choices=("io256","io256-workers","tmux-stable","tmux-ancestor"),
                        default=("io256","io256-workers","tmux-stable"))
    parser.add_argument("--pause",type=float,default=0.75)
    parser.add_argument("--rounds",type=int,default=2)
    parser.add_argument("--cases",nargs="+",choices=("W2f","W11"),default=("W2f","W11"))
    args=parser.parse_args()
    if not 0<=args.pause<=2.5 or args.rounds<1:
        parser.error("pause must be 0–2.5 seconds and rounds positive")
    args.output.mkdir(parents=True)
    results=[]
    for round_index in range(args.rounds):
        planned=args.products if round_index%2==0 else args.products[::-1]
        for case in args.cases:
            for name in planned:
                try:
                    row=exercise(roles()[name],args.output/f"{round_index}-{case}-{name}",args.pause,case)
                except (OSError,RuntimeError,ValueError) as exc:
                    row=dict(status="INVALID",exception=repr(exc),case=case)
                row.update(role=name,round=round_index,pause_seconds=args.pause)
                results.append(row)
                dump(args.output/"raw.json",results)
                print(case,name,row["status"],row.get("p99_ms"),row.get("exception",""),flush=True)


if __name__=="__main__":
    main()
