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
import threading
import time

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
            os.setgroups([])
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


rc, out, err = probe("hostname", opts=("-h", "box"))
check("the container has its own host name",
      rc == 0 and out.strip() == "box" and "mc: container exited with status 0" in err, out + err)
check("the host's name is unchanged", socket.gethostname() == host_name)

rc, out, _ = probe("pid")
check("the command is PID 1 of a new PID namespace", out.strip() == "pid 1 ppid 0", out)

rc, out, _ = probe("ls", "/")
check("/ is the root filesystem, not the host's",
      sorted(out.split()) == ["bin", "dev", "etc", "proc", "tmp"], out)

rc, out, _ = probe("ls", "/proc")
pids = sorted(e for e in out.split() if e.isdigit())
check("/proc shows only the container's processes", pids == ["1"], out[:400])

rc, out, _ = probe("ls", "/proc/self/fd")
check("the command inherits no file descriptors but 0, 1, and 2",
      sorted(out.split()) == ["0", "1", "2", "3"], out)  # 3 is the probe's opendir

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

# Hardening: devices, /proc, capabilities, seccomp.

rc, out, _ = probe("ls", "/dev")
check("/dev holds only the harmless devices",
      sorted(out.split()) == ["full", "null", "random", "tty", "urandom", "zero"], out)

rc, out, _ = probe("cat", "/proc/kcore")
check("/proc/kcore is masked", out.strip() == "(empty)", out[:200])

rc, out, _ = probe("write", "/proc/sys/kernel/hostname", "other")
check("/proc/sys is read-only", "Read-only file system" in out, out)

rc, out, _ = probe("status", "CapEff")
check("the command keeps only Docker's default capabilities",
      out.strip() == "CapEff 00000000a80425fb", out)

rc, out, _ = probe("status", "Seccomp")
check("a seccomp filter is installed", out.strip() == "Seccomp 2", out)

rc, out, _ = probe("try", "mount")
check("mount is refused", out.strip() == "mount: Operation not permitted", out)

rc, out, _ = probe("try", "sethostname")
check("without CAP_SYS_ADMIN, the host name cannot be changed",
      out.strip() == "sethostname: Operation not permitted", out)

rc, out, _ = probe("try", "keyctl")
check("keyctl, which needs no capability, is refused by seccomp",
      out.strip() == "keyctl: Operation not permitted", out)

# Overlay: read-only layers, writes discarded.

release = open(os.path.join(ROOTFS, "etc/release")).read()
rc, out, _ = probe("write", "/etc/release", "changed", opts=("-O",))
check("with -O the container can write to its root filesystem", out.strip() == "wrote /etc/release", out)
check("the write did not reach the layer", open(os.path.join(ROOTFS, "etc/release")).read() == release)
rc, out, _ = probe("cat", "/etc/release", opts=("-O",))
check("a new container starts from the layers again", out == release, out)

LAYER = "/tmp/mc-test-layer"
shutil.rmtree(LAYER, ignore_errors=True)
os.makedirs(LAYER + "/etc")
with open(LAYER + "/etc/extra", "w") as f:
    f.write("from the upper layer\n")
rc, out, err = mc("-O", LAYER + ":" + os.path.abspath(ROOTFS), "/bin/probe", "ls", "/etc")
check("layers are merged, top first", sorted(out.split()) == ["extra", "release"], out + err)
shutil.rmtree(LAYER)
check("the overlay's scratch directories were removed",
      [d for d in glob.glob("/tmp/mc-*") if re.fullmatch(r"/tmp/mc-[A-Za-z0-9]{6}", d)] == [],
      str(glob.glob("/tmp/mc-*")))

# A veth pair to the mc0 bridge.

server = socket.socket()
server.bind(("0.0.0.0", 0))
server.listen(1)
server.settimeout(30)
port = server.getsockname()[1]
received = []


def accept():
    try:
        conn, peer = server.accept()
        received.append((peer[0], conn.makefile().readline()))
        conn.close()
    except OSError as e:
        received.append(("error", str(e)))


t = threading.Thread(target=accept)
t.start()
rc, out, err = probe("connect", "10.88.0.1", str(port), opts=("-i", "10.88.0.2"))
t.join()
server.close()
check("with -i the container reaches the host through the bridge",
      out.strip() == "sent" and received == [("10.88.0.2", "hello from the container\n")],
      out + err + str(received))

rc, out, _ = probe("net", opts=("-i", "10.88.0.3"))
check("with -i the container has lo and eth0, both up",
      sorted(out.splitlines()) == ["eth0 up", "lo up"], out)
# The kernel tears a network namespace down in the background, so the
# veth pair can outlive the container by a moment.
for _ in range(50):
    if not glob.glob("/sys/class/net/mcv*"):
        break
    time.sleep(0.1)
check("the host's end of each veth pair is gone", glob.glob("/sys/class/net/mcv*") == [],
      str(glob.glob("/sys/class/net/mcv*")))

rc, out, err = probe("pid", opts=("-i", "10.88.0.1"))
check("the bridge's own address is refused", rc == 125 and "bad address" in err, err)

# Rootless: a user namespace, started by nobody.

AA = "/proc/sys/kernel/apparmor_restrict_unprivileged_userns"
aa_before = open(AA).read().strip() if os.path.exists(AA) else None
if aa_before is not None:
    # Ubuntu 24.04 lets unprivileged users create user namespaces only
    # under an AppArmor profile that allows it.
    with open(AA, "w") as f:
        f.write("0")
ROOTLESS_FS = "/tmp/mc-rootless-rootfs"
shutil.rmtree(ROOTLESS_FS, ignore_errors=True)
shutil.copytree(ROOTFS, ROOTLESS_FS, symlinks=True)
subprocess.run(["chown", "-R", "65534:65534", ROOTLESS_FS], check=True)
try:
    rc, out, err = mc("-U", ROOTLESS_FS, "/bin/probe", "uid", user="nobody")
    check("with -U an unprivileged user starts a container, as root inside it",
          rc == 0 and out.strip() == "uid 0", out + err)
    rc, out, err = mc("-U", ROOTLESS_FS, "/bin/probe", "cat", "/proc/self/uid_map", user="nobody")
    check("root in the container is nobody on the host", out.split() == ["0", "65534", "1"], out + err)
    rc, out, err = mc("-U", "-h", "box", ROOTLESS_FS, "/bin/probe", "hostname", user="nobody")
    check("a rootless container has its own namespaces", out.strip() == "box", out + err)
    rc, out, err = mc("-U", "-m", "32M", ROOTLESS_FS, "/bin/probe", "pid", user="nobody")
    check("a rootless container cannot have cgroup limits", rc == 125 and "need root" in err, err)
finally:
    shutil.rmtree(ROOTLESS_FS)
    if aa_before is not None:
        with open(AA, "w") as f:
            f.write(aa_before)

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

# A sample session, printed for the log (the docs quote it).
print("--- sample session ---")
for opts, args in [(("-h", "box"), ("hostname",)), ((), ("pid",)), ((), ("ls", "/")),
                   ((), ("ls", "/proc")), ((), ("net",)), (("-m", "32M"), ("alloc", "200")),
                   (("-m", "64M"), ("alloc", "16")), (("-p", "10"), ("forks", "50")),
                   ((), ("spin", "2")), (("-c", "20"), ("spin", "2")),
                   ((), ("ls", "/dev")), ((), ("status", "CapEff")), ((), ("try", "mount")),
                   ((), ("try", "keyctl")), ((), ("write", "/proc/sys/kernel/hostname", "x")),
                   (("-O",), ("write", "/etc/release", "changed")), ((), ("cat", "/etc/release")),
                   (("-i", "10.88.0.2"), ("net",))]:
    rc, out, err = probe(*args, opts=opts)
    print("$ mc run " + " ".join(opts + ("rootfs", "/bin/probe") + args))
    print(out + err + f"(exit status {rc})")
print("--- end of sample session ---")

if failures:
    print(f"{len(failures)} integration test(s) failed.")
    sys.exit(1)
print("All integration tests passed.")
