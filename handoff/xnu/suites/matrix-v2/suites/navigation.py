"""Ordinary TTY navigation and lifecycle operations with tagged app input."""
import argparse
from pathlib import Path
import tempfile

from adapters.products import Adapter
from harness.tty import now
from run import roles
from suites.latency import dump, rows


def exercise(role,out):
    out.mkdir(parents=True)
    with tempfile.TemporaryDirectory(prefix="iob-nav-") as tmp:
        root=Path(tmp)
        mux=Adapter(role["product"],role["binary"],root,out,"nav",120,40,10000,role["workers"])
        actions=[]
        try:
            tty=mux.open(0,role="nav-main")
            mux.run(*mux.base,"new-window","-d","-t","bench","-n","live","--",*mux.app("nav-live"))
            mux.run(*mux.base,"bind-key","|","split-window","-h","--",*mux.app("nav-split"))
            mux.run(*mux.base,"bind-key","X","kill-pane")
            mux.run(*mux.base,"bind-key","N","new-session","-s","added","--",*mux.app("nav-added"))
            mux.ready(["nav-main","nav-live"])
            (root/"nav-busy").touch()

            def check(label,key,target):
                if isinstance(target,bytes):
                    predicate=lambda frame:target in frame
                else:
                    predicate=target
                start=now()
                attempt,ns,count=tty.send(key)
                if count!=len(key):
                    raise RuntimeError((label,"inject incomplete"))
                point=tty.wait(predicate,6)
                actions.append(dict(label=label,scope="ordinary attached TTY",
                                    time_ms=(point.time_ns-start)/1e6,accepted_ns=ns))

            check("hidden-live-next",b"\x02n",lambda s:b"nav-live-nav" in s and b"VERSION-" in s)
            check("key-on-same-busy-pane",b"a",b"KEY-nav-live-nav-61")
            check("previous-window",b"\x02p",b"nav-main-nav")
            check("next-prefix-key",b"b",b"KEY-nav-main-nav-62")
            check("split-pane",b"\x02|",lambda s:b"nav-split-nav" in s and b"nav-main-nav" in s)
            check("split-receives-input",b"c",b"KEY-nav-split-nav-63")
            check("move-focus-left-and-input",b"\x02\x1b[Dd",b"KEY-nav-main-nav-64")
            check("move-focus-right-and-input",b"\x02\x1b[Ce",b"KEY-nav-split-nav-65")
            check("kill-pane",b"\x02X",lambda s:b"nav-split-nav" not in s and b"nav-main-nav" in s)
            check("new-session-under-load",b"\x02N",b"nav-added-nav")
            check("new-session-receives-input",b"f",b"KEY-nav-added-nav-66")
            logs={name:[x["key"] for x in rows(root/f"app-nav-{name}.jsonl")]
                  for name in ("main","split","live","added")}
            expected=dict(main=[98,100],split=[99,101],live=[97],added=[102])
            return dict(status="PASS" if logs==expected else "FAIL",actions=actions,app_keys=logs,
                        expected=expected)
        finally:
            mux.close()


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("output",type=Path)
    names=("io256","io256-workers","tmux-stable","tmux-ancestor")
    p.add_argument("--products",nargs="+",default=names,choices=names)
    p.add_argument("--rounds",type=int,default=3)
    args=p.parse_args()
    args.output.mkdir(parents=True)
    result=[]
    for r in range(args.rounds):
        order=args.products if r%2==0 else args.products[::-1]
        for name in order:
            try:
                row=exercise(roles()[name],args.output/f"{r}-{name}")
            except (OSError,RuntimeError,ValueError) as error:
                row=dict(status="INVALID",exception=repr(error))
            result.append(dict(row,role=name,round=r))
            print(name,r,row["status"],row.get("exception",""),flush=True)
            dump(args.output/"raw.json",result)


if __name__=="__main__":
    main()
