#!/usr/bin/env python3
"""io256 terminal benchmark, with isolated adapters and reproducible profiles."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import random
import sys

BASE=Path(__file__).resolve().parent
REPO=BASE.parents[1]
sys.path.insert(0,str(BASE))
from suites import latency
from suites.latency import dump
from adapters.products import UnsupportedTopology
from instrumentation.proc import limited_cgroup


def hash_file(path):
    with Path(path).open("rb") as f:
        return hashlib.file_digest(f,"sha256").hexdigest()


def roles():
    default_fork=REPO/"audit/tmux-integration-20261127/history-perf-build/tmux"
    result={
      "direct":dict(product="direct",binary=sys.executable,version="Direct PTY / Python "+platform.python_version(),workers=0),
      "io256":dict(product="tmux",binary=str(default_fork),version="4960cdd3",workers=0,grid_memory=True),
      "io256-workers":dict(product="tmux",binary=str(default_fork),version="4960cdd3",workers=1,grid_memory=True),
      "tmux-ancestor":dict(product="tmux",binary=str(BASE/"tmux-matrix-ancestor/tmux"),version="8198ef34",workers=0),
      "tmux-stable":dict(product="tmux",binary=str(BASE/"tmux-matrix-stable/tmux"),version="3.8 / 7f2a35ad",workers=0),
      "herdr":dict(product="herdr",binary=str(BASE/"bin/herdr"),version="0.9.5",workers=0),
      "tuios":dict(product="tuios",binary=str(BASE/"bin/tuios"),version="0.13.3 (Go)",workers=0),
      "zellij":dict(product="zellij",binary=str(BASE/"bin/zellij"),version="0.46.1 (musl)",workers=0),
    }
    for label,role in result.items():
        variable=label.removesuffix("-workers").replace("-","_").upper()
        key=f"IO256_BENCH_{variable}_BIN"
        if key in os.environ:
            role["binary"]=str(Path(os.environ[key]).expanduser().resolve())
            role["version"]=os.environ.get(f"IO256_BENCH_{variable}_VERSION","user build")
    return result


def run(args):
    if args.profile == "smoke":
        seconds,warm,rounds=2,0,1
        cases=[("local",0,0),("fanout",1,4<<20)]
    elif args.profile == "screen":
        seconds,warm,rounds=12,2,2
        cases=[("local",0,0)]
        for n in (1,3,7,15,31):
            cases.extend([("fanout",n,4<<20),("per-pane",n,n*(256<<10))])
    elif args.profile == "capacity":
        seconds,warm,rounds=180,30,1
        cases=[("capacity",15,r<<20 if r else 512<<10) for r in (0,1,2,4,8,16,32,64)]
    else:
        seconds,warm,rounds=30,3,3
        cases=[("local",0,0),("fanout",3,4<<20),("per-pane",15,15*(256<<10))]
    if args.only:
        cases=[case for case in cases if case[0] in args.only]
    if args.case:
        cases=[(kind,int(n),int(rate)) for kind,n,rate in (x.split(":") for x in args.case)]
    seconds=seconds if args.seconds is None else args.seconds
    warm=warm if args.warmup is None else args.warmup
    rounds=rounds if args.rounds is None else args.rounds
    if seconds<1 or warm<0 or rounds<1 or not cases:
        raise ValueError("No valid experiment specification")
    if args.arm=="loaded" and not any(rate and n for _,n,rate in cases):
        raise ValueError("Loaded arm needs a positive aggregate byte rate and background pane count")
    memory_scope=None
    if args.arm!="idle" and any(rate >= 32<<20 for _,_,rate in cases):
        scope,limit=limited_cgroup(4<<30)
        memory_scope={"path":str(scope),"memory_max":limit}
    products=roles()
    labels=args.products or list(products)
    for label in labels:
        role=products[label]
        if Path(role["binary"]).exists():
            role["sha256"]=hash_file(role["binary"])
    base=args.output.resolve()
    base.mkdir(parents=True)
    config=dict(protocol="io256-bench/1.0-pilot",profile=args.profile,seed=args.seed,
                gate="exploratory-pilot",probes_per_second=10,mono_clock="CLOCK_MONOTONIC",
                seconds=seconds,warmup=warm,rounds=rounds,cases=cases,
                drain_seconds=5 if args.profile=="capacity" else 1,
                fault_delay_ms=args.fault_delay_ms,
                traced=args.trace,arm=args.arm,memory_scope=memory_scope,
                rows=40,cols=120,history_limit=10000,
                term="xterm-256color",libvterm_soname="libvterm.so.0",
                libvterm_rpm=os.popen("rpm -q libvterm").read().strip(),
                reference_sync_timeout_ns=1_000_000_000,
                host=platform.uname()._asdict(),affinity=sorted(os.sched_getaffinity(0)),
                loadavg=os.getloadavg(),roles={name:products[name] for name in labels})
    dump(base/"manifest.json",config)
    orders=random.Random(args.seed)
    results=[]
    for index in range(rounds):
        for case,n,rate in cases:
            order=labels[:]
            orders.shuffle(order)
            for label in order:
                if n and label=="direct":
                    continue
                role=products[label]
                pair=f"{case}-{n}-{rate}-{index}-{label}"
                variations=[("loaded",rate),("idle",0)] if rate else [("idle",0)]
                if (index+args.seed)%2:
                    variations.reverse()
                for flavor,offered in variations:
                    if args.arm!="both" and flavor!=args.arm:
                        continue
                    out=base/f"{pair}-{flavor}"
                    seed=args.seed+index
                    row=dict(role=label,case=case,pair_id=pair,rate=offered,streams=n,
                             flavor=flavor,round=index,seed=seed,run_id=out.name)
                    try:
                        if "sha256" not in role:
                            raise FileNotFoundError(role["binary"])
                        status=latency.run(role,out,seed,n,offered,seconds,warm,120,40,
                                           10000,args.phase,config["drain_seconds"],args.fault_delay_ms,args.trace)
                        row.update(status)
                    except (OSError, RuntimeError, ValueError) as error:
                        row.update(status="NOT RUN" if "sha256" not in role else
                                   "UNSUPPORTED" if isinstance(error,UnsupportedTopology) else "INVALID",
                                   exception=repr(error))
                        out.mkdir(parents=True,exist_ok=True)
                    dump(out/"result.json",row)
                    artifacts={name:hash_file(out/name) for name in
                               ("tty_stream.bin","tty_reads.jsonl","schedule.json",
                                "foreground.jsonl","progress.jsonl") if (out/name).is_file()}
                    dump(out/"manifest.json",dict(protocol=config["protocol"],case_id={
                         "local":"A01-LOCAL-v1","fanout":"A03-FANOUT-v1",
                         "per-pane":"A03-PER-PANE-v1",
                         "capacity":"A03-CAPACITY-W1-v1"}.get(case,case),
                         run_id=out.name,pair_id=pair,build=role,hashes=artifacts,
                         phase=args.phase,seed=seed))
                    results.append(row)
                    dump(base/"raw.json",results)
                    print(label,case,n,flavor,row["status"],row.get("p99_ms"),row.get("exception",""),flush=True)
    pairs={}
    for x in results:
        pairs.setdefault(x["pair_id"],{})[x["flavor"]]=x
    summary=[]
    for key,pair in pairs.items():
        if pair.keys()!={"loaded","idle"}:
            continue
        a,b=pair["loaded"],pair["idle"]
        x,y=a.get("p99_ms"),b.get("p99_ms")
        comparable=bool(x is not None and y and a.get("matched_geometry") and b.get("matched_geometry")
                     and all(r["status"] not in ("INVALID","FAIL") and r.get("confirmed")==r.get("planned")
                             for r in (a,b)))
        summary.append(dict(pair_id=key,loaded_p99_ms=x,idle_p99_ms=y,
                         delta_ms=x-y if comparable else None,ratio=x/y if comparable else None,
                         min_progress=min([s["confirmed"]/s["planned"] for s in a.get("progress",[])
                                            if s["planned"]],default=None)))
    dump(base/"isolation.json",summary)
    dump(base/"summary.json",dict(runs=len(results),status_counts={key:sum(r["status"]==key for r in results)
         for key in sorted({x["status"] for x in results})}))


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("output",type=Path)
    p.add_argument("--profile",choices=("smoke","screen","core","capacity"),default="core")
    p.add_argument("--products",nargs="+",choices=roles())
    p.add_argument("--only",nargs="+")
    p.add_argument("--case",action="append",help="override an axis with kind:background_count:aggregate_bytes_per_second")
    p.add_argument("--seconds",type=float)
    p.add_argument("--warmup",type=float)
    p.add_argument("--rounds",type=int)
    p.add_argument("--seed",type=int,default=256)
    p.add_argument("--phase",choices=("staggered","synchronous"),default="staggered")
    p.add_argument("--arm",choices=("both","loaded","idle"),default="both",
                   help="select a single arm for a supplemental run; paired by default")
    p.add_argument("--fault-delay-ms",type=int,default=0,
                   help="observer diagnostic: delay one inner application reply in twenty")
    p.add_argument("--trace",action="store_true",help="independent io256 path-counter run")
    run(p.parse_args())

if __name__=="__main__":
    main()

