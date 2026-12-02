#!/usr/bin/env python3
"""Robustness and stress checks that go beyond the scenario scripts. Run from the repo root:

    make SAN=1 && make tests && python3 tests/scripts/robust.py [section ...]

Sections: prompt term fuzz queue stress bigfile output cli
Every section starts its own scheduler (and workers) on a private port and, at the end, looks in
their logs for sanitizer reports. Nothing here needs root.
"""
import os
import random
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
os.chdir(ROOT)
OUT = tempfile.mkdtemp(prefix="robust_")
FAILS = []
PORT = [20100]

# ---- message types / structs (infra/include/protocol_defs.h)
LOGIN, NODES_REQ, SUBMIT, STATUS_REQ, LOGS_REQ, LOGS_STOP, CANCEL_REQ, MIGRATE_REQ, CRONS_REQ, CANCEL_CRON_REQ = range(100, 110)
LOGIN_RESP, SUBMIT_RESP, NODES_RESP, STATUS_RESP, LOG_DATA, LOG_END, GENERIC_RESP, CRONS_RESP, EVENT = range(200, 209)
REGISTER, HEARTBEAT, JOB_STARTED, JOB_OUTPUT, JOB_RESULT, CHECKPOINT_DATA, CACHE_REPORT, NEED_BINARY, DRAIN_NOTIFY, BYE = range(300, 310)
ALL_TYPES = list(range(100, 110)) + list(range(200, 209)) + list(range(300, 310)) + list(range(400, 408))


def ok(msg):
    print("ok   " + msg, flush=True)


def bad(msg):
    print("FAIL " + msg, flush=True)
    FAILS.append(msg)


def check(cond, msg):
    ok(msg) if cond else bad(msg)


def frame(mtype, payload=b"", req=1):
    return struct.pack("!HII", mtype, req, len(payload)) + payload


def submit_payload(binary="./sample_test/hello", cores=1, ram=50, secs=10, prio=2, gpu=0, preempt=0, group=0, every=0):
    return struct.pack("!256sIIIBIBIIB32IB32I", binary.encode(), cores, ram, secs, prio, gpu, preempt, group, every,
                       0, *([0] * 32), 0, *([0] * 32))


class Conn:
    def __init__(self, port, timeout=10):
        self.s = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.buf = b""

    def send(self, mtype, payload=b"", req=1):
        self.s.sendall(frame(mtype, payload, req))

    def recv(self, timeout=10):
        self.s.settimeout(timeout)
        while True:
            if len(self.buf) >= 10:
                t, r, n = struct.unpack("!HII", self.buf[:10])
                if len(self.buf) >= 10 + n:
                    body = self.buf[10:10 + n]
                    self.buf = self.buf[10 + n:]
                    return t, r, body
            try:
                d = self.s.recv(65536)
            except socket.timeout:
                return None
            if not d:
                return None
            self.buf += d

    def recv_type(self, want, timeout=10):
        end = time.time() + timeout
        while time.time() < end:
            m = self.recv(max(0.1, end - time.time()))
            if m is None:
                return None
            if m[0] == want:
                return m
        return None

    def close(self):
        try:
            self.s.close()
        except OSError:
            pass


def login(port, name="fz"):
    c = Conn(port)
    c.send(LOGIN, struct.pack("!32s", name.encode()))
    m = c.recv_type(LOGIN_RESP)
    assert m and m[2][0] == 0, "login failed"
    return c


class Cluster:
    """A scheduler (and workers) started for one section."""

    def __init__(self, name, algo="FIFO", workers=0, cores=4, ram=1024, extra_env=None):
        PORT[0] += 1
        self.port, self.name = PORT[0], name
        self.procs, self.logs = [], {}
        self.sched = self._spawn("sched", ["./scheduler", str(self.port), algo, "-discovery-port", str(self.port + 1000)])
        time.sleep(0.4)
        for i in range(workers):
            env = dict(os.environ, OSN_CACHE_DIR=os.path.join(OUT, f"{name}-cache{i}"), **(extra_env or {}))
            self._spawn(f"w{i}", ["./worker", "127.0.0.1", str(self.port), "-cores", str(cores), "-ram", str(ram),
                                  "-discovery-port", str(self.port + 1000)], env=env)
        time.sleep(0.8)

    def _spawn(self, tag, argv, env=None):
        path = os.path.join(OUT, f"{self.name}-{tag}.log")
        self.logs[tag] = path
        p = subprocess.Popen(argv, stdout=open(path, "w"), stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, env=env)
        self.procs.append(p)
        return p

    def log(self, tag="sched"):
        return open(self.logs[tag], errors="replace").read()

    def alive(self):
        return self.sched.poll() is None

    def stop(self):
        """Stop everything with SIGINT (graceful), then look for sanitizer reports."""
        for p in self.procs:
            if p.poll() is None:
                p.send_signal(signal.SIGINT)
        end = time.time() + 8
        for p in self.procs:
            try:
                p.wait(timeout=max(0.1, end - time.time()))
            except subprocess.TimeoutExpired:
                p.kill()
        subprocess.run(["pkill", "-9", "-x", "nap"], stderr=subprocess.DEVNULL)
        shutil.rmtree("/tmp", ignore_errors=True) if False else None
        for tag, path in self.logs.items():
            txt = open(path, errors="replace").read()
            m = re.search(r"(AddressSanitizer|LeakSanitizer|runtime error|UndefinedBehaviorSanitizer)", txt)
            check(not m, f"[{self.name}] {tag}: no sanitizer report" + (f" ({m.group(1)})" if m else ""))


# ---------------------------------------------------------------- fuzz
def section_fuzz():
    cl = Cluster("fuzz", workers=1)
    rnd = random.Random(1234)
    port = cl.port

    for i in range(200):                                    # random garbage
        c = Conn(port)
        try:
            c.s.sendall(bytes(rnd.getrandbits(8) for _ in range(rnd.randint(1, 3000))))
            time.sleep(0.002)
        except OSError:
            pass
        c.close()
    check(cl.alive(), "200 connections of random bytes: the scheduler is alive")

    c = Conn(port)                                          # absurd length
    c.s.sendall(struct.pack("!HII", LOGIN, 1, 0xFFFFFFFF))
    check(c.recv(2) is None, "a frame announcing 4 GB closes the connection")
    c.close()

    c = Conn(port)                                          # unknown type
    c.send(9999, b"x")
    check(c.recv(2) is None, "an unknown message type closes the connection")
    c.close()

    for t in ALL_TYPES:                                     # every type, wrong lengths, no login
        for n in (0, 1, 3, 31, 33, 5000):
            c = Conn(port)
            try:
                c.send(t, bytes(n))
                c.recv(0.05)
            except OSError:
                pass
            c.close()
    check(cl.alive(), "every message type with wrong lengths before login: alive")

    cc = login(port)                                        # every client type, garbage payloads, after login
    for t in list(range(101, 110)):
        for n in (0, 1, 7, 100, 539, 541, 4000):
            try:
                cc.send(t, bytes(rnd.getrandbits(8) for _ in range(n)))
            except OSError:
                cc = login(port)
        try:
            while cc.recv(0.05):
                pass
        except OSError:
            pass
        cc = login(port)
    check(cl.alive(), "every client message with garbage payloads: alive")

    c = Conn(port)                                          # REGISTER whose hash count does not match
    c.send(REGISTER, struct.pack("!IIIH", 4, 1024, 0, 60000))
    m = c.recv(2)
    check(m is None or m[0] == 400, "REGISTER with a lying hash count is refused")
    c.close()

    c = Conn(port)                                          # heartbeat before registering
    c.send(HEARTBEAT, struct.pack("!BHH", 0, 0, 0))
    check(c.recv(2) is None, "HEARTBEAT before REGISTER closes the connection")
    c.close()

    c = Conn(port)                                          # a client may not send worker messages
    c.send(LOGIN, struct.pack("!32s", b"sneaky"))
    c.recv_type(LOGIN_RESP)
    c.send(JOB_RESULT, bytes(163))
    check(c.recv(2) is None, "a client sending JOB_RESULT is dropped")
    c.close()

    c = Conn(port)                                          # one byte at a time
    for b in frame(LOGIN, struct.pack("!32s", b"slow")):
        c.s.sendall(bytes([b]))
        time.sleep(0.003)
    m = c.recv_type(LOGIN_RESP)
    check(m is not None and m[2][0] == 0, "a login sent one byte at a time works (partial frames)")
    c.close()

    c = Conn(port)                                          # several frames in one packet
    c.s.sendall(frame(LOGIN, struct.pack("!32s", b"burst")) + frame(NODES_REQ, b"", 2) + frame(NODES_REQ, b"", 3))
    got = []
    for _ in range(3):
        m = c.recv()
        got.append(m[0] if m else None)
    check(got == [LOGIN_RESP, NODES_RESP, NODES_RESP], "three frames in one packet are answered in order")
    c.close()

    for bad_name in ["", "a b", "a/b", "x" * 32, "é"]:      # invalid usernames
        c = Conn(port)
        raw = bad_name.encode()[:31].ljust(32, b"\0") if len(bad_name) < 32 else (b"x" * 32)
        c.s.sendall(frame(LOGIN, raw))
        m = c.recv_type(LOGIN_RESP)
        check(m is not None and m[2][0] != 0, f"username {bad_name!r} is refused")
        c.close()

    socks = []                                              # connection flood
    try:
        for _ in range(900):
            socks.append(socket.create_connection(("127.0.0.1", port), timeout=2))
    except OSError:
        pass
    for s_ in socks:
        s_.close()
    time.sleep(0.5)
    check(cl.alive(), f"{len(socks)} simultaneous connections opened and dropped: alive")

    cc = login(port, "after")                               # still fully functional
    cc.send(NODES_REQ, b"", 5)
    m = cc.recv_type(NODES_RESP)
    check(m is not None and struct.unpack("!I", m[2][:4])[0] == 1, "after all that, `nodes` still shows the worker")
    cc.send(SUBMIT, submit_payload(), 6)
    m = cc.recv_type(SUBMIT_RESP)
    check(m is not None and m[2][0] == 0, "and a normal submit still works")
    m = cc.recv_type(EVENT, 8)
    check(m is not None and b"RUNNING" in m[2], "and the job runs")
    cc.close()
    cl.stop()


# ---------------------------------------------------------------- queue
def section_queue():
    cl = Cluster("queue", workers=0)                        # no workers: nothing can leave the queue
    c = login(cl.port, "q")
    errs = []
    for i in range(1026):
        c.send(SUBMIT, submit_payload(binary="ls"), 100 + i)
    for i in range(1026):
        m = c.recv_type(SUBMIT_RESP, 10)
        errs.append(m[2][0] if m else None)
    check(errs[:1024] == [0] * 1024, "the first 1024 submits are accepted")
    check(errs[1024:] == [1, 1], "the 1025th and 1026th get QUEUE_FULL (nothing blocks, nothing is dropped silently)")
    c.send(CANCEL_REQ, struct.pack("!I", 1), 9000)
    m = c.recv_type(GENERIC_RESP)
    check(m is not None and m[2][0] == 0, "cancelling a queued job works on a full queue")
    c.send(SUBMIT, submit_payload(binary="ls"), 9001)
    m = c.recv_type(SUBMIT_RESP)
    check(m is not None and m[2][0] == 0, "and frees exactly one slot")
    c.send(SUBMIT, submit_payload(binary="ls"), 9002)
    m = c.recv_type(SUBMIT_RESP)
    check(m is not None and m[2][0] == 1, "which is full again straight after")
    t0 = time.time()
    c.send(NODES_REQ, b"", 9003)
    m = c.recv_type(NODES_RESP)
    check(m is not None and time.time() - t0 < 1.0, "nodes answers at once with 1024 jobs queued")
    c.close()
    cl.stop()


# ---------------------------------------------------------------- stress
def section_stress():
    cl = Cluster("stress", workers=3, cores=4)
    N_CLIENTS, PER = 20, 25
    done = {"completed": 0}
    lock = threading.Lock()
    ids = []

    def client(k):
        c = login(cl.port, f"user{k}")
        for i in range(PER):
            c.send(SUBMIT, submit_payload(binary="./sample_test/hello", secs=30), 1000 + i)
        mine = 0
        end = time.time() + 120
        quiet = time.time()                 # a slow machine (macOS spawns jobs slowly) may be silent for a while
        while mine < PER and time.time() < end:
            m = c.recv(5)
            if m is None:
                if time.time() - quiet > 60:
                    break
                time.sleep(0.2)
                continue
            quiet = time.time()
            if m[0] == SUBMIT_RESP:
                with lock:
                    ids.append(struct.unpack("!I", m[2][1:5])[0])
            if m[0] == EVENT and b"COMPLETED successfully" in m[2]:
                mine += 1
        with lock:
            done["completed"] += mine
        c.close()

    threads = [threading.Thread(target=client, args=(k,)) for k in range(N_CLIENTS)]
    t0 = time.time()
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    total = N_CLIENTS * PER
    check(len(set(ids)) == total, f"{total} submits from {N_CLIENTS} concurrent clients got {len(set(ids))} distinct job ids")
    check(done["completed"] == total, f"all {total} jobs completed ({done['completed']}) in {time.time() - t0:.1f} s")
    time.sleep(1.5)
    c = login(cl.port, "audit")
    c.send(NODES_REQ, b"", 1)
    m = c.recv_type(NODES_RESP)
    n = struct.unpack("!I", m[2][:4])[0]
    free_ok = True
    for i in range(n):
        f = struct.unpack("!IBIIIIIII", m[2][4 + 33 * i:4 + 33 * (i + 1)])
        free_ok &= (f[2] == f[3] and f[4] == f[5] and f[8] == 0 and f[1] == 0)
    check(n == 3 and free_ok, "afterwards every worker is ALIVE with all cores/RAM free and no running jobs (accounting balanced)")
    c.close()
    check(not os.path.exists("/tmp/osn_job_1") and not [d for d in os.listdir("/tmp") if d.startswith("osn_job_")],
          "no job directories left behind")
    cl.stop()


# ---------------------------------------------------------------- big program
def section_bigfile():
    big = os.path.join(OUT, "big_program")
    shutil.copy("sample_test/hello", big)
    with open(big, "ab") as f:                              # a 30 MB program, as in the spec's story
        f.write(os.urandom(1 << 20) * 30)
    cl = Cluster("big", workers=2, cores=4)
    c = login(cl.port, "big")
    t0 = time.time()
    c.send(SUBMIT, submit_payload(binary=big, secs=60), 1)
    c.recv_type(SUBMIT_RESP)
    c.send(NODES_REQ, b"", 2)                               # must stay responsive during the transfer
    t1 = time.time()
    m = c.recv_type(NODES_RESP, 5)
    check(m is not None and time.time() - t1 < 2.0, "nodes answers while a 30 MB program is being sent")
    m = c.recv_type(EVENT, 60)
    check(m is not None and b"COMPLETED" in m[2] or (m and b"RUNNING" in m[2]), "the 30 MB program was delivered and started")
    c.recv_type(EVENT, 30)
    print(f"      (30 MB delivered and run in {time.time() - t0:.1f} s)")
    c.send(SUBMIT, submit_payload(binary=big, secs=60), 3)
    c.recv_type(SUBMIT_RESP)
    time.sleep(1.5)
    log = cl.log("sched")
    sent = len(re.findall(r"sent .*big_program", log))
    cached = len(re.findall(r"big_program already cached", log))
    check(sent >= 1 and cached >= 1, f"the second run of the same 30 MB program sent only the hash (sent {sent}x, cache hits {cached}x)")
    c.close()
    cl.stop()


# ---------------------------------------------------------------- huge output
def section_output():
    prog = os.path.join(OUT, "flood.c")
    open(prog, "w").write('#include <stdio.h>\nint main(void){for(int i=0;i<60000;i++)printf("line %06d: the quick brown fox jumps over the lazy dog\\n",i);return 0;}\n')
    subprocess.run(["cc", "-O1", "-o", os.path.join(OUT, "flood"), prog], check=True)
    cl = Cluster("output", workers=1)
    c = login(cl.port, "o")
    c.send(SUBMIT, submit_payload(binary=os.path.join(OUT, "flood"), secs=30), 1)
    c.recv_type(SUBMIT_RESP)
    m = c.recv_type(EVENT, 8)
    m = c.recv_type(EVENT, 20)
    check(m is not None and b"COMPLETED" in m[2], "a job printing about 3 MB completes")
    time.sleep(0.5)
    c.send(LOGS_REQ, struct.pack("!IB", 1, 0), 50)
    data, note = b"", False
    while True:
        m = c.recv(5)
        if m is None or m[0] == LOG_END:
            break
        if m[0] == LOG_DATA:
            data += m[2][4:]
    note = b"no longer kept" in data
    check(note and 60000 <= len(data) <= 70000 and b"line 059999" in data, f"logs keeps the newest 64 KB ({len(data)} bytes) and says older output was dropped")
    c.send(NODES_REQ, b"", 60)
    check(c.recv_type(NODES_RESP, 3) is not None, "the scheduler is still responsive")
    c.close()
    cl.stop()


# ---------------------------------------------------------------- command lines
def run(argv, timeout=15, stdin=b""):
    try:
        p = subprocess.run(argv, input=stdin, capture_output=True, timeout=timeout)
        return p.returncode, (p.stdout + p.stderr).decode(errors="replace")
    except subprocess.TimeoutExpired as e:
        return None, ((e.stdout or b"") + (e.stderr or b"")).decode(errors="replace")


def section_cli():
    for argv, want in [
        (["./scheduler"], "Usage"), (["./scheduler", "8080"], "Usage"), (["./scheduler", "8080", "LIFO"], "Usage"),
        (["./scheduler", "0", "FIFO"], "Usage"), (["./scheduler", "70000", "FIFO"], "Usage"), (["./scheduler", "abc", "FIFO"], "Usage"),
        (["./scheduler", "8080", "FIFO", "-discovery-port"], "Usage"), (["./scheduler", "8080", "FIFO", "-x"], "Usage"),
    ]:
        rc, out = run(argv)
        check(rc not in (0, None) and want in out, f"{' '.join(argv)}: usage error (exit {rc})")
    for argv in (["./worker"], ["./worker", "-cores", "2"], ["./worker", "-ram", "100"], ["./worker", "-cores", "0", "-ram", "10"],
                 ["./worker", "-cores", "x", "-ram", "10"], ["./worker", "1.2.3.4"], ["./worker", "-bogus"]):
        rc, out = run(argv)
        check(rc not in (0, None) and "Usage" in out, f"{' '.join(argv)}: usage error (exit {rc})")
    rc, out = run(["./client", "-user", "bad name"])
    check(rc not in (0, None), "client -user 'bad name' is refused")
    rc, out = run(["./client", "127.0.0.1"])
    check(rc not in (0, None) and "Usage" in out, "client with an address but no port is refused")

    cl = Cluster("cli", workers=0)
    ram = None
    out = subprocess.run(["./worker", "127.0.0.1", str(cl.port), "-cores", "9999", "-ram", "99999999", "-gpu", "7",
                          "-discovery-port", str(cl.port + 1000)], capture_output=True, timeout=4, env=dict(os.environ, OSN_CACHE_DIR=OUT + "/cli-w")) \
        if False else None
    p = subprocess.Popen(["./worker", "127.0.0.1", str(cl.port), "-cores", "9999", "-ram", "99999999", "-gpu", "7",
                          "-discovery-port", str(cl.port + 1000)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         stdin=subprocess.DEVNULL, env=dict(os.environ, OSN_CACHE_DIR=OUT + "/cli-w"))
    time.sleep(3)
    p.send_signal(signal.SIGINT)
    try:
        wout = p.communicate(timeout=8)[0].decode()
    except subprocess.TimeoutExpired:
        p.kill()
        wout = p.communicate()[0].decode()
    check("WARNING: requested 9999 cores" in wout and "Clamping" in wout, "an oversized -cores is clamped with a warning")
    check("WARNING: requested 99999999MB RAM" in wout, "an oversized -ram is clamped with a warning")
    check("1 GPU" not in wout and "7 GPU" in wout, "-gpu is a counter and is not clamped")
    check("Registered successfully. ID: 1001." in wout, "the worker registers and gets ID 1001")
    check(re.search(r"\[\d\d:\d\d:\d\d\] \[WORKER 1001\] Heartbeat active", wout) is not None, "log lines carry [HH:MM:SS] and the [WORKER <id>] tag")
    sl = cl.log()
    check(re.search(r"\[\d\d:\d\d:\d\d\] \[SCHEDULER\] Started on port \d+\. Algorithm: FIFO", sl) is not None, "scheduler banner format")
    check("Discovery responder listening on UDP port" in sl and "Listening for incoming connections..." in sl, "scheduler banner lines")
    cl.stop()

    # fallback and discovery messages with nothing listening
    rc, out = run(["./worker", "127.0.0.1", "1", "-cores", "1", "-ram", "10", "-discovery-port", "29999"], timeout=12)
    check("No discovery reply, using fallback 127.0.0.1:1" in out, "discovery failure with a fallback address says so")
    t0 = time.time()
    rc, out = run(["./worker", "-cores", "1", "-ram", "10", "-discovery-port", "29998"], timeout=15)
    check(rc not in (0, None) and "no discovery reply and no fallback" in out.lower() and 5 < time.time() - t0 < 12,
          f"no discovery and no fallback: error and exit after about 3 x 2 s ({time.time() - t0:.1f} s)")


# ---------------------------------------------------------------- the client prompt never loses words
def section_prompt():
    cl = Cluster("prompt", workers=0)
    p = subprocess.Popen(["./client", "127.0.0.1", str(cl.port), "-user", "pp", "-discovery-port", str(cl.port + 1000)],
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    time.sleep(1.0)
    base = "submit tests/bin/hello -cores 1 -ram 50 -time 10 -prio 2"
    for line in [base + " -gpu 0 -group 3 -depends-on 1 -bogus",             # 17 words: the last one must not be dropped
                 base + " -preemptible",                                       # an ordinary command still works
                 " " * 300 + "status 1",                                      # leading blanks must not eat the command
                 "a " * 70,                                                    # 70 words
                 "x" * 5000]:                                                  # 5000 characters
        p.stdin.write((line + "\n").encode())
        p.stdin.flush()
        time.sleep(0.4)
    p.stdin.close()
    p.wait(timeout=10)
    out = p.stdout.read().decode(errors="replace")
    check("invalid option '-bogus'" in out, "a 17-word command is read to its last word (the bad flag is reported, not silently dropped)")
    check("Job ID assigned: 1" in out, "a normal submit with -preemptible still works")
    check("[Job 1] Status: QUEUED" in out, "a command after 300 blanks is not cut off")
    check("Too many words" in out, "a 70-word line is refused with a clear message")
    check("too long" in out, "a 5000-character line is refused with a clear message")
    cl.stop()


# ---------------------------------------------------------------- SIGTERM / SIGHUP on a worker
def section_term():
    for sig in (signal.SIGTERM, signal.SIGHUP):
        cl = Cluster(f"term{int(sig)}", workers=2)
        c = login(cl.port, "t")
        c.send(SUBMIT, submit_payload(binary="./sample_test/nap", secs=100), 1)
        c.recv_type(SUBMIT_RESP)
        m = c.recv_type(EVENT, 8)
        time.sleep(0.5)
        # the worker that really runs the job (they register in whatever order they happen to connect)
        victim = next(p_ for i, p_ in enumerate(cl.procs[1:]) if "Job 1 started" in cl.log(f"w{i}"))
        check(subprocess.run(["pgrep", "-x", "nap"], capture_output=True).returncode == 0, f"[{sig.name}] the job is running")
        victim.send_signal(sig)
        try:
            rc = victim.wait(timeout=5)
        except subprocess.TimeoutExpired:
            rc = None
        check(rc == 0, f"[{sig.name}] the worker exits at once with status 0 (got {rc})")
        time.sleep(0.5)
        check(subprocess.run(["pgrep", "-x", "nap"], capture_output=True).returncode != 0, f"[{sig.name}] its job process is gone (no orphan)")
        check(not os.path.exists(f"/tmp/osn_job_1"), f"[{sig.name}] its job directory is gone")
        m = c.recv_type(EVENT, 12)
        check(m is not None and b"SUSPECTED" in m[2], f"[{sig.name}] the owner is warned: SUSPECTED")
        m = c.recv_type(EVENT, 12)
        check(m is not None and b"DEAD" in m[2], f"[{sig.name}] ... then DEAD")
        m = c.recv_type(EVENT, 8)
        check(m is not None and b"(attempt 1) moved back to QUEUED" in m[2], f"[{sig.name}] ... and the job is rescued")
        c.close()
        cl.stop()


SECTIONS = {"prompt": section_prompt, "term": section_term, "fuzz": section_fuzz, "queue": section_queue, "stress": section_stress, "bigfile": section_bigfile,
            "output": section_output, "cli": section_cli}

if __name__ == "__main__":
    want = sys.argv[1:] or list(SECTIONS)
    for name in want:
        print(f"== {name}", flush=True)
        try:
            SECTIONS[name]()
        except Exception as e:      # a crashed section is a failure, not a stack trace the user has to read
            bad(f"{name}: raised {type(e).__name__}: {e}")
        subprocess.run(["pkill", "-9", "-x", "nap"], stderr=subprocess.DEVNULL)
    shutil.rmtree(OUT, ignore_errors=True)
    print()
    print("ALL ROBUSTNESS CHECKS PASSED" if not FAILS else f"{len(FAILS)} CHECK(S) FAILED")
    sys.exit(1 if FAILS else 0)
