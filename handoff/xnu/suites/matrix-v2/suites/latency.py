"""A01/A03, with paired hidden background progress and an attached TTY."""
from bisect import bisect_right
from collections import defaultdict
import json
from pathlib import Path
import shutil
import tempfile
import time

from adapters.products import Adapter
from harness.protocol import NS, checkpoints, foreground, order_stat, scored_quantile, tail_intervals, writes
from harness.tty import now
from instrumentation.proc import sample
from workloads.program import wait_until


def dump(path,value):
    tmp=path.with_suffix(".pending")
    tmp.write_text(json.dumps(value,indent=2)+"\n")
    tmp.replace(path)


def rows(path):
    if not path.exists():
        return []
    return [json.loads(x) for x in path.read_text().splitlines() if x]


def jsonl(path,values):
    with path.open("w") as f:
        for value in values:
            f.write(json.dumps(value,separators=(",",":"))+"\n")


def weighted_debt(plan, ack, first, end):
    edges=sorted({first,end,*[t for t,_ in plan if first<t<end],
                  *[t for t,_ in ack if first<t<end]})
    plans=[t for t,_ in plan]
    replies=[t for t,_ in ack]
    lengths=defaultdict(int)
    for a,b in zip(edges,edges[1:]):
        i=bisect_right(plans,a)-1
        j=bisect_right(replies,a)-1
        lengths[(plan[i][1] if i>=0 else 0)-(ack[j][1] if j>=0 else 0)]+=b-a
    acc=0
    for size,span in sorted(lengths.items()):
        acc+=span
        if 2*acc>=end-first:
            return size


def progress(root,out,config,geometry):
    rate=config["rate"]
    start=config["start_ns"]-config["warmup_ns"]
    duration=config["duration_ns"]+config["warmup_ns"]
    end=start+duration
    results=[]
    records=[]
    for n in range(config["streams"]):
        args=n,config["streams"],rate,duration,config["phase"]
        plan=[(start+t,x) for t,x in writes(*args)]
        expected=[(start+t,x) for t,x in checkpoints(*args)]
        events=rows(root/f"app-{n}.jsonl")
        written={r["offset"]:r for r in events if r["kind"]=="written"}
        confirmed={r["offset"]:r for r in events if r["kind"]=="confirmed"}
        replies=sorted((r["confirmed_ns"],offset) for offset,r in confirmed.items())
        episodes=[]
        for due,offset in expected:
            reply=confirmed.get(offset)
            item=dict(pane_id=n,checkpoint_id=len(episodes),payload_offset=offset,planned_ns=due,
                      written_ns=written.get(offset,{}).get("written_ns"),
                      confirmed_ns=reply["confirmed_ns"] if reply else None,
                      layer="inner-DSR-validated" if reply else None)
            records.append(item)
            episodes.append(item)
        last=plan[-1][1] if plan else 0
        lag=[(r["confirmed_ns"]-r["planned_ns"])/1e6 for r in episodes
             if r["confirmed_ns"] and r["planned_ns"]>=config["start_ns"]]
        gaps=[(b[0]-a[0])/1e6 for a,b in zip(replies,replies[1:])]
        window=30*NS
        debt=None
        if config["duration_ns"]>=2*window and replies:
            left=weighted_debt(plan,replies,config["start_ns"],config["start_ns"]+window)
            right=weighted_debt(plan,replies,end-window,end)
            debt=right-left
        results.append(dict(pane=n,planned=last,written=max(written,default=0),
             confirmed=max(confirmed,default=0),checkpoints=len(expected),
             checkpoint_missing=sum(r["confirmed_ns"] is None for r in episodes),
             wrong_replies=sum(x["kind"]=="bad-reply" for x in events),
             max_checkpoint_lag_ms=max(lag,default=None),max_confirmation_gap_ms=max(gaps,default=None),
             debt_growth=debt,
             max_payload_span=max((b[1]-a[1] for a,b in zip(expected,expected[1:])),default=0),
             max_planned_gap_ms=max(((b[0]-a[0])/1e6 for a,b in zip(expected,expected[1:])),default=0)))
        jsonl(out/f"producer-{n}.jsonl",events)
    jsonl(out/"progress.jsonl",records)
    return results


def run(role,out,seed,streams,rate,seconds,warmup,cols,lines,history,phase,
        drain=1,fault_delay_ms=0,trace=False):
    out.mkdir(parents=True)
    token=f"{seed:08x}"
    with tempfile.TemporaryDirectory(prefix="iob-") as temp:
        root=Path(temp)
        adapter=Adapter(role["product"],role["binary"],root,out,token,cols,lines,history,role["workers"])
        if trace and role["product"]=="tmux":
            adapter.env["TMUX_IO_TRACE"]=str(root/"path-trace")
        try:
            client=adapter.open(streams)
            ports=adapter.ready(["fg",*range(streams)])
            if not client.target or client.target[0]+34>client.console.rows:
                raise RuntimeError(("probe rows unavailable",client.target))
            controlled=all(p["size"]==[cols,lines] for p in ports.values())
            dump(out/"topology.json",dict(panes=ports,outer=[client.console.cols,client.console.rows],
                 visible_panes=["fg"],control_clients=0,requested_inner=[cols,lines],
                 observed_probe_region=client.target,matched_geometry=controlled))
            start=now()+450_000_000+int(warmup*NS)
            config=dict(start_ns=start,warmup_ns=int(warmup*NS),duration_ns=int(seconds*NS),
                        streams=streams,rate=rate,phase=phase,drain_ns=int(drain*NS),
                        fault_delay_ms=fault_delay_ms)
            dump(root/"start.json",config)
            dump(out/"schedule.json",dict(config,seed=seed,
                     foreground=[dict(probe_id=i,scheduled_ns=start+t,key=k)
                                  for i,(t,k) in enumerate(foreground(seed,seconds))]))
            wait_until(start-90_000_000)
            before=sample(root,client.pid)
            events=[]
            for i,(due,key) in enumerate(foreground(seed,seconds)):
                target=start+due
                wait_until(target)
                attempt,accepted,count=client.send(bytes([key]),target+NS)
                events.append(dict(probe_id=i,scheduled_ns=target,key=key,attempt_ns=attempt,
                                   accepted_ns=accepted,accepted_bytes=count,deadline_ns=target+NS))
            wait_until(start+config["duration_ns"]+max(NS,config.get("drain_ns",0)))
            after=sample(root,client.pid)
            end=now()
            received=rows(root/"app-fg.jsonl")
            actual={x["sequence"]:x for x in received}
            with client.condition:
                visible=dict(client.acks)
            wrong=0
            missing=0
            for event in events:
                i=event["probe_id"]
                obs=visible.get(i)
                rx=actual.get(i)
                event.update(observed_until_ns=end,received_ns=None,reply_ns=None,visible_ns=None,
                             batch_id=None,timer_event_id=None)
                if rx:
                    event.update(received_ns=rx["received_ns"],reply_ns=rx["reply_ns"])
                if (rx and rx["key"]!=event["key"]) or (obs and obs[0]!=event["key"]):
                    wrong+=1
                elif rx and obs and obs[1].time_ns>=rx["received_ns"]>=event["scheduled_ns"]:
                    point=obs[1]
                    event.update(visible_ns=point.time_ns,batch_id=point.batch_id,
                                 last_byte_offset=point.offset,timer_event_id=point.timer_event_id)
                if event["visible_ns"] is None:
                    missing+=1
                event["outcome"]=("missing" if event["visible_ns"] is None else
                    "late" if event["visible_ns"]>event["deadline_ns"] else "on-time")
            jsonl(out/"foreground.jsonl",events)
            jsonl(out/"application.jsonl",received)
            jsonl(out/"resources.jsonl",[dict(time_ns=start,phase="before",processes=before),
                                       dict(time_ns=end,phase="after",processes=after)])
            stats=progress(root,out,config,ports)
            (root/"stop").touch()
            results={
                "planned":len(events),"received":len(received),
                "accepted":sum(e["accepted_bytes"]==1 for e in events),
                "confirmed":len(events)-missing,
                "timeout":sum(e["outcome"]!="on-time" for e in events),
                "delivered_within_10ms":sum(e["visible_ns"] is not None and
                          0<=e["visible_ns"]-e["scheduled_ns"]<=10_000_000 for e in events),
                "late":sum(e["outcome"]=="late" for e in events),
                "wrong":wrong,"unexpected":max(0,len(received)-len(events)),
                "observer":dict(bytes=client.offset,batches=client.serial,
                    queue_peak=client.highwater,max_interread_gap_ns=client.max_gap_ns,
                    max_observer_lag_ns=client.max_processing_lag_ns,error=client.failure),
                "matched_geometry":controlled,"geometry":ports,
                "progress":stats,"scope":"headless-published-vt",
            }
            for p in (.5,.95,.99,.999,1):
                results[f"p{p*100:g}_ms"]=scored_quantile(events,p)
            results["accept_to_visible_p99_ms"]=order_stat([
                (e["visible_ns"]-e["accepted_ns"])/1e6 for e in events
                if e["accepted_ns"] is not None and e["visible_ns"] is not None],.99)
            results["attempt_lateness_p99_ms"]=order_stat([
                (e["attempt_ns"]-e["scheduled_ns"])/1e6 for e in events],.99)
            results["slow_50ms"]=sum(e["visible_ns"] is None or
                e["visible_ns"]-e["scheduled_ns"]>50_000_000 for e in events)
            results["stall_count"],results["longest_stall_ms"]=tail_intervals(events,50_000_000)
            budget_ms=5 if streams==0 else 10
            under_budget=sum(e["visible_ns"] is not None and
                       e["visible_ns"]-e["scheduled_ns"]<=budget_ms*1e6 for e in events)
            results.update(p99_budget_ms=budget_ms,within_p99_budget=under_budget)
            if client.failure:
                status,reason="INVALID","OBSERVER"
            elif not controlled:
                status,reason="INCONCLUSIVE","TOPOLOGY"
            elif wrong or results["unexpected"]:
                status,reason="FAIL","INPUT_IDENTITY"
            elif results["timeout"]:
                status,reason="FAIL","RESPONSE_DEADLINE"
            elif len(events)<10_000:
                status,reason="INCONCLUSIVE","SHORT_SCREENING"
            else:
                status=("PASS" if under_budget>=.99*len(events) else "FAIL")
                reason="EMPIRICAL_PER_RUN_P99"
            results.update(status=status,status_reason=reason)
            if rate:
                reasons=[]
                if results["delivered_within_10ms"]<.99*len(events) or results["timeout"]:
                    reasons.append("FOREGROUND")
                for s in stats:
                    if s["written"]<s["planned"] or s["confirmed"]<s["planned"] or s["checkpoint_missing"]:
                        reasons.append(f"INCOMPLETE_PANE_{s['pane']}")
                    if s["wrong_replies"]:
                        reasons.append(f"CHECKPOINT_IDENTITY_PANE_{s['pane']}")
                    if (s["debt_growth"] is not None and s["debt_growth"]>s["max_payload_span"]):
                        reasons.append(f"DEBT_PANE_{s['pane']}")
                    if ((s["max_checkpoint_lag_ms"] or 0)>2000 or
                        (s["max_confirmation_gap_ms"] or 0)>s["max_planned_gap_ms"]+2000):
                        reasons.append(f"CHECKPOINT_LATE_PANE_{s['pane']}")
                results["capacity"]=("INVALID" if status=="INVALID" else
                    "INCONCLUSIVE" if not controlled or seconds<180 or warmup<30 or drain<5
                    else "FAIL" if reasons else "PASS")
                results["capacity_reasons"]=reasons
            return results
        finally:
            adapter.close()
            if trace:
                target=out/"diagnostics"
                target.mkdir(exist_ok=True)
                for path in root.glob("path-trace.*"):
                    shutil.copy2(path,target/path.name)

