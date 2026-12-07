"""Integration tests for mc: real containers, run as root.

The root filesystem is build/rootfs: a statically linked /bin/probe, an
empty /proc, /tmp, and /etc/release. Each test runs the probe inside a
container and checks what it could see and what it was allowed to do.

Usage: python3 tests/integration.py ./mc build/rootfs [wrapper...]
"""
import glob
import os
import re
import shutil
import socket
import subprocess
import sys

MC, ROOTFS = sys.argv[1], sys.argv[2]
WRAPPER = sys.argv[3:]
failures = []

if os.geteuid() != 0:
    sys.exit("integration tests need root: run them with sudo (make integration-test does)")


def check(name, ok, detail=""):
    print(("ok:   " if ok else "FAIL: ") + name + ("" if ok else f"\n{detail}"))
    if not ok:
        failures.append(name)


def mc(*args, user=None):
    if user == "nobody":
        # A copy nobody can read, in case the build directory is private.
        copy = "/tmp/mc-as-nobody"
        shutil.copy(MC, copy)
        os.chmod(copy, 0o755)

        def drop():
            os.setgid(65534)
            os.setuid(65534)
        p = subprocess.run([copy, "run", *args], capture_output=True, text=True, timeout=120,
                           preexec_fn=drop)
        os.remove(copy)
        return p.returncode, p.stdout, p.stderr
    p = subprocess.run(WRAPPER + [MC, "run", *args], capture_output=True, text=True, timeout=120)
    return p.returncode, p.stdout, p.stderr


def probe(*args, opts=(), user=None):
    return mc(*opts, ROOTFS, "/bin/probe", *args, user=user)


# Inside Docker, the container's own cgroup holds processes, and cgroup v2
# forbids enabling controllers for children of a cgroup with processes in
# it. Move them into a child first, as Docker-in-Docker setups do.
if os.path.exists("/.dockerenv"):
    procs = open("/sys/fs/cgroup/cgroup.procs").read().split()
    if procs:
        os.makedirs("/sys/fs/cgroup/init", exist_ok=True)
        for pid in procs:
            try:
                with open("/sys/fs/cgroup/init/cgroup.procs", "w") as f:
                    f.write(pid)
            except OSError:
                pass  # kernel threads and exited processes cannot move

host_name = socket.gethostname()

# Diagnostics, printed for the log: a running container's cgroup files.
import time
proc = subprocess.Popen(WRAPPER + [MC, "run", "-m", "32M", ROOTFS, "/bin/probe", "sleep", "3"],
                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
time.sleep(1.5)
for d in glob.glob("/sys/fs/cgroup/minicontainer/mc-*"):
    for f in ("cgroup.procs", "memory.max", "memory.current", "pids.max"):
        try:
            print(f"diag {d}/{f}: {open(os.path.join(d, f)).read().split()}")
        except OSError as e:
            print(f"diag {d}/{f}: {e}")
    for pid in open(os.path.join(d, "cgroup.procs")).read().split():
        print(f"diag /proc/{pid}/cgroup: {open(f'/proc/{pid}/cgroup').read().strip()}")
        print(f"diag /proc/{pid}/exe: {os.readlink(f'/proc/{pid}/exe')}")
print("diag minicontainer controllers:",
      open("/sys/fs/cgroup/minicontainer/cgroup.controllers").read().strip())
proc.wait()

rc, out, err = probe("hostname", opts=("-h", "box"))
check("the container has its own host name",
      rc == 0 and out.strip() == "box" and "mc: container exited with status 0" in err, out + err)
check("the host's name is unchanged", socket.gethostname() == host_name)

rc, out, _ = probe("pid")
check("the command is PID 1 of a new PID namespace", out.strip() == "pid 1 ppid 0", out)

rc, out, _ = probe("ls", "/")
check("/ is the root filesystem, not the host's",
      sorted(out.split()) == ["bin", "etc", "proc", "tmp"], out)

rc, out, _ = probe("ls", "/proc")
pids = sorted(e for e in out.split() if e.isdigit())
check("/proc shows only the container's processes", pids == ["1"], out[:400])

rc, out, _ = probe("net")
check("a private network namespace has only loopback, and it is up",
      out.splitlines() == ["lo up"], out)

rc, out, _ = probe("net", opts=("-n",))
check("-n shares the host's network", len(out.splitlines()) > 1, out)

rc, out, err = probe("exit", "7")
check("the container's exit status is passed on",
      rc == 7 and "exited with status 7" in err, err)

rc, out, err = probe("alloc", "200", opts=("-m", "32M"))
check("exceeding memory.max gets the container killed",
      rc == 137 and "killed by signal 9" in err and "out-of-memory kill" in err and
      "allocated all" not in out, out + err)

rc, out, err = probe("alloc", "16", opts=("-m", "64M"))
peak = re.search(r"peak memory (\d+) KiB", err)
check("staying under memory.max is fine",
      rc == 0 and "allocated all 16 MiB" in out and peak and 16 * 1024 <= int(peak.group(1)) < 64 * 1024,
      out + err)

rc, out, err = probe("forks", "50", opts=("-p", "10"))
check("pids.max limits the number of processes",
      rc == 0 and out.strip() == "started 9 of 50 children: Resource temporarily unavailable",
      out + err)

rc, out, _ = probe("spin", "2")
free_cpu = float(re.search(r"cpu ([\d.]+)", out).group(1)) if "cpu" in out else 0
rc, out, err = probe("spin", "2", opts=("-c", "20"))
limited_cpu = float(re.search(r"cpu ([\d.]+)", out).group(1)) if "cpu" in out else 99
# Shared CI machines do not give a spinning process a whole CPU, so compare
# the limited run with an unlimited one rather than with the wall clock.
check("cpu.max limits CPU time",
      free_cpu > 0.5 and limited_cpu < free_cpu * 0.6,
      f"free {free_cpu}, limited {limited_cpu}\n{err}")

rc, out, err = mc(ROOTFS, "/bin/nonexistent")
check("a command that cannot run is reported",
      rc == 125 and "/bin/nonexistent: No such file or directory" in err, err)

rc, out, err = mc("/nonexistent-rootfs", "/bin/probe", "pid")
check("a missing root filesystem is reported", rc == 125 and "bind-mounting" in err, err)

rc, out, err = probe("pid", user="nobody")
check("an unprivileged user cannot start a container", rc == 125, err)

check("every container's cgroup was removed",
      glob.glob("/sys/fs/cgroup/minicontainer/mc-*") == [],
      str(glob.glob("/sys/fs/cgroup/minicontainer/mc-*")))

if failures:
    print(f"{len(failures)} integration test(s) failed.")
    sys.exit(1)
print("All integration tests passed.")
