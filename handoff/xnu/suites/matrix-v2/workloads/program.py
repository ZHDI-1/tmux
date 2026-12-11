#!/usr/bin/env python3
"""Inner PTY probe, open-loop producers and deterministic history fixture."""
import json
import hashlib
import os
from pathlib import Path
import re
import select
import sys
import threading
import time
import tty

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from harness.protocol import ACK_SLOTS, BATCH, CHECKPOINT, NS, RECORD, ack, checkpoints, record, writes


def clock():
    return time.monotonic_ns()


def wait_until(target):
    delay = target-clock()
    if delay > 0:
        time.sleep(delay/NS)


def full_write(data):
    b = memoryview(data)
    while b:
        b = b[os.write(1,b):]


def jsonl(file, event):
    file.write(json.dumps(event,separators=(",",":"))+"\n")


def settings(root):
    launch = root / "start.json"
    while not launch.exists():
        time.sleep(.003)
    return json.loads(launch.read_text())


def foreground(root, token, file):
    full_write(b"\x1b[2J\x1b[HREADY-"+token.encode())
    count = 0
    delay_ms = None
    while data := os.read(0, 4096):
        received = clock()
        if delay_ms is None:
            launch=root/"start.json"
            delay_ms=json.loads(launch.read_text()).get("fault_delay_ms",0) if launch.exists() else 0
        for key in data:
            if delay_ms and count%20==0:
                time.sleep(delay_ms/1000)
            row = 3 + count % ACK_SLOTS
            request = ack(token, count, key)
            full_write(f"\x1b[{row};1H".encode() + request)
            jsonl(file,dict(sequence=count,key=key,row=row,received_ns=received,
                            reply_ns=clock()))
            count += 1


def history(root, token, file):
    marker = root / "history-command.json"
    generation = 0
    offset = 0
    full_write(b"\x1b[2J\x1b[HREADY-"+token.encode())
    while True:
        if select.select([0],[],[],0)[0]:
            for key in os.read(0,4096):
                if key==ord("~"):
                    full_write(b"\x1b[3;1H\x1b[KLIVE-"+token.encode())
        if not marker.exists():
            time.sleep(.005)
            continue
        command = json.loads(marker.read_text())
        if command["generation"] <= generation:
            time.sleep(.005)
            continue
        generation = command["generation"]
        start = clock()
        if generation==1:
            full_write(b"\x1b[H\x1b[K")
        for pos in range(offset,offset+command["rows"],128):
            stop = min(pos+128,offset+command["rows"])
            full_write(b"".join(record(0,i) for i in range(pos,stop)))
        offset += command["rows"]
        full_write(f"HISTORY-{token}-{offset:09d}".encode())
        full_write(b"\r\n")
        jsonl(file,dict(generation=generation,offset=offset,start_ns=start,
                        written_ns=clock()))


def producer(root, pane, file):
    config = settings(root)
    base = config["start_ns"]-config["warmup_ns"]
    duration = config["duration_ns"]+config["warmup_ns"]
    args = pane, config["streams"], config["rate"], duration, config["phase"]
    checks = iter(checkpoints(*args))
    next_check = next(checks,None)
    pending = []
    lock = threading.Lock()
    done = threading.Event()
    size = os.get_terminal_size(1)
    cpr = re.compile(rb"\x1b\[(\d+);(\d+)R")

    def receive():
        data = b""
        while not done.is_set():
            if not select.select([0],[],[],.05)[0]:
                continue
            received = clock()
            chunk = os.read(0,4096)
            if not chunk:
                return
            data += chunk
            while (hit := cpr.search(data)) is not None:
                with lock:
                    point = pending.pop(0) if pending else None
                    jsonl(file,dict(kind="confirmed" if point is not None and
                                    tuple(map(int,hit.groups())) == (size.lines,1) else "bad-reply",
                                    pane=pane,offset=point,
                                    confirmed_ns=received,cpr=hit[0].decode()))
                data = data[hit.end():]
            data = data[-128:]

    reader = threading.Thread(target=receive,daemon=True)
    reader.start()
    for due,end in writes(*args):
        wait_until(base+due)
        attempt = clock()
        full_write(b"".join(record(pane,i) for i in range((end-BATCH)//RECORD,end//RECORD)))
        written = clock()
        with lock:
            jsonl(file,dict(kind="written",pane=pane,offset=end,
                            planned_ns=base+due,attempt_ns=attempt,written_ns=written))
            query = next_check is not None and next_check[1] == end
            if query:
                next_check = next(checks,None)
                jsonl(file,dict(kind="checkpoint",pane=pane,offset=end,
                                planned_ns=base+due,requested=not pending))
                if not pending:
                    pending.append(end)
                else:
                    query = False
        if query:
            full_write(b"\x1b[6n")
    while not (root/"stop").exists():
        if done.wait(.04):
            break
    done.set()
    reader.join()


def io_probe(root,token,file):
    full_write(b"\x1b[?2004h\x1b[2J\x1b[HREADY-"+token.encode())
    generation=0
    queue=bytearray()
    pending=root/"query.json"
    start_marker=b"\x1b[200~"
    end_marker=b"\x1b[201~"
    while True:
        if pending.exists():
            request=json.loads(pending.read_text())
            if request["generation"]>generation:
                generation=request["generation"]
                start=clock()
                full_write(bytes.fromhex(request["hex"]))
                data=b""
                until=start+900_000_000
                while select.select([0],[],[],max(0,(until-clock())/NS))[0]:
                    data+=os.read(0,4096)
                    if data.endswith((b"R",b"\x07",b"\x1b\\",b"$y")) or clock()>=until:
                        break
                jsonl(file,dict(generation=generation,query_ns=start,end_ns=clock(),hex=data.hex()))
        if not select.select([0],[],[],.015)[0]:
            continue
        data=os.read(0,8192)
        if not data:
            return
        queue.extend(data)
        end=queue.find(end_marker)
        if end<0:
            if len(queue)>524288:
                raise RuntimeError("paste too large to observe")
            continue
        received=clock()
        prefix=queue.find(start_marker)
        body=bytes(queue[prefix+len(start_marker):end]) if prefix>=0 else b""
        del queue[:end+len(end_marker)]
        jsonl(file,dict(bytes=len(body),sha256=hashlib.sha256(body).hexdigest(),
              received_ns=received,marker_offset=prefix))
        full_write(f"\x1b[3;1H\x1b[KPASTE-{token}-{len(body):06d}".encode())


def runtime_probe(root,token,file):
    full_write(b"\x1b[2J\x1b[HREADY-"+token.encode())
    while not (root/"start-runtime").exists():
        time.sleep(.001)
    data=(root/"runtime.ansi").read_bytes()
    pacing=root/"runtime-pacing.json"
    config=json.loads(pacing.read_text()) if pacing.exists() else {}
    interval=config.get("interval_ns",0)
    amount=config.get("chunk_bytes",4096)
    start=clock()
    if interval:
        for i,offset in enumerate(range(0,len(data),amount)):
            wait_until(start+i*interval)
            full_write(data[offset:offset+amount])
    else:
        full_write(data)
    written=clock()
    full_write(b"\x1b[5;9H\x1b[6n")
    answer=b""
    until=clock()+3*NS
    while clock()<until and select.select([0],[],[],max(0,(until-clock())/NS))[0]:
        answer+=os.read(0,1024)
        if answer.endswith(b"R"):
            break
    jsonl(file,dict(started_ns=start,written_ns=written,dsr=answer.hex(),reply_ns=clock()))
    row=(root/"completion-row").read_bytes() if (root/"completion-row").exists() else b"8"
    full_write(b"\x1b["+row+b";1H\x1b[KRUNTIME-DONE-"+token.encode())
    while True:
        time.sleep(1)


def freshness(root,token,file):
    full_write(b"\x1b[4;1HWAITING-FRESHNESS")
    config=settings(root)
    for version in range(1,config["versions"]+1):
        planned=config["start_ns"]+(version-1)*config["interval_ns"]
        wait_until(planned)
        produced=clock()
        sent=1 if config["stale"] else version
        full_write(b"\x1b[4;1H\x1b[2K"+version_text(token,sent))
        jsonl(file,dict(version=version,planned_ns=planned,produced_ns=produced,
                        written_ns=clock(),sent=sent))
    while not (root/"stop").exists():
        time.sleep(.04)


def version_text(token,version):
    tag=hashlib.sha256(f"{token}/w5/{version}".encode()).hexdigest()[:12]
    return f"W5-{token}-{version:07d}-{tag}".encode()


def reflow_row(index):
    prefix=f"ROW-{index:08d}-".encode()
    return prefix+b"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"*5


def reflow_probe(root,token,file):
    full_write(b"\x1b[2J\x1b[HREADY-"+token.encode())
    config=settings(root)
    full_write(b"\x1b[2J\x1b[H")
    for base in range(0,config["rows"],64):
        full_write(b"".join(reflow_row(i)+b"\r\n"
                         for i in range(base,min(base+64,config["rows"]))))
    full_write(b"REFLOW-LOADED-"+token.encode())
    for count in range(1,1000):
        if not os.read(0,1):
            return
        size=os.get_terminal_size(1)
        full_write(f"\r\x1b[KREFLOW-{token}-{count}-{size.columns}x{size.lines}".encode())
        jsonl(file,dict(sequence=count,cols=size.columns,rows=size.lines,ns=clock()))


def w11_chunk(first, count, pane=0):
    result=[]
    for version in range(first,first+count):
        result.extend((b"\x1b[37;1H",record(pane,version),b"\x1b[38;1H\x1b[2K",
                       f"status-a {version:07d}".encode(),b"\x1b[39;1H\x1b[2Kstatus-b",
                       b"\x1b[40;1H\x1b[2Kstatus-c\x1b[2A\r\x1b[2K",
                       f"updated-a {version:07d}".encode()))
    return b"".join(result)


def resize_pressure(root,token,file):
    full_write(b"\x1b[2J\x1b[HREADY-"+token.encode())
    config=settings(root)
    full_write(b"\x1b[2J\x1b[H")
    for base in range(0,config["rows"],128):
        full_write(b"".join(record(2,i) for i in range(base,min(base+128,config["rows"]))))
    full_write(b"PRESSURE-READY-"+token.encode())
    scenario=root/"pressure.json"
    while not scenario.exists():
        time.sleep(.002)
    work=json.loads(scenario.read_text())
    full_write(b"\x1b[1;37r")
    for batch in range(work["batches"]):
        planned=work["start_ns"]+batch*work["interval_ns"]
        wait_until(planned)
        body=w11_chunk(batch*work["records"],work["records"],pane=7)
        full_write(body)
        jsonl(file,dict(batch=batch,planned_ns=planned,written_ns=clock(),payload_bytes=len(body)))
    full_write(b"\x1b[r\x1b[37;1H\x1b[KPRESSURE-DONE-"+token.encode())
    while not (root/"stop").exists():
        time.sleep(.04)


def soak_writer(root,pane,file):
    config=settings(root)
    start=config["start_ns"]
    interval=config["batch_interval_ns"]
    batch=0
    expected=b"\x1b[40;1R"
    while not (root/"stop").exists():
        wait_until(start+batch*interval)
        full_write(b"".join(record(pane,i) for i in range(batch*64,(batch+1)*64)))
        batch+=1
        if batch%config["checkpoint_batches"]:
            continue
        written=clock()
        full_write(b"\x1b[40;1H\x1b[6n")
        until=written+500_000_000
        answer=b""
        while clock()<until and select.select([0],[],[],max(0,(until-clock())/NS))[0]:
            chunk=os.read(0,1024)
            if not chunk:
                return
            answer+=chunk
            if b"R" in answer:
                break
        jsonl(file,dict(batch=batch,confirmed_ns=clock() if answer==expected else None,
                       producer_written_ns=written,expected_ns=start+(batch-1)*interval,
                       reply=answer.hex()))


def navigation(root,role,token,file):
    identity=f"{role}-{token}".encode()
    full_write(b"\x1b[H\x1b[2JREADY-"+token.encode()+b"\x1b[2;1H"+identity)
    version=0
    while True:
        busy=role=="nav-live" and (root/"nav-busy").exists()
        ready=select.select([0],[],[],.025 if busy else .05)[0]
        if busy:
            version+=1
            full_write(b"\x1b[4;1H\x1b[2K"+f"VERSION-{version:08d}".encode())
        if ready:
            chunk=os.read(0,1024)
            if not chunk:
                return
            for key in chunk:
                full_write(b"\x1b[3;1H\x1b[2KKEY-"+identity+f"-{key:02x}".encode())
                jsonl(file,dict(key=key,version=version,reply_ns=clock()))


def main():
    root = Path(sys.argv[1])
    role = sys.argv[2]
    token = sys.argv[3]
    tty.setraw(0,when=tty.TCSANOW)
    size = os.get_terminal_size(1)
    ready = root/f"{role}.ready"
    temporary = ready.with_suffix(".tmp")
    temporary.write_text(json.dumps(dict(pid=os.getpid(),cols=size.columns,rows=size.lines)))
    temporary.replace(ready)
    with (root/f"app-{role}.jsonl").open("w",buffering=1) as file:
        if role == "fg":
            foreground(root,token,file)
        elif role == "history":
            history(root,token,file)
        elif role == "io":
            io_probe(root,token,file)
        elif role == "runtime":
            runtime_probe(root,token,file)
        elif role == "freshness":
            freshness(root,token,file)
        elif role == "reflow":
            reflow_probe(root,token,file)
        elif role == "resize-pressure":
            resize_pressure(root,token,file)
        elif role.startswith("soak-"):
            soak_writer(root,int(role.removeprefix("soak-")),file)
        elif role.startswith("nav-"):
            navigation(root,role,token,file)
        else:
            producer(root,int(role),file)


if __name__ == "__main__":
    main()

