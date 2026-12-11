"""Snapshot operation chain for tmux with a second ordinary TTY client."""
import argparse
import base64
import json
import os
from pathlib import Path
import re
import shutil
import sys
import tempfile
import threading
import time

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT))
from adapters.products import Adapter
from harness.protocol import NS, ack, order_stat, record
from harness.tty import now
from instrumentation.proc import sample
from run import roles
from suites.latency import dump, jsonl, rows


def run(role,output,history_count,turns,freeze=True,resize_while_held=False):
    output.mkdir(parents=True)
    with tempfile.TemporaryDirectory(prefix="ioh-") as temp:
        root=Path(temp)
        adapter=Adapter(role["product"],role["binary"],root,output,"snapshot",120,40,
                        history_count,role["workers"])
        if resize_while_held:
            adapter.env["TMUX_IO_TRACE"]=str(root/"held-trace")
        if role.get("grid_memory"):
            adapter.env["TMUX_GRID_MEMORY"]="1"
        sibling=None
        probe=None
        stop=threading.Event()
        injected=[]
        operations=[]
        try:
            tty=adapter.open(0,role="history")
            cmd=adapter.base
            adapter.run(*cmd,"new","-d","-s","other","-x","120","-y","40",
                        "--",*adapter.app("fg"))
            other=output/"sibling"
            other.mkdir()
            sibling=adapter.attach(cmd+["attach","-t","other"],output=other)
            sibling.wait(lambda s:b"READY-snapshot" in s,8)
            adapter.ready(["history","fg"])
            server_pid=int(adapter.run(*cmd,"display-message","-p","#{pid}"))
            latest=0
            generation=0
            windows=[]

            def fill(count,visible):
                nonlocal latest,generation
                generation+=1
                latest+=count
                marker=f"HISTORY-snapshot-{latest:09d}".encode()
                start=now()
                dump(root/"history-command.json",dict(generation=generation,rows=count))
                if visible:
                    tty.wait(lambda s:marker in s,45)
                else:
                    deadline=time.monotonic()+90
                    while marker not in adapter.run(*cmd,"capture-pane","-p","-t","bench:fore"):
                        if time.monotonic()>=deadline:
                            raise TimeoutError(("live-watermark",latest))
                        time.sleep(.03)
                return (now()-start)/1e6,marker

            def watch():
                n=0
                while not stop.is_set():
                    scheduled=now()
                    attempt,accepted,count=sibling.send(b"x",scheduled+NS)
                    injected.append(dict(sequence=n,scheduled_ns=scheduled,
                                         accepted_ns=accepted,accepted_bytes=count))
                    n+=1
                    stop.wait(max(0,.1-(now()-scheduled)/NS))

            def timed(label,data,predicate):
                start=now()
                _,accepted,written=tty.send(data,start+NS)
                if written!=len(data):
                    raise RuntimeError(("incomplete-control-input",label,written))
                point=tty.wait(predicate,12)
                stop_time=point.time_ns
                operations.append(dict(action=label,start_ns=start,accepted_ns=accepted,
                      visible_ns=stop_time,batch_id=point.batch_id))
                windows.append((start,stop_time,label))
                return (stop_time-start)/1e6

            def copy(label,logical_rows=2):
                with tty.condition:
                    old=len(tty.clipboard)
                start=now()
                _,accepted,written=tty.send(b"g0 j$Y",start+NS)
                deadline=time.monotonic()+8
                with tty.condition:
                    while len(tty.clipboard)<=old:
                        if (remaining:=deadline-time.monotonic())<=0:
                            raise TimeoutError(("clipboard",tty.published[-2000:]))
                        tty.condition.wait(remaining)
                    encoded,stamp,offset=tty.clipboard[old]
                data=base64.b64decode(encoded,validate=True)
                expected=b"\n".join(record(0,i).removesuffix(b"\r\n")
                                    for i in range(logical_rows))
                if data.rstrip(b"\n")!=expected:
                    raise AssertionError((label,data,expected))
                operations.append(dict(action=label,start_ns=start,accepted_ns=accepted,
                    clipboard_ns=stamp,wire_offset=offset,bytes=len(data),utf8=data.decode()))
                windows.append((start,stamp,label))
                return (stamp-start)/1e6

            load,_=fill(history_count+38,True)
            actual=int(adapter.run(*cmd,"display-message","-p","-t","bench:fore","#{history_size}"))
            if actual!=history_count:
                raise AssertionError(("history geometry",actual,history_count))
            adapter.run(*cmd,"set","-t","bench","set-clipboard","on")
            adapter.run(*cmd,"set","-as","terminal-features",",xterm*:clipboard")
            adapter.run(*cmd,"bind","-T","copy-mode-vi","Y","send-keys","-X","copy-selection")
            start_memory=sample(root,tty.pid)
            probe=threading.Thread(target=watch,daemon=True)
            probe.start()
            status=re.compile(rb"\[\s*\d+/\d+\]")
            deep_row=record(0,0).strip()
            entry=deep=first=second=exit_ms=None
            if freeze:
                entry=timed("copy-entry",b"\x02[",lambda s: bool(status.search(s)))
                deep=timed("history-top",b"g",lambda s:deep_row in s)
                first=copy("first-copy")
            held_resizes=[]
            if freeze and resize_while_held:
                source=adapter.ready(["history"])["history"]["pid"]
                for width,logical_rows in ((40,1),(120,2)):
                    issued=now()
                    adapter.run(*cmd,"resize-window","-t","bench:fore","-x",width,"-y","40")
                    deadline=time.monotonic()+8
                    while adapter.pty_size(source)!=[width,40]:
                        if time.monotonic()>deadline:
                            raise TimeoutError(("held snapshot resize",width))
                        time.sleep(.002)
                    geometry_ns=now()
                    tty.send(b"g")
                    first_line=record(0,0).strip()
                    second_start=record(0,1)[:25]
                    if logical_rows==1:
                        def narrow(frame):
                            screen=frame.splitlines()
                            return any(row.startswith(first_line[width:]) and
                                       screen[i+1].startswith(second_start)
                                       for i,row in enumerate(screen[:-1]))
                        predicate=narrow
                    else:
                        predicate=lambda frame:first_line in frame
                    try:
                        published=tty.wait(predicate,2)
                    except TimeoutError:
                        (output/f"stale-{width}.txt").write_bytes(tty.published)
                        diagnostic=adapter.run(*cmd,"display-message","-p","-t","bench:fore",
                            "#{pane_width}|#{pane_in_mode}|#{copy_cursor_line}")
                        (output/f"copy-state-{width}.txt").write_bytes(diagnostic)
                        client_tty=os.readlink(f"/proc/{tty.pid}/fd/0")
                        adapter.run(*cmd,"refresh-client","-t",client_tty)
                        try:
                            tty.wait(predicate,1)
                            (output/f"after-refresh-{width}.txt").write_bytes(tty.published)
                        except TimeoutError:
                            pass
                        raise AssertionError(("missing asynchronous copy-mode publication",width))
                    clipboard_ms=copy(f"copy-while-{width}",logical_rows)
                    held_resizes.append(dict(width=width,geometry_ms=(geometry_ns-issued)/1e6,
                                             publish_ms=(published.time_ns-issued)/1e6,
                                             clipboard_ms=clipboard_ms,proven_logical_rows=logical_rows))
            def memory():
                buf=adapter.run(*cmd,"display-message","-p","-t","bench:fore","#{grid_memory}")
                return json.loads(buf) if buf.strip().startswith(b"{") else None
            before_churn=memory()
            # Retain the snapshot while its source pane churns live history.
            churn=[]
            for n in turns:
                target=history_count+38+n*history_count
                passed,marker=fill(target-latest,False)
                current=adapter.run(*cmd,"capture-pane","-p","-S",f"-{history_count}",
                         "-E",f"-{history_count}","-t","bench:fore")
                if deep_row in current:
                    raise AssertionError(("old record not evicted",n,current))
                parsed=re.match(rb"00000000:([0-9a-f]{16})",current)
                first_row=int(parsed[1],16) if parsed else None
                evicted=(min(first_row,history_count+38)*62
                         if freeze and first_row is not None else 0)
                churn.append(dict(turns=n,source_write_and_live_check_ms=passed,
                      live_first_row=current.decode(errors="replace"),
                      retained_body_bytes=evicted,memory=memory(),processes=sample(root,tty.pid)))
            if freeze:
                second=copy("copy-after-eviction")
                exit_ms=timed("copy-exit",b"q",lambda s:marker in s)
            post=[]
            release=now()
            for delay in (0,25,100,400):
                time.sleep(max(0,(release+delay*1_000_000-now())/NS))
                post.append(dict(elapsed_ms=(now()-release)/1e6,memory=memory(),
                                 processes=sample(root,tty.pid)))
            stop.set()
            probe.join()
            time.sleep(.15)
            with sibling.condition:
                visible=dict(sibling.acks)
            for row in injected:
                item=visible.get(row["sequence"])
                row["visible_ns"]=item[1].time_ns if item and item[0]==ord("x") else None
            jsonl(output/"operation_history.jsonl",operations)
            jsonl(output/"sibling-probe.jsonl",injected)
            metrics=[]
            for start,end,label in windows:
                found=[(r["visible_ns"]-r["scheduled_ns"])/1e6 for r in injected
                        if r["visible_ns"] and r["scheduled_ns"]<=end and r["visible_ns"]>=start]
                metrics.append(dict(operation=label,count=len(found),max_ms=max(found,default=None)))
            summary=dict(status="PASS",scope="snapshot-and-clipboard-wire",history=actual,
                server_pid=server_pid,
                held_resizes=held_resizes,
                prefill_ms=load,copy_entry_ms=entry,deep_history_ms=deep,
                first_copy_ms=first,after_eviction_copy_ms=second,exit_ms=exit_ms,
                frozen=freeze,pre_churn_memory=before_churn,reclaim=post,
                churn=churn,sibling=metrics,sibling_sent=len(injected),
                sibling_seen=sum(x["visible_ns"] is not None for x in injected),
                resources_before=start_memory,resources_after=sample(root,tty.pid))
            return summary
        finally:
            stop.set()
            if probe:
                probe.join(1)
            if sibling:
                sibling.close()
            adapter.close()
            if resize_while_held:
                for path in root.glob("held-trace.*"):
                    shutil.copy2(path,output/path.name)


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("output",type=Path)
    p.add_argument("--products",nargs="+",default=["io256","io256-workers","tmux-stable","tmux-ancestor"])
    p.add_argument("--histories",nargs="+",type=int,default=[1000,10000,100000])
    p.add_argument("--turns",nargs="+",type=int,default=[1])
    p.add_argument("--pair-control",action="store_true")
    p.add_argument("--resize-while-held",action="store_true")
    args=p.parse_args()
    args.output.mkdir(parents=True)
    results=[]
    if not args.turns or args.turns!=sorted(set(args.turns)) or args.turns[0]<1:
        p.error("--turns must be a positive increasing sequence")
    for n in args.histories:
        for label in args.products:
            for freeze in ((True,False) if args.pair_control else (True,)):
                out=args.output/f"{label}-{n}{'' if freeze else '-control'}"
                role=roles()[label]
                try:
                    if role["product"]!="tmux":
                        raise NotImplementedError("no equivalent freeze/clipboard adapter")
                    row=run(role,out,n,args.turns,freeze,args.resize_while_held)
                except (OSError,RuntimeError,AssertionError,ValueError,NotImplementedError) as error:
                    out.mkdir(exist_ok=True)
                    row=dict(status="NOT RUN" if isinstance(error,NotImplementedError) else
                             "FAIL" if isinstance(error,AssertionError) else "INVALID",
                             exception=repr(error))
                row.update(role=label,requested_history=n,frozen=freeze)
                print(row["status"],label,n,row.get("copy_entry_ms"),row.get("exception",""),flush=True)
                dump(out/"result.json",row)
                results.append(row)
                dump(args.output/"raw.json",results)


if __name__=="__main__":
    main()

