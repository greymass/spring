#!/usr/bin/env python3

import os
import re
import signal
import struct
import subprocess
import time
import urllib.request

from TestHarness import Cluster, TestHelper, Utils, WalletMgr, CORE_SYMBOL, createAccountKeys
from roborovski_writer_store import (IDOracle, checkContiguous, committedBlockIDs, committedView, latestStderr,
                                     launchExpectingExit, markDead, readManifest, requireCoreverify, verifyStore)

# Splits a 21-producer network at its bridge node, then checks what each writer commits once one branch wins; --activate-if runs it under Savanna. With a trace-patched nodeos and coreindex, coreindex behind a trace_api node on each side is checked too.

Print = Utils.Print

requireCoreverify()
oracle = IDOracle()
args = TestHelper.parse_args({"--activate-if", "--dump-error-details", "--keep-logs", "-v", "--leave-running", "--unshared"})
Utils.Debug = args.v
cluster = Cluster(unshared=args.unshared, keepRunning=args.leave_running, keepLogs=args.keep_logs)
walletMgr = WalletMgr(True, port=TestHelper.DEFAULT_WALLET_PORT)
testSuccessful = False

PARTITION_SECONDS = 60
TRACE_STRIDE = "500"
CONTROLLER_FATAL = "Shutting down due to controller_emit_signal_exception"
traceNodeos = os.environ.get("ROBOROVSKI_TRACE_NODEOS")
coreindex = os.environ.get("ROBOROVSKI_COREINDEX")
traceSides = []


class TraceSide:
    """A trace_api node at the default read mode that dials one producer node, with coreindex behind it."""

    def __init__(self, peer, slot):
        self.dir = os.path.join(Utils.DataDir, f"trace_side_{slot}")
        self.store = os.path.join(self.dir, "core")
        self.traces = os.path.join(self.dir, "traces")
        os.makedirs(self.dir)
        genesis = [a for flag in ("--genesis-json", "--genesis-timestamp") for a in (flag, peer.cmd[peer.cmd.index(flag) + 1])]
        self.procs = []
        traceSides.append(self)
        self.procs.append(self.start("nodeos", [traceNodeos, *genesis, "--data-dir", self.dir, "--config-dir", os.path.join(self.dir, "etc"), "--p2p-listen-endpoint", f"127.0.0.1:{9700 + slot}",
                                                "--http-server-address", f"127.0.0.1:{9720 + slot}", "--p2p-peer-address", f"localhost:{9876 + peer.nodeId}",
                                                "--plugin", "eosio::chain_api_plugin", "--plugin", "eosio::trace_api_plugin", "--trace-no-abis",
                                                "--trace-dir", self.traces, "--trace-slice-stride", TRACE_STRIDE]))
        waitFor(lambda: os.path.isdir(self.traces) and any(n.startswith("trace_index_") for n in os.listdir(self.traces)), 60, f"trace files in {self.traces}")
        self.procs.append(self.start("coreindex", [coreindex, "--index-storage", self.store, "--trace-dir", self.traces, "--stride", TRACE_STRIDE,
                                                   "--zstd", "--http-listen", "none", "--http-socket", "none", "--stream-enabled=false"]))

    def start(self, name, cmd):
        with open(os.path.join(self.dir, f"{name}.log"), "w") as log:
            return subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT)

    def head(self):
        assert all(p.poll() is None for p in self.procs), f"nodeos or coreindex in {self.dir} exited: {[p.poll() for p in self.procs]}"
        return readManifest(self.store)["head"] if os.path.exists(os.path.join(self.store, "control", "manifest")) else 0

    def entries(self):
        """Block IDs per height, in the order trace_api wrote them."""
        ids = {}
        for name in sorted(n for n in os.listdir(self.traces) if n.startswith("trace_index_")):
            with open(os.path.join(self.traces, name), "rb") as f:
                raw = f.read()
            at = 4
            while at < len(raw):
                if raw[at] == 0:
                    ids.setdefault(struct.unpack_from("<I", raw, at + 33)[0], []).append(raw[at + 1:at + 33].hex())
                at += 45 if raw[at] == 0 else 5
        return ids

    def stop(self):
        for p in reversed(self.procs):
            if p.poll() is None:
                p.send_signal(signal.SIGTERM)
                p.wait(timeout=60)


def store(node):
    return os.path.join(Utils.getNodeDataDir(node.nodeId), "roborovski")


def metric(node, name):
    with urllib.request.urlopen(f"http://{node.host}:{node.port}/v1/roborovski_writer/metrics", timeout=5) as r:
        text = r.read().decode()
    found = re.search(rf"^roborovski_writer_{name} (\S+)$", text, re.M)
    assert found, f"node {node.nodeId} has no {name} metric"
    return float(found.group(1))


def waitFor(cond, timeout, what):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if cond():
            return
        time.sleep(1)
    raise AssertionError(f"timed out waiting for {what}")


try:
    TestHelper.printSystemInfo("BEGIN")
    cluster.setWalletMgr(walletMgr)

    writerArgs = "--plugin eosio::roborovski_writer_plugin --roborovski-writer-headroom-mb 256"
    if cluster.launch(topo="bridge", pnodes=2, totalNodes=3, totalProducers=21, activateIF=args.activate_if, biosFinalizer=False,
                      specificExtraNodeosArgs={0: writerArgs, 1: writerArgs, 2: writerArgs},
                      extraNodeosArgs=" --production-pause-vote-timeout-ms 0 ") is False:
        Utils.cmdError("launcher")
        Utils.errorExit("Failed to stand up cluster.")
    cluster.validateAccounts(None)

    accounts = createAccountKeys(5)
    for i, account in enumerate(accounts):
        account.name = "tester" + str(i + 1) * 6
    wallet = walletMgr.create("test", [cluster.eosioAccount] + accounts)
    for _, account in cluster.defProducerAccounts.items():
        walletMgr.importKey(account, wallet, ignoreDupKeyWarning=True)

    prodNodes, producers, bridge = [], [], None
    for i in range(3):
        node = cluster.getNode(i)
        node.producers = Cluster.parseProducers(i)
        if not node.producers:
            bridge = node
            continue
        for prod in node.producers:
            node.regproducer(cluster.defProducerAccounts[prod], "http::/mysite.com", 0, waitForTransBlock=False,
                             exitOnError=True)
        prodNodes.append(node)
        producers.extend(node.producers)
    assert bridge is not None and len(prodNodes) == 2

    for account in accounts:
        bridge.createInitializeAccount(account, cluster.eosioAccount, stakedDeposit=0, waitForTransBlock=True,
                                       stakeNet=1000, stakeCPU=1000, buyRAM=1000, exitOnError=True)
        bridge.transferFunds(cluster.eosioAccount, account, f"100000000.0000 {CORE_SYMBOL}", "test transfer",
                             waitForTransBlock=True)
        bridge.delegatebw(account, 20000000.0000, 20000000.0000, waitForTransBlock=False, exitOnError=True)
    cluster.waitOnClusterSync(blockAdvancing=5)
    for i, account in enumerate(accounts):
        trans = prodNodes[i % 2].vote(account, producers, waitForTransBlock=False)
    cluster.waitOnClusterSync(blockAdvancing=5)
    bridge.getNextCleanProductionCycle(trans)
    cluster.biosNode.kill(signal.SIGTERM)

    writers = prodNodes + [bridge]
    finalizers = bridge.processUrllibRequest("chain", "get_finalizer_info")["payload"]
    assert bool(finalizers["active_finalizer_policy"]) == args.activate_if, f"unexpected finality mode: {finalizers}"
    for w in writers:
        waitFor(lambda: os.path.exists(os.path.join(store(w), "control", "manifest")), 60, f"node {w.nodeId} first commit")

    if traceNodeos and coreindex:
        for i, n in enumerate(prodNodes):
            TraceSide(n, i)
        caughtUp = min(n.getIrreversibleBlockNum() for n in prodNodes)
        waitFor(lambda: all(t.head() >= caughtUp for t in traceSides), 300, f"coreindex to store block {caughtUp}")
    else:
        Print("No trace-patched nodeos and coreindex given, so trace_api mode is left out")

    references = {}
    for w in writers:
        references[w.nodeId] = committedView(store(w))
        checkContiguous(references[w.nodeId][0], references[w.nodeId][1], f"node {w.nodeId} reference")
        verifyStore(store(w), f"node {w.nodeId} reference", oracle)
    libBefore = min(n.getIrreversibleBlockNum() for n in prodNodes)
    splitHead = max(n.getHeadBlockNum() for n in prodNodes)
    Print(f"Partition the producers at head {splitHead}, LIB {libBefore} by stopping the bridge for {PARTITION_SECONDS} s")
    bridge.kill(signal.SIGTERM)
    markDead(bridge)
    time.sleep(PARTITION_SECONDS)

    heads = [n.getHeadBlockNum() for n in prodNodes]
    libs = [n.getIrreversibleBlockNum() for n in prodNodes]
    pending = [metric(n, "pending_blocks") for n in prodNodes]
    Print(f"During the partition: heads {heads}, LIBs {libs}, writer pending blocks {pending}")
    # Without instant finality, blocks from before the split still gain confirmations on each side.
    stalledAt = libBefore + 10 if args.activate_if else splitHead + 10
    assert all(lib < stalledAt for lib in libs), f"finality did not stall: LIBs {libs} from {libBefore}"
    above = [h - lib for h, lib in zip(heads, libs)]
    assert all(p > 0 and abs(p - a) <= 2 for p, a in zip(pending, above)), \
        f"the writers' buffers {pending} do not hold the {above} blocks above LIB during the stall"
    assert max(pending) >= 20, f"the writers' buffers did not grow during the stall: {pending}"
    branches = [{b: n.getBlock(b)["id"] for b in range(libBefore + 1, h + 1)} for n, h in zip(prodNodes, heads)]
    committedDuring = [readManifest(store(n))["head"] for n in prodNodes]
    libsAfter = [n.getIrreversibleBlockNum() for n in prodNodes]
    assert all(c <= lib for c, lib in zip(committedDuring, libsAfter)), \
        f"a writer committed past its LIB: {committedDuring}, LIBs {libsAfter}"

    Print("Reconnect the producers through the bridge")
    assert bridge.relaunch(timeout=120), "the bridge did not restart"
    partitionTop = max(heads)
    waitFor(lambda: min(n.getIrreversibleBlockNum() for n in prodNodes) > partitionTop + 5, 600,
            f"finality to pass block {partitionTop}")
    def drained(node):
        pending = metric(node, "pending_blocks")
        return pending < 10 or pending <= node.getHeadBlockNum() - node.getIrreversibleBlockNum() + 2

    waitFor(lambda: all(drained(n) for n in prodNodes), 120, "the buffers to drain")

    final = prodNodes[0]
    top = min(final.getIrreversibleBlockNum(), *(readManifest(store(w))["head"] for w in writers))
    nums = list(range(libBefore - 5, top + 1))
    chain = {n: final.getBlock(n)["id"] for n in nums}
    losing = [(n.nodeId, sorted(b for b, i in br.items() if chain.get(b) not in (None, i)))
              for n, br in zip(prodNodes, branches)]
    losing = [(nodeId, lost) for nodeId, lost in losing if lost]
    assert losing, "neither side produced a block the winning branch replaced, so no writer saw competing branches"
    for nodeId, lost in losing:
        Print(f"Node {nodeId} buffered its own blocks {lost[0]}-{lost[-1]} before the other branch replaced them")
    for w in writers:
        m, blocks, _, _ = committedView(store(w))
        checkContiguous(m, blocks, f"node {w.nodeId}")
        ids = committedBlockIDs(store(w), nums)
        wrong = [n for n in nums if ids.get(n) != chain[n]]
        assert not wrong, f"node {w.nodeId} committed blocks {wrong[:5]} that are not on the winning branch"
        verifyStore(store(w), f"node {w.nodeId} after the partition", oracle, references[w.nodeId])
    Print(f"Every writer committed only winning-branch blocks {nums[0]}-{nums[-1]}")

    if traceSides:
        waitFor(lambda: all(t.head() >= top for t in traceSides), 120, f"coreindex to store block {top}")
        replaced = []
        for i, t in enumerate(traceSides):
            t.stop()
            written = t.entries()
            replaced.append([b for b in nums if written[b][0] != chain[b] and written[b][-1] == chain[b]])
            ids = committedBlockIDs(t.store, nums)
            wrong = [b for b in nums if ids.get(b) != chain[b]]
            assert not wrong, f"coreindex on side {i} stored blocks {wrong[:5]} that are not on the winning branch"
            verifyStore(t.store, f"coreindex on side {i} after the partition", oracle)
        assert any(replaced), "neither trace_api node wrote a losing block before the winning one"
        Print(f"coreindex stored only winning-branch blocks; trace_api wrote {[len(r) for r in replaced]} losing blocks first")

    what = "the buffer bound"
    bridge.kill(signal.SIGTERM)
    markDead(bridge)
    before = committedView(store(bridge))
    bufDir = os.path.join(store(bridge), "buffer")
    bufBefore = {f: os.path.getsize(os.path.join(bufDir, f)) for f in os.listdir(bufDir)}
    code = launchExpectingExit(bridge, {"--roborovski-writer-buffer-limit-mb": "0"}, 120)
    i = bridge.cmd.index("--roborovski-writer-buffer-limit-mb")
    del bridge.cmd[i:i + 2]
    log = latestStderr(bridge)
    assert code is not None, f"{what}: the writer kept running past its buffer bound"
    assert CONTROLLER_FATAL in log and "MiB bound" in log, f"{what}: the writer did not stop on the bound"
    after = committedView(store(bridge))
    assert after[1:] == before[1:], f"{what}: committed history changed"
    for f, size in bufBefore.items():
        path = os.path.join(bufDir, f)
        assert os.path.exists(path) and os.path.getsize(path) >= size, f"{what}: buffer file {f} lost data"
    assert bridge.relaunch(timeout=120), "the bridge did not restart after the bound"
    waitFor(lambda: readManifest(store(bridge))["head"] > before[0]["head"] + 5, 120, f"{what} recovery")
    m, blocks, _, _ = committedView(store(bridge))
    checkContiguous(m, blocks, f"{what} recovery")
    verifyStore(store(bridge), f"{what} recovery", oracle, before)
    Print(f"{what}: the writer stopped with its buffer intact and continued after a restart")

    for node in cluster.getNodes():
        node.kill(signal.SIGTERM)
        markDead(node)
    oracle.check(os.path.join(Utils.getNodeDataDir(prodNodes[0].nodeId), "blocks"))

    testSuccessful = True
finally:
    for t in traceSides:
        t.stop()
    TestHelper.shutdown(cluster, walletMgr, testSuccessful=testSuccessful, dumpErrorDetails=args.dump_error_details)

exit(0 if testSuccessful else 1)
