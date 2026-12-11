"""Ordinary-client bracketed paste and application VT query probes."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import tempfile
import time

from adapters.products import Adapter
from harness.protocol import NS
from harness.tty import now
from run import roles
from suites.latency import dump, rows


def run_product(role,output):
    output.mkdir(parents=True)
    with tempfile.TemporaryDirectory(prefix="iop-") as temp:
        root=Path(temp)
        adapter=Adapter(role["product"],role["binary"],root,output,"ioops",120,40,10000,role["workers"])
        try:
            tty=adapter.open(0,role="io")
            sizes=[]
            for count in (31,4096,32768,262144):
                data=(b"R!29c~[io256]"*((count+11)//12))[:count]
                assert len(data)==count
                start=now()
                _,accepted,written=tty.send(b"\x1b[200~"+data+b"\x1b[201~",start+4*NS)
                try:
                    point=tty.wait(lambda s: f"PASTE-ioops-{count:06d}".encode() in s,4)
                except TimeoutError:
                    sizes.append(dict(status="UNSUPPORTED" if count==31 else "FAIL",
                                     reason="no bracketed-paste acknowledgement",
                                     requested=count,accepted_bytes=written))
                    break
                deadline=time.monotonic()+2
                while not (replies:=rows(root/"app-io.jsonl")) or len(replies)<=len(sizes):
                    if time.monotonic()>=deadline:
                        raise TimeoutError("app paste side channel missing")
                    time.sleep(.01)
                reply=replies[len(sizes)]
                correct=(reply["bytes"]==count and
                         reply["sha256"]==hashlib.sha256(data).hexdigest())
                sizes.append(dict(status="PASS" if correct else "FAIL",requested=count,
                     accepted_bytes=written,accepted_ms=(accepted-start)/1e6 if accepted else None,
                     receive_ms=(reply["received_ns"]-start)/1e6,
                     visible_ms=(point.time_ns-start)/1e6,sha256=reply["sha256"]))
            fixture={
                "CPR":("1b5b353b39481b5b366e",rb"\x1b\[5;9R"),
                "OSC10":("1b5d31303b3f07",rb"\x1b\]10;rgb:[0-9a-fA-F/]+(?:\x07|\x1b\\)"),
                "OSC11":("1b5d31313b3f07",rb"\x1b\]11;rgb:[0-9a-fA-F/]+(?:\x07|\x1b\\)"),
                "DECRQM":("1b5b3f323030342470",rb"\x1b\[\?2004;1\$y"),
            }
            responses=[]
            for i,(name,(cmd,expected)) in enumerate(fixture.items(),1):
                dump(root/"query.json",dict(generation=i,hex=cmd))
                deadline=time.monotonic()+3
                reply=None
                while time.monotonic()<deadline:
                    reply=next((item for item in rows(root/"app-io.jsonl")
                                if item.get("generation")==i),None)
                    if reply:
                        break
                    time.sleep(.015)
                if not reply:
                    responses.append(dict(query=name,status="INVALID",error="app observer timed out"))
                    continue
                raw=bytes.fromhex(reply["hex"])
                expected_match=bool(re.fullmatch(expected,raw))
                responses.append(dict(query=name,reply=reply["hex"],
                      status="PASS" if expected_match else "FAIL" if raw else "UNSUPPORTED",
                      round_trip_ms=(reply["end_ns"]-reply["query_ns"])/1e6 if raw else None))
            (output/"app.jsonl").write_bytes((root/"app-io.jsonl").read_bytes())
            return dict(paste=sizes,query=responses,scope="app reply or OSC acknowledgement on outer PTY")
        finally:
            adapter.close()


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("output",type=Path)
    p.add_argument("--products",nargs="+",choices=roles(),default=list(roles()))
    args=p.parse_args()
    args.output.mkdir(parents=True)
    results={}
    for key in args.products:
        try:
            results[key]=run_product(roles()[key],args.output/key)
        except (OSError,RuntimeError,ValueError) as error:
            results[key]={"status":"INVALID","error":repr(error)}
        print(key,results[key],flush=True)
        dump(args.output/"raw.json",results)


if __name__=="__main__":
    main()

