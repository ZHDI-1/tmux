"""Timestamped PTY transport and independent VT observer."""
import errno
import fcntl
import json
import os
import pty
from pathlib import Path
import queue
import select
import signal
import struct
import termios
import threading
import time

from harness.vt import ReferenceVT, acks_in_region, columns


def now():
    return time.monotonic_ns()


def winsize(fd, cols, rows):
    fcntl.ioctl(fd,termios.TIOCSWINSZ,struct.pack("HHHH",rows,cols,0,0))


def put(master, data, deadline_ns):
    attempt = now()
    sent = 0
    while sent < len(data) and now() < deadline_ns:
        if not select.select([], [master], [], max(0,(deadline_ns-now())/1e9))[1]:
            break
        try:
            sent += os.write(master,data[sent:])
        except BlockingIOError:
            pass
    return attempt,now() if sent == len(data) else None,sent


class Client:
    def __init__(self, argv, env, cwd, output, cols, rows, token):
        self.pid,self.fd = pty.fork()
        if self.pid == 0:
            try:
                winsize(0,cols,rows)
                os.chdir(cwd)
                os.execve(argv[0],argv,env)
            except BaseException as exc:
                os.write(2,str(exc).encode())
                os._exit(127)
        os.set_blocking(self.fd,False)
        self.reader_open = True
        self.console = ReferenceVT(cols,rows)
        self.target = None
        self.token = token.encode()
        self.marker = b"READY-"+self.token
        self.acks = {}
        self.published = b""
        self.published_at = None
        self.batches = queue.Queue()
        self.closed = threading.Event()
        self.paused = threading.Event()
        self.condition = threading.Condition()
        self.input_lock = threading.Lock()
        self.clipboard = []
        self.screen_watch = None
        self.pending = 0
        self.highwater = 0
        self.budget = 32*1024*1024
        self.failure = None
        self.serial = 0
        self.offset = 0
        self.max_gap_ns = 0
        self.max_processing_lag_ns = 0
        self.ready_lost = False
        self.last_batch_ns = None
        self.raw = (output/"tty_stream.bin").open("wb")
        self.reads = (output/"tty_reads.jsonl").open("w",buffering=524288)
        self.timers = (output/"tty_timers.jsonl").open("w",buffering=8192)
        self.reader = threading.Thread(target=self.read, name="wire-reader",daemon=True)
        self.replay = threading.Thread(target=self.observe,name="reference-vt",daemon=True)
        self.reader.start()
        self.replay.start()

    def send(self, data, deadline_ns=None):
        with self.input_lock:
            return put(self.fd,data,deadline_ns or now()+150_000_000)

    def read(self):
        try:
            while not self.closed.is_set():
                if self.paused.wait(0):
                    self.closed.wait(.01)
                    continue
                if not select.select([self.fd],[],[],.03)[0]:
                    continue
                try:
                    chunk = os.read(self.fd,65536)
                except BlockingIOError:
                    continue
                except OSError as error:
                    if error.errno == errno.EIO:
                        break
                    raise
                timestamp = now()
                if not chunk:
                    break
                with self.condition:
                    if self.last_batch_ns is not None:
                        self.max_gap_ns=max(self.max_gap_ns,timestamp-self.last_batch_ns)
                    self.last_batch_ns=timestamp
                    self.pending += len(chunk)
                    self.highwater = max(self.highwater,self.pending)
                    if self.pending > self.budget:
                        self.failure="reference reader queue exceeded 32 MiB"
                        break
                self.batches.put((chunk,timestamp))
        except Exception as error:
            self.failure=repr(error)
        finally:
            self.reader_open=False
            self.batches.put((None,now()))

    def publish(self, point):
        screen=self.console.text()
        if point.timer_event_id is not None:
            self.timers.write(json.dumps(point.__dict__)+"\n")
        pos = self.target
        lines = screen.split(b"\n")
        if pos is None:
            for y,line in enumerate(lines):
                x=line.find(self.marker)
                if x >= 0:
                    prefix=line[:x].decode("utf-8","replace")
                    pos=(y,columns(prefix))
                    break
        with self.condition:
            self.target=pos
            if pos is not None:
                for seq,key in acks_in_region(self.console,pos,self.token):
                    self.acks.setdefault(seq,(key,point))
            self.published,self.published_at=screen,point
            if self.screen_watch:
                self.screen_watch(lines,point)
            self.condition.notify_all()

    def observe(self):
        import re
        clip = re.compile(rb"\x1b\]52;[^;]*;([a-zA-Z0-9+/=]+)(?:\x07|\x1b\\)")
        tail=b""
        last_clip=0
        try:
            while True:
                try:
                    chunk,ts=self.batches.get(timeout=.025)
                except queue.Empty:
                    self.console.advance(now(),self.publish)
                    continue
                if chunk is None:
                    return
                self.max_processing_lag_ns=max(self.max_processing_lag_ns,now()-ts)
                self.raw.write(chunk)
                if b"]52;" in tail or b"]52;" in chunk or b"\x1b]" in tail:
                    for hit in clip.finditer(tail+chunk):
                        offset=self.offset-len(tail)+hit.end()
                        if offset>last_clip:
                            with self.condition:
                                self.clipboard.append((hit[1],ts,offset))
                                self.condition.notify_all()
                            last_clip=offset
                tail=(tail+chunk)[-2048:]
                self.reads.write(json.dumps(dict(batch_id=self.serial,
                   off=self.offset,end=self.offset+len(chunk),read_ns=ts))+"\n")
                self.console.ingest(chunk,self.serial,ts,self.publish)
                self.serial += 1
                self.offset += len(chunk)
                with self.condition:
                    self.pending -= len(chunk)
                # libvterm handles standard terminal responses using the same
                # modeled state. Responses are serialized on the outer input.
                if reply := self.console.answer():
                    self.send(reply)
        except Exception as error:
            self.failure=repr(error)
        finally:
            self.console.close()
            for file in (self.raw,self.reads,self.timers):
                file.close()
            with self.condition:
                self.condition.notify_all()

    def wait(self,predicate,timeout=8):
        deadline=time.monotonic()+timeout
        with self.condition:
            while True:
                if self.failure:
                    raise RuntimeError(self.failure)
                if self.published_at and predicate(self.published):
                    return self.published_at
                if (remaining:=deadline-time.monotonic())<=0:
                    raise TimeoutError(self.published[-2000:])
                self.condition.wait(min(.2,remaining))

    def close(self):
        self.closed.set()
        self.reader.join(2)
        self.replay.join(3)
        os.close(self.fd)
        try:
            os.kill(self.pid,signal.SIGHUP)
        except ProcessLookupError:
            pass
        deadline=time.monotonic()+2
        while time.monotonic()<deadline:
            if os.waitpid(self.pid,os.WNOHANG)[0]:
                return
            time.sleep(.02)
        try:
            os.kill(self.pid,signal.SIGKILL)
        except ProcessLookupError:
            pass
        os.waitpid(self.pid,0)

