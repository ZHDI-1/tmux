"""N-PTY raw gather calibration, including a deliberately unread pane."""
import argparse
from collections import defaultdict
import hashlib
import json
import os
from pathlib import Path
import pty
import selectors
import subprocess
import sys
import time
import tty

from harness.protocol import BATCH, NS, RECORD, record


def produce(pane,size,at,rate,bg):
    tty.setraw(0,when=tty.TCSANOW)
    for end in range(BATCH,size+1,BATCH):
        due=at+((end//BATCH-1)*bg+pane)*BATCH*NS//rate
        time.sleep(max(0,(due-time.monotonic_ns())/NS))
        data=memoryview(b"".join(record(pane,i) for i in range((end-BATCH)//RECORD,end//RECORD)))
        while data:
            data=data[os.write(1,data):]


def run(panes,rate,seconds,stalled=None):
    selector=selectors.DefaultSelector()
    workers={}
    totals=defaultdict(int)
    sha={n:hashlib.sha256() for n in range(panes)}
    expected=BATCH*max(1,int(seconds*rate)//panes//BATCH)
    start=time.monotonic_ns()+int(.6*NS)
    resources0=time.process_time_ns()
    try:
        for pane in range(panes):
            master,slave=pty.openpty()
            child=subprocess.Popen([sys.executable,"-B","-m","harness.rawcal","--worker",
                str(pane),str(expected),str(start),str(rate),str(panes)],
                stdin=slave,stdout=slave,stderr=subprocess.DEVNULL)
            os.close(slave)
            os.set_blocking(master,False)
            workers[master]=child
            if pane!=stalled:
                selector.register(master,selectors.EVENT_READ,pane)
        limit=start+int((seconds+2)*NS)
        while selector.get_map() and time.monotonic_ns()<limit:
            for key,_ in selector.select(.15):
                fd=key.fd
                pane=key.data
                try:
                    data=os.read(fd,65536)
                except BlockingIOError:
                    continue
                except OSError as error:
                    if error.errno!=5:
                        raise
                    data=b""
                if not data:
                    selector.unregister(fd)
                    continue
                sha[pane].update(data)
                totals[pane]+=len(data)
        observer_cpu_ms=(time.process_time_ns()-resources0)/1e6
        rows=[]
        for pane in range(panes):
            truth=hashlib.sha256()
            for i in range(expected//RECORD):
                truth.update(record(pane,i))
            matches=sha[pane].digest()==truth.digest()
            rows.append(dict(pane=pane,expected=expected,bytes_read=totals[pane],verified=matches))
        return dict(panes=panes,reader_count=1,rate=rate,duration_seconds=seconds,
                    stalled=stalled,observer_cpu_ms=observer_cpu_ms,progress=rows,
                    status="PASS" if all(x["verified"] for x in rows) else "FAIL")
    finally:
        selector.close()
        for fd,child in workers.items():
            os.close(fd)
            if child.poll() is None:
                child.terminate()
            child.wait(timeout=3)


def main():
    if "--worker" in sys.argv:
        produce(*map(int,sys.argv[2:]))
        return
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--panes",type=int,default=15)
    p.add_argument("--bytes-per-second",type=int,default=4*1024*1024)
    p.add_argument("--seconds",type=float,default=3)
    p.add_argument("--stalled-pane",type=int)
    args=p.parse_args()
    print(json.dumps(run(args.panes,args.bytes_per_second,args.seconds,args.stalled_pane),indent=2))


if __name__=="__main__":
    main()

