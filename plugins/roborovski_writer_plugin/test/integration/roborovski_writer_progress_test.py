#!/usr/bin/env python3

import argparse
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import time

from TestHarness import Utils
from roborovski_writer_store import readManifest

# Slows a replay until its commits are further apart than the log interval and checks every progress line.

Print = Utils.Print

parser = argparse.ArgumentParser()
parser.add_argument("-v", action="store_true")
parser.add_argument("--keep-logs", action="store_true")
args, _ = parser.parse_known_args()
Utils.Debug = args.v

FIXTURE_ENV = "ROBOROVSKI_WRITER_CHAIN_FIXTURE"
fixture = os.environ.get(FIXTURE_ENV)
if not fixture:
    Print(f"SKIPPED: set {FIXTURE_ENV} to the output of roborovski_writer_chain_fixture.py")
    sys.exit(77)

SLICE = 10000
RUN_S, PAUSE_S = 0.01, 0.14
LINE = re.compile(r"Block: (?P<block>\d+) / (?P<target>\d+) \([\d.]+%\)\s+(?P<bps>\d+) BPS \| "
                  r"(?:(?P<stored>already stored)|(?P<bytes>[\d.]+ \w+) \((?P<per_block>\d+) B/blk\) \| "
                  r"(?P<actions>[\d.]+) acts/blk, (?P<transactions>[\d.]+) txns/blk \| glob: (?P<glob>\d+))"
                  r" \| writer: \d+ of (?P<ms>\d+) ms \| commit: \d+ ms \| committed: (?P<committed>\d+)")

work = os.path.join(Utils.TestLogRoot, f"roborovski_writer_progress_test{os.getpid()}")
dataDir = os.path.join(work, "node")
store = os.path.join(dataDir, "roborovski")


def freePort():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def replay(name, stopAfter=None):
    """Replays the fixture in short bursts, to the end or to stopAfter progress lines, and returns those lines."""
    log = os.path.join(work, f"{name}.txt")
    cmd = [Utils.EosServerPath, "--data-dir", dataDir, "--config-dir", dataDir,
           "--plugin", "eosio::roborovski_writer_plugin", "--roborovski-writer-headroom-mb", "256",
           "--roborovski-writer-log-interval", "1", "--http-server-address", f"127.0.0.1:{freePort()}",
           "--p2p-listen-endpoint", "", "--chain-state-db-size-mb", "4096", "--replay-blockchain"]
    with open(log, "w") as out:
        proc = subprocess.Popen(cmd, stdout=out, stderr=subprocess.STDOUT)
    try:
        deadline = time.time() + 300
        while True:
            text = open(log).read()
            if "Roborovski writer started live" in text or (stopAfter and text.count("Block: ") >= stopAfter):
                break
            assert proc.poll() is None, f"{name}: nodeos exited with {proc.returncode}, see {log}"
            assert time.time() < deadline, f"{name}: the replay did not finish within 300 s"
            for _ in range(5):
                time.sleep(RUN_S)
                proc.send_signal(signal.SIGSTOP)
                time.sleep(PAUSE_S)
                proc.send_signal(signal.SIGCONT)
        proc.send_signal(signal.SIGTERM)
        assert proc.wait(timeout=120) == 0, f"{name}: nodeos exited with {proc.returncode}"
    finally:
        if proc.poll() is None:
            proc.send_signal(signal.SIGCONT)
            proc.kill()
            proc.wait()
    lines = []
    for text in open(log):
        if "Block: " in text:
            m = LINE.search(text)
            assert m, f"{name}: the progress line has another format: {text}"
            lines.append(m.groupdict())
            Print(f"{name}: {m.group(0)}")
    return lines


def checkRates(lines, name, first=0):
    for before, line in zip([{"block": first}, *lines], lines):
        blocks = int(line["block"]) - int(before["block"])
        rate = blocks * 1000 / int(line["ms"])
        assert blocks > 0, f"{name}: block {line['block']} did not advance in the interval"
        assert abs(rate - int(line["bps"])) <= 1 + rate / int(line["ms"]), \
            f"{name}: {line['bps']} BPS for {blocks} blocks in {line['ms']} ms"


testSuccessful = False
try:
    os.makedirs(os.path.join(dataDir, "blocks"))
    for name in ("blocks.log", "blocks.index"):
        shutil.copy2(os.path.join(fixture, name), os.path.join(dataDir, "blocks", name))

    lines = replay("write")
    between = [l for l in lines if int(l["block"]) % SLICE > 0 and int(l["block"]) > int(l["committed"])]
    assert len(between) >= 5, f"write: only {len(between)} lines fell between commits"
    checkRates(lines[1:], "write", int(lines[0]["block"]))
    for l in lines:
        assert not l["stored"], f"write: a new block counts as stored: {l}"
        assert int(l["per_block"]) > 0 and float(l["actions"]) >= 1 and float(l["transactions"]) >= 1, \
            f"write: the line shows no content: {l}"
        assert int(l["committed"]) <= int(l["block"]), f"write: committed is past the block: {l}"
    head = readManifest(store)["head"]

    lines = replay("overlap", stopAfter=8)
    assert len(lines) >= 5, f"overlap: only {len(lines)} lines before the replay passed committed block {head}"
    checkRates(lines[1:], "overlap", int(lines[0]["block"]))
    for l in lines:
        assert l["stored"] and int(l["committed"]) == head, f"overlap: the line does not show stored blocks: {l}"
    testSuccessful = True
finally:
    if testSuccessful and not args.keep_logs:
        shutil.rmtree(work)

exit(0 if testSuccessful else 1)
