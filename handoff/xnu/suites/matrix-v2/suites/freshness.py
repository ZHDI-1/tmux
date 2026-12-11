"""A03 visible W5 with two independently sized, same-client tmux panes."""
import argparse
from dataclasses import asdict
from pathlib import Path
from statistics import median
import tempfile

from adapters.products import Adapter
from harness.protocol import NS, foreground, scored_quantile, tail_intervals
from harness.tty import now
from run import roles
from suites.latency import dump, jsonl, rows
from workloads.program import version_text, wait_until


def test(role, out, seconds, hz, seed, stale, idle):
    out.mkdir(parents=True)
    with tempfile.TemporaryDirectory(prefix="iob-visible-") as temp:
        root=Path(temp)
        token=f"{seed:08x}"
        mux=Adapter(role["product"],role["binary"],root,out,token,120,40,10000,role["workers"])
        try:
            tty=mux.open(1,visible=True)
            sizes=mux.ready(["fg","freshness"])
            tty.wait(lambda s:b"WAITING-FRESHNESS" in s,4)
            region=44
            payloads={version_text(token,v):v for v in range(1,seconds*hz+1)}
            published=[]
            violations=[]

            def watch(lines,point):
                if len(lines)<=region:
                    return
                line=lines[region].strip()
                if line.startswith(b"W5-"):
                    version=payloads.get(line)
                    if not version or (published and version<published[-1]["version"]):
                        violations.append(dict(text=line.hex(),**asdict(point)))
                    elif not published or version>published[-1]["version"]:
                        published.append(dict(version=version,**asdict(point)))

            with tty.condition:
                tty.screen_watch=watch
            start=now()+400_000_000
            dump(root/"start.json",dict(start_ns=start,versions=0 if idle else seconds*hz,
                  interval_ns=NS//hz,stale=stale))
            keys=[]
            for number,(delta,key) in enumerate(foreground(seed,seconds)):
                due=start+delta
                wait_until(due)
                attempt,accepted,count=tty.send(bytes([key]),due+NS)
                keys.append(dict(probe_id=number,key=key,scheduled_ns=due,attempt_ns=attempt,
                    accepted_ns=accepted,accepted_bytes=count,deadline_ns=due+NS))
            wait_until(start+seconds*NS+NS)
            with tty.condition:
                tty.screen_watch=None
                acknowledgements=dict(tty.acks)
            end=now()
            written=rows(root/"app-freshness.jsonl")
            application={entry["sequence"]:entry for entry in rows(root/"app-fg.jsonl")}
            for key in keys:
                ack=acknowledgements.get(key["probe_id"])
                rx=application.get(key["probe_id"])
                key["visible_ns"]=(ack[1].time_ns if ack and rx and
                    ack[0]==rx["key"]==key["key"] and ack[1].time_ns>=rx["received_ns"] else None)
                key["observed_until_ns"]=end
            for event in written:
                hit=next((x for x in published if x["version"]>=event["version"]),None)
                event.update(visible_ns=hit["time_ns"] if hit else None,
                    published_version=hit["version"] if hit else None,
                    read_batch_id=hit["batch_id"] if hit else None,
                    deadline_ns=event["planned_ns"]+50_000_000,observed_until_ns=end)
            dump(out/"topology.json",dict(outer=[120,81],inner=sizes,region_row_1based=45,
                 workload="W5 fixed sparse region",hz=hz,seed=seed))
            jsonl(out/"foreground.jsonl",keys)
            jsonl(out/"freshness.jsonl",written)
            jsonl(out/"freshness-publications.jsonl",published)
            jsonl(out/"freshness-violations.jsonl",violations)
            missing=sum(x["visible_ns"] is None for x in written)
            slow=sum(x["visible_ns"] is None or x["visible_ns"]>x["deadline_ns"] for x in written)
            key_missing=sum(x["visible_ns"] is None for x in keys)
            stalls,longest=tail_intervals([dict(x,scheduled_ns=x["planned_ns"]) for x in written],50_000_000)
            latency=[(x["visible_ns"]-x["produced_ns"])/1e6 for x in written if x["visible_ns"] is not None]
            matching=(all(s["size"]==[120,40] for s in sizes.values()) and
                      len(written)==(0 if idle else seconds*hz) and not tty.failure)
            return dict(status="INVALID" if not matching else
                        "FAIL" if violations or missing or key_missing or slow else "PASS",
                        planned_versions=len(written),distinct_presented=len(published),missing=missing,
                        above_50ms=slow,identity_violations=len(violations),foreground_events=len(keys),
                        foreground_missing=key_missing,foreground_p99_ms=scored_quantile(keys,.99),
                        generated_to_visible_median_ms=median(latency) if latency else None,
                        scheduled_to_visible_max_ms=max(((x["visible_ns"]-x["planned_ns"])/1e6
                           for x in written if x["visible_ns"] is not None),default=None),
                        stalls=stalls,longest_excess_ms=longest,stale_fixture=stale)
        finally:
            (root/"stop").touch()
            mux.close()


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("output",type=Path)
    p.add_argument("--products",nargs="+",choices=("io256","io256-workers","tmux-stable","tmux-ancestor"),
                   default=("io256","io256-workers","tmux-stable","tmux-ancestor"))
    p.add_argument("--seconds",type=int,default=7)
    p.add_argument("--hz",type=int,default=25)
    p.add_argument("--stale",action="store_true")
    args=p.parse_args()
    if args.seconds<1 or args.hz<1:
        p.error("positive duration and rate required")
    args.output.mkdir(parents=True)
    result=[]
    for name in args.products:
        for flavor in ("loaded","idle") if not args.stale else ("loaded",):
            try:
                row=test(roles()[name],args.output/f"{name}-{flavor}",args.seconds,args.hz,256,
                         args.stale,flavor=="idle")
            except (OSError,RuntimeError,ValueError) as exc:
                row=dict(status="INVALID",reason=repr(exc))
            result.append(dict(row,role=name,flavor=flavor))
            print(result[-1],flush=True)
            dump(args.output/"raw.json",result)


if __name__=="__main__":
    main()
