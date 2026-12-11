"""Replay one latency run's raw stream and check recorded visibility."""
import argparse
import json
from pathlib import Path

from harness.vt import ReferenceVT, acks_in_region
from suites.latency import rows


def replay(path):
    topology=json.loads((path/"topology.json").read_text())
    token=f"{json.loads((path/'schedule.json').read_text())['seed']:08x}".encode()
    model=ReferenceVT(*topology["outer"])
    region=topology["observed_probe_region"]
    found={}
    def published(point):
        for number,key in acks_in_region(model,region,token):
            found.setdefault(number,(key,point))
    try:
        end=0
        previous=0
        with (path/"tty_stream.bin").open("rb") as stream:
            for batch in rows(path/"tty_reads.jsonl"):
                assert batch["off"]==end and batch["read_ns"]>=previous
                data=stream.read(batch["end"]-end)
                assert len(data)==batch["end"]-end
                model.ingest(data,batch["batch_id"],batch["read_ns"],published)
                end=batch["end"]
                previous=batch["read_ns"]
            assert not stream.read(1)
        for event in rows(path/"tty_timers.jsonl"):
            if event["time_ns"]>previous:
                model.advance(event["time_ns"],published)
    finally:
        model.close()
    checked=0
    mismatches=[]
    for e in rows(path/"foreground.jsonl"):
        actual=found.get(e["probe_id"])
        expected=(e["visible_ns"],e["batch_id"],e.get("last_byte_offset"),e["timer_event_id"])
        if actual is None:
            position=(None,None,None,None)
        else:
            key,p=actual
            position=(p.time_ns,p.batch_id,p.offset,p.timer_event_id)
            if key!=e["key"]:
                mismatches.append(dict(probe=e["probe_id"],error="key"))
        if expected!=position:
            mismatches.append(dict(probe=e["probe_id"],online=expected,offline=position))
        checked+=1
    return {"checked":checked,"mismatches":mismatches,"read_bytes":end}


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("runs",nargs="+",type=Path)
    args=p.parse_args()
    results={str(path):replay(path) for path in args.runs}
    print(json.dumps(results,indent=2))
    return bool(any(item["mismatches"] for item in results.values()))


if __name__=="__main__":
    raise SystemExit(main())

