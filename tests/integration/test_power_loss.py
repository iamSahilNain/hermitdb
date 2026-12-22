#!/usr/bin/env python3
"""Power-loss check for --fsync=always.

SIGKILL keeps the page cache, so it cannot catch a reply that was sent before
its fsync. Here a preloaded shim lets K fsyncs succeed, then fails the rest.
Afterwards the log is cut to the bytes the last good fsync covered, which is
what a power cut could leave behind. Everything a client was told, by a write
acknowledgment or by a read, must still be there after a restart.
"""
import os
import random
import sys
import threading

from hermit_test_lib import Client, RespError, Server, binary_from_argv, encode, expect

BINARY = binary_from_argv()
SHIM = sys.argv[2]
WRITERS, READERS, PIPELINE = 6, 2, 8
FLAGS = ["--wal", "--fsync=always"]


def run_round(good_fsyncs):
    promised, failures = {}, []
    lock = threading.Lock()
    progress = [0] * WRITERS

    def writer(port, w):
        c = Client(port)
        try:
            for base in range(0, 1_000_000, PIPELINE):
                batch = [(f"w{w}:{n}", f"v{w}:{n}") for n in range(base, base + PIPELINE)]
                c.send_raw(b"".join(encode("SET", k, v) for k, v in batch))
                progress[w] = base + PIPELINE
                for k, v in batch:
                    reply = c.read_reply()
                    if isinstance(reply, RespError):
                        with lock:
                            failures.append(reply.message)
                        return
                    with lock:
                        promised[k] = v
        except OSError:
            pass  # the server has stopped
        finally:
            c.close()

    def reader(port, seed):
        rng, c = random.Random(seed), Client(port)
        try:
            while True:
                w = rng.randrange(WRITERS)
                n = max(0, progress[w] - 1 - rng.randrange(2 * PIPELINE))
                reply = c.cmd("GET", f"w{w}:{n}")
                if isinstance(reply, RespError):
                    return
                if reply is not None:
                    with lock:
                        promised[f"w{w}:{n}"] = reply.decode()
        except OSError:
            pass
        finally:
            c.close()

    srv = Server(BINARY, extra_args=FLAGS)
    log = os.path.join(srv.data_dir, "durable_bytes")
    env = {"LD_PRELOAD": SHIM, "HERMIT_FSYNC_OK": str(good_fsyncs), "HERMIT_FSYNC_LOG": log}
    os.environ.update(env)
    try:
        srv.start()
    finally:
        for name in env:
            del os.environ[name]
    srv._expected_signals.add(1)  # stopping with an error is the correct outcome

    with srv:
        threads = [threading.Thread(target=writer, args=(srv.port, w)) for w in range(WRITERS)]
        threads += [threading.Thread(target=reader, args=(srv.port, r)) for r in range(READERS)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        expect(srv.proc.wait(timeout=10) == 1, "server must exit 1 after an fsync failure")
        expect(all(m.startswith("MISCONF") for m in failures), f"unexpected errors: {failures}")
        expect(failures, "no client was told about the failed fsync")

        durable = int(open(log).read()) if os.path.exists(log) else 0
        os.truncate(os.path.join(srv.data_dir, "wal.resp"), durable)
        with Server(BINARY, extra_args=FLAGS, data_dir=srv.data_dir) as restarted:
            c = Client(restarted.port)
            lost = [k for k, v in promised.items() if c.cmd("GET", k) != v.encode()]
            c.close()
        expect(not lost, f"{good_fsyncs} good fsyncs: {len(lost)} of {len(promised)} promised "
                         f"keys lost, e.g. {lost[:3]}")
    return len(promised)


total = sum(run_round(k) for k in (0, 1, 2, 5, 20, 60, 150, 400))
expect(total > 0, "no write was ever acknowledged; the test proved nothing")
print(f"OK ({total} promised keys, none lost)")
