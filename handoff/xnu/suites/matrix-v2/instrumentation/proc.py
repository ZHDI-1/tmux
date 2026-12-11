"""Read aggregate usage for isolated benchmark process families on Linux."""
import os
from pathlib import Path
import select
import signal


def limited_cgroup(maximum):
    cg=next(line.removeprefix("0::") for line in
            Path("/proc/self/cgroup").read_text().splitlines() if line.startswith("0::"))
    folder=Path("/sys/fs/cgroup")/cg.lstrip("/")
    for entry in (folder,*folder.parents):
        try:
            limit=int((entry/"memory.max").read_text().strip())
        except (ValueError,OSError):
            continue
        if limit<=maximum:
            return entry,limit
    raise RuntimeError(f"this pressure workload needs cgroup memory.max <= {maximum/(1<<30):g} GiB")


def sample(root, client_pid):
    marker=b"IO256_BENCH_ROOT="+os.fsencode(root)
    result=[]
    for proc in Path("/proc").iterdir():
        if not proc.name.isdecimal():
            continue
        try:
            if marker not in (proc/"environ").read_bytes().split(b"\0"):
                continue
            argv=(proc/"cmdline").read_bytes().split(b"\0")
            fields=(proc/"stat").read_text().rsplit(")",1)[1].split()
            if not argv[0] or not fields:
                continue
            executable=(proc/"exe").resolve().name
            comm=(proc/"comm").read_text().strip()
            if int(proc.name)==client_pid:
                role="client"
            elif executable.startswith("python") and any(x.endswith(b"/workloads/program.py") for x in argv[1:]):
                role="workload"
            elif comm=="tmux: server":
                role="server"
            elif comm=="tmux: client":
                role="client"
            else:
                role="server-or-helper"
            pss=None
            try:
                for line in (proc/"smaps_rollup").read_text().splitlines():
                    if line.startswith("Pss:"):
                        pss=int(line.split()[1])*1024
                        break
            except OSError:
                pass
            result.append(dict(pid=int(proc.name),command=Path(os.fsdecode(argv[0])).name,
                               comm=comm,executable=executable,role=role,
                               user_ticks=int(fields[11]),system_ticks=int(fields[12]),
                               rss_bytes=int(fields[21])*os.sysconf("SC_PAGE_SIZE"),pss_bytes=pss,
                               threads=int(fields[17]),fds=len(list((proc/"fd").iterdir()))))
        except (FileNotFoundError,ProcessLookupError,PermissionError,OSError,ValueError,IndexError):
            continue
    return result


def stop_owned(root):
    """Stop only descendants carrying this unique benchmark run environment."""
    marker=b"IO256_BENCH_ROOT="+os.fsencode(root)
    stopped=[]
    for proc in Path("/proc").iterdir():
        if not proc.name.isdecimal():
            continue
        try:
            if marker not in (proc/"environ").read_bytes().split(b"\0"):
                continue
            fd=os.pidfd_open(int(proc.name))
            if marker not in (proc/"environ").read_bytes().split(b"\0"):
                os.close(fd)
                continue
            stopped.append(fd)
            signal.pidfd_send_signal(fd,signal.SIGTERM)
        except OSError:
            continue
    if stopped:
        ready=select.select(stopped,[],[],.25)[0]
        for fd in stopped:
            if fd not in ready:
                try:
                    signal.pidfd_send_signal(fd,signal.SIGKILL)
                except OSError:
                    pass
            os.close(fd)

