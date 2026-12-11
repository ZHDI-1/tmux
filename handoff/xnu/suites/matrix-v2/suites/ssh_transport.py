"""C07 local SSH with a private daemon and controlled one-way TCP delay."""
import argparse
from contextlib import contextmanager
import getpass
from pathlib import Path
import shlex
import socket
import subprocess
import tempfile
import threading
import time

from adapters.products import Adapter
from harness.protocol import NS,foreground,scored_quantile
from harness.tty import now
from run import roles
from suites.latency import dump,jsonl,progress
from workloads.program import wait_until


def loopback_socket():
    sock=socket.socket()
    sock.bind(("127.0.0.1",0))
    return sock


class Proxy:
    def __init__(self,address,delay_ms):
        self.listener=loopback_socket()
        self.listener.listen(1)
        self.listener.settimeout(10)
        self.port=self.listener.getsockname()[1]
        self.delay=delay_ms/1000
        self.address=address
        self.sockets=[]
        self.thread=threading.Thread(target=self.bridge,daemon=True)
        self.thread.start()

    def bridge(self):
        try:
            client,_=self.listener.accept()
            self.sockets.append(client)
            server=socket.create_connection(self.address,timeout=3)
            server.settimeout(None)
            self.sockets.append(server)
            def transfer(source,dest):
                try:
                    while data:=source.recv(65536):
                        time.sleep(self.delay)
                        dest.sendall(data)
                    dest.shutdown(socket.SHUT_WR)
                except OSError:
                    pass
            receive=threading.Thread(target=transfer,args=(server,client),daemon=True)
            receive.start()
            transfer(client,server)
            receive.join()
        except OSError:
            pass

    def close(self):
        self.listener.close()
        for channel in self.sockets:
            try:
                channel.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            channel.close()
        self.thread.join(2)


@contextmanager
def private_sshd(root,out,mux):
    host=root/"host-key"
    user=root/"test-key"
    for key in (host,user):
        subprocess.run(["ssh-keygen","-q","-t","ed25519","-N","","-f",key],check=True)
    with loopback_socket() as sock:
        port=sock.getsockname()[1]
    path=root/"sshd.conf"
    path.write_text(f"""Port {port}
ListenAddress 127.0.0.1
HostKey {host}
PidFile {root}/server.pid
AuthorizedKeysFile {user}.pub
StrictModes no
AuthenticationMethods publickey
PasswordAuthentication no
KbdInteractiveAuthentication no
UsePAM no
AllowUsers {getpass.getuser()}
""")
    entry=(root/"host-key.pub").read_text().split()
    with (out/"sshd.log").open("w") as log:
        daemon=subprocess.Popen(["/usr/sbin/sshd","-D","-e","-f",path],env=mux.env,
                                 stdout=log,stderr=log)
        try:
            for _ in range(40):
                if daemon.poll() is not None:
                    raise RuntimeError("private SSH daemon stopped during startup")
                try:
                    with socket.create_connection(("127.0.0.1",port),timeout=.1):
                        break
                except OSError:
                    time.sleep(.025)
            yield port,user," ".join(entry[:2])
        finally:
            if daemon.poll() is None:
                daemon.terminate()
                try:
                    daemon.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    daemon.kill()
                    daemon.wait()


def measure(role,out,delay,n,seconds):
    out.mkdir(parents=True)
    with tempfile.TemporaryDirectory(prefix="iob-ssh-") as temp:
        root=Path(temp)
        mux=Adapter(role["product"],role["binary"],root,out,"00000100",120,40,10000,role["workers"])
        proxy=None
        try:
            if role["product"]=="direct":
                app=mux.app("fg")
            else:
                old=mux.open(n)
                old.close()
                mux.client=None
                app=mux.reconnect
            with private_sshd(root,out,mux) as (port,key,hostkey):
                if delay:
                    proxy=Proxy(("127.0.0.1",port),delay)
                    port=proxy.port
                known=root/"known-hosts"
                known.write_text(f"[127.0.0.1]:{port} {hostkey}\n")
                remote=shlex.join(["env","-i",*[f"{k}={v}" for k,v in mux.env.items() if k!="TERM"],
                                    "TERM=xterm-256color",*app])
                wire_dir=out/"ssh"
                wire_dir.mkdir()
                client=mux.attach(["/usr/bin/ssh","-tt","-F","/dev/null","-o","BatchMode=yes",
                      "-o","IdentitiesOnly=yes","-o",f"UserKnownHostsFile={known}",
                      "-o","StrictHostKeyChecking=yes","-i",str(key),"-p",str(port),
                      "127.0.0.1",remote],output=wire_dir)
                mux.client=client
                client.wait(lambda s:b"READY-00000100" in s,10)
                ports=mux.ready(["fg",*range(n)])
                start=now()+400_000_000
                config=dict(start_ns=start,warmup_ns=0,duration_ns=seconds*NS,streams=n,
                            rate=4<<20 if n else 0,phase="staggered")
                dump(root/"start.json",config)
                raw=[]
                for index,(t,keybyte) in enumerate(foreground(256,seconds)):
                    due=start+t
                    wait_until(due)
                    attempt,accepted,count=client.send(bytes([keybyte]),due+NS)
                    raw.append(dict(probe_id=index,key=keybyte,scheduled_ns=due,attempt_ns=attempt,
                                    accepted_ns=accepted,accepted_bytes=count,deadline_ns=due+NS))
                wait_until(start+seconds*NS+NS)
                end=now()
                with client.condition:
                    replies=dict(client.acks)
                for row in raw:
                    hit=replies.get(row["probe_id"])
                    row["visible_ns"]=hit[1].time_ns if hit and hit[0]==row["key"] else None
                    row["observed_until_ns"]=end
                jsonl(out/"foreground.jsonl",raw)
                stats=progress(root,out,config,ports)
                missing=sum(r["visible_ns"] is None for r in raw)
                good=not missing and all(p["size"]==[120,40] for p in ports.values()) and all(
                    s["confirmed"]==s["planned"] for s in stats)
                client.close()
                mux.client=None
                return dict(status="PASS" if good else "FAIL",one_way_delay_ms=delay,
                    streams=n,planned=len(raw),missing=missing,p50_ms=scored_quantile(raw,.5),
                    p99_ms=scored_quantile(raw,.99),progress=stats,geometry=ports)
        finally:
            if proxy:
                proxy.close()
            (root/"stop").touch()
            mux.close()


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("output",type=Path)
    names=("direct","io256","io256-workers","tmux-stable")
    p.add_argument("--products",nargs="+",choices=names,default=names)
    p.add_argument("--delays",type=int,nargs="+",default=[0,20,60])
    p.add_argument("--seconds",type=int,default=7)
    args=p.parse_args()
    args.output.mkdir(parents=True)
    results=[]
    for delay in args.delays:
        for role in args.products:
            for n in (0,7) if role!="direct" else (0,):
                try:
                    row=measure(roles()[role],args.output/f"{delay}-{n}-{role}",delay,n,args.seconds)
                except (OSError,RuntimeError,ValueError,subprocess.SubprocessError) as error:
                    row=dict(status="INVALID",reason=repr(error),one_way_delay_ms=delay,streams=n)
                results.append(dict(row,role=role))
                print(role,delay,n,row["status"],row.get("p99_ms"),row.get("reason",""),flush=True)
                dump(args.output/"raw.json",results)


if __name__=="__main__":
    main()
