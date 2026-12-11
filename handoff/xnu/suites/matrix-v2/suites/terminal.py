"""Cross-product W1/W2/W3/W4/W5/W11 terminal fixture checks."""
import argparse
import json
from pathlib import Path
import re
import tempfile

from adapters.products import Adapter
from harness.protocol import record
from harness.tty import now
from run import roles,hash_file
from suites.latency import dump, rows
from workloads.program import w11_chunk

UNICODE_TEXT="Unicode 日本語 汉字 e\u0301 🙂 flag 🇨🇳".encode()


def workload(case,repeat):
    if case=="W1":
        return b"".join(record(0,i) for i in range(repeat*64))
    if case in ("W2","W2f"):
        return (UNICODE_TEXT+b"\r\n")*repeat*64
    if case=="W3":
        event=(b"\x1b[3;5H\x1b[1;31mSTYLE\x1b[48;2;12;20;40mBG\x1b[0m"
               b"\x1b[6;1HRAIN\x1b[2K\x1b[18GSHORE")
        return event*repeat*55
    if case=="W4":
        screen=b"".join(f"\x1b[{y};1Hline-{y:02d}-".encode()+b"."*75
                        for y in range(1,41))
        return b"\x1b[?1049h"+(b"\x1b[?2026h"+screen+b"\x1b[?2026l")*repeat
    if case=="W4f":
        return b"\x1b[?1049h"+b"".join(b"\x1b[?2026h"+b"".join(
            f"\x1b[{y};1H".encode()+frame_row(i,y) for y in range(1,41))+b"\x1b[?2026l"
            for i in range(repeat))
    if case=="W5":
        return b"".join(b"\x1b[4;1H\x1b[K"+f"V05-{i:07d}".encode()
                        for i in range(repeat*64))
    if case=="W11":
        return b"\x1b[1;37r"+w11_chunk(0,repeat*8)+b"\x1b[r"
    raise ValueError(case)


def frame_row(version,row):
    return f"FRAME-{version:04d}-ROW-{row:02d}-".encode()+b"."*75


def execute(role,case,repeat,output,pace_ms=0,chunk_bytes=4096):
    output.mkdir(parents=True)
    with tempfile.TemporaryDirectory(prefix="iob-rt-") as temp:
        root=Path(temp)
        adapter=Adapter(role["product"],role["binary"],root,output,"runtime",
                        120,40,10000,role["workers"])
        try:
            data=workload(case,repeat)
            payload=root/"runtime.ansi"
            payload.write_bytes(data)
            if pace_ms:
                dump(root/"runtime-pacing.json",dict(interval_ns=int(pace_ms*1e6),chunk_bytes=chunk_bytes))
            if case=="W11":
                (root/"completion-row").write_text("37")
            tty=adapter.open(0,role="runtime")
            sizes=adapter.ready(["runtime"])
            start=now()
            (root/"start-runtime").touch()
            marker=b"RUNTIME-DONE-runtime"
            point=tty.wait(lambda screen:marker in screen,18)
            raw=tty.published
            first_frame=point
            app=rows(root/"app-runtime.jsonl")[0]
            if case=="W1":
                expected=record(0,repeat*64-1).strip()
            elif case=="W2":
                expected="Unicode 日本語 汉字 e\u0301".encode()
            elif case=="W2f":
                expected=UNICODE_TEXT
            elif case=="W3":
                expected=b"SHORE"
            elif case=="W4":
                expected=b"line-04-"
            elif case=="W4f":
                expected=frame_row(repeat-1,4)
            elif case=="W5":
                expected=f"V05-{repeat*64-1:07d}".encode()
            else:
                expected=f"updated-a {repeat*8-1:07d}".encode()
            target_rows=[frame_row(repeat-1,y) for y in range(1,41) if y!=8] if case=="W4f" else []
            def correct_screen(screen):
                if case=="W2f":
                    return screen.count(UNICODE_TEXT)==38
                if target_rows:
                    return all(row in screen for row in target_rows)
                return expected in screen
            if not correct_screen(raw):
                (output/"first-marker.txt").write_bytes(raw)
                try:
                    point=tty.wait(lambda screen:marker in screen and correct_screen(screen),1)
                except TimeoutError:
                    pass
                raw=tty.published
            fitted=sizes["runtime"]["size"]==[120,40]
            exact=correct_screen(raw) and app["dsr"]=="1b5b353b3952"
            archive=None
            inner_rows=None
            discarded=None
            if role["product"]=="tmux":
                fields=adapter.run(*adapter.base,"list-clients","-F","#{client_discarded}").split()
                if len(fields)==1 and fields[0].isdigit():
                    discarded=int(fields[0])
            if case=="W2f" and role["product"]=="tmux":
                inner=adapter.run(*adapter.base,"capture-pane","-p","-t","bench:fore",log_output=False)
                (output/"inner-visible.txt").write_bytes(inner)
                inner_rows=inner.count(UNICODE_TEXT)
            if case=="W11" and role["product"]=="tmux":
                history=adapter.run(*adapter.base,"capture-pane","-p","-S","-","-E","-1",
                                    "-t","bench:fore",log_output=False)
                (output/"history.txt").write_bytes(history)
                sequence=re.compile(rb"^00000000:([0-9a-f]{16})\.{37}$",re.M)
                past=[int(x,16) for x in sequence.findall(history)]
                present=[int(x,16) for x in sequence.findall(raw)]
                archive=dict(past=len(past),visible=len(present),ok=bool(past) and
                             past+present==list(range(repeat*8)))
                exact=exact and archive["ok"]
            (output/"visible.txt").write_bytes(raw)
            return dict(case=case,status="PASS" if exact and fitted else
                        "FAIL" if fitted else "INCONCLUSIVE",scope="parser DSR and final visible text",
                        inner=sizes["runtime"]["size"],outer=[tty.console.cols,tty.console.rows],
                        input_bytes=len(data),input_sha256=hash_file(payload),end_ms=(point.time_ns-start)/1e6,
                        observed_end_ns=point.time_ns,pace_ms_per_chunk=pace_ms,chunk_bytes=chunk_bytes,
                        marker_first_ms=(first_frame.time_ns-start)/1e6,
                        writer_ms=(app["written_ns"]-app["started_ns"])/1e6,app=app,
                        expected_visible=expected.decode(),semantic_check=exact,archive=archive,
                        strict_inner_rows=inner_rows,
                        client_discarded_since_attach=discarded,
                        strict_rows_seen=sum(row in raw for row in target_rows) if target_rows else
                            raw.count(UNICODE_TEXT) if case=="W2f" else None)
        finally:
            adapter.close()


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("output",type=Path)
    p.add_argument("--products",nargs="+",choices=roles(),default=["io256","io256-workers","tmux-ancestor","tmux-stable","herdr","tuios","zellij"])
    p.add_argument("--cases",nargs="+",default=["W1","W2","W3","W4","W5","W11"])
    p.add_argument("--repeat",type=int,default=128)
    p.add_argument("--rounds",type=int,default=1)
    p.add_argument("--pace-ms",type=float,default=0,help="application write interval")
    p.add_argument("--chunk-bytes",type=int,default=4096,help="payload bytes per paced write")
    args=p.parse_args()
    if args.rounds<1 or args.repeat<1 or args.pace_ms<0 or args.chunk_bytes<1:
        p.error("positive rounds/repeat and non-negative pacing required")
    args.output.mkdir(parents=True)
    results=[]
    for round_index in range(args.rounds):
        directory=args.output if args.rounds==1 else args.output/f"round-{round_index}"
        labels=args.products if round_index%2==0 else args.products[::-1]
        for case in args.cases:
            for label in labels:
                try:
                    row=execute(roles()[label],case,args.repeat,directory/f"{case}-{label}",
                                args.pace_ms,args.chunk_bytes)
                except (OSError,RuntimeError,IndexError,ValueError) as error:
                    row=dict(case=case,status="INVALID",error=repr(error))
                row.update(product=label,round=round_index)
                results.append(row)
                dump(args.output/"raw.json",results)
                print(case,label,row["status"],row.get("end_ms"),row.get("error",""),flush=True)


if __name__=="__main__":
    main()

