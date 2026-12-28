#!/usr/bin/env python3

import hashlib
import os
import shutil
import signal
import struct
import time

from TestHarness import Cluster, TestHelper, Utils, WalletMgr
from roborovski_writer_store import (IDOracle, checkContiguous, checkKept, committedView, crc32c, headSlice, latestStderr,
                                     launchExpectingExit, markDead, readManifest, requireCoreverify, rewriteHeadID,
                                     verifyStore, waitForExit)

# One scenario per row of the writer's restart and recovery table; the removed-suffix row is in the rotation test.

Print = Utils.Print

args = TestHelper.parse_args({"--dump-error-details", "--keep-logs", "-v", "--leave-running", "--unshared"})
Utils.Debug = args.v
cluster = Cluster(unshared=args.unshared, keepRunning=args.leave_running, keepLogs=args.keep_logs)
walletMgr = WalletMgr(True, port=TestHelper.DEFAULT_WALLET_PORT)
testSuccessful = False

prodNodeId = 0
writerId = 1
snapWriterId = 2
FAULT_ENV = "ROBOROVSKI_WRITER_FAULT"
REPLAY = "--replay-blockchain"
BINDING = "store.binding"
requireCoreverify()
oracle = IDOracle()


def outputDigest(store):
    """Digest of each core and ABI file a writer owns, leaving out its lock and the buffer."""
    digests = {}
    for dirpath, dirs, files in os.walk(store):
        dirs[:] = [d for d in dirs if d != "buffer"]
        for name in files:
            if name == "writer.lock":
                continue
            path = os.path.join(dirpath, name)
            with open(path, "rb") as f:
                digests[os.path.relpath(path, store)] = hashlib.sha256(f.read()).hexdigest()
    return digests


def smallFiles(store, names):
    contents = {}
    for rel in names:
        path = os.path.join(store, rel)
        if os.path.getsize(path) <= 65536:
            with open(path, "rb") as f:
                contents[rel] = f.read()
    return contents


def changedFiles(before, after):
    return sorted(k for k in before.keys() | after.keys() if before.get(k) != after.get(k))


def stop(node):
    node.kill(signal.SIGTERM)
    markDead(node)


def relaunch(node, chainArg=None):
    assert node.relaunch(chainArg=chainArg, timeout=120), f"node {node.nodeId} did not restart"
    for flag in (REPLAY, "--snapshot"):
        while flag in node.cmd:
            i = node.cmd.index(flag)
            node.cmd.pop(i)
            if flag == "--snapshot":
                node.cmd.pop(i)


def waitCommitted(store, target, what, timeout=120):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            if readManifest(store)["head"] >= target:
                return
        except (OSError, AssertionError, struct.error):
            pass
        time.sleep(0.5)
    raise AssertionError(f"{what}: the writer did not commit block {target} within {timeout} s")


def keptAndContinues(prodNode, store, before, what):
    waitCommitted(store, max(prodNode.getIrreversibleBlockNum(), before[0]["head"]) + 3, what)
    now = committedView(store)
    checkContiguous(now[0], now[1], what)
    assert now[0]["epoch"] == before[0]["epoch"], f"{what}: the epoch changed"
    verifyStore(store, what, oracle, before, now)
    return now[0], now[1]


def reference(store, what):
    """The committed view before a fault, checked by the same validator and oracle as the result."""
    view = committedView(store)
    checkContiguous(view[0], view[1], f"{what} reference")
    verifyStore(store, f"{what} reference", oracle)
    return view


def bindingChainID(root):
    with open(os.path.join(root, BINDING), "rb") as f:
        return f.read()[16:48]


def forgetChainID(root):
    """Rewrites a binding as a writer leaves it before the chain ID is known: zero chain ID, valid checksum."""
    path = os.path.join(root, BINDING)
    with open(path, "rb") as f:
        b = bytearray(f.read())
    b[16:48] = bytes(32)
    b[92:96] = struct.pack("<I", crc32c(bytes(b[:92])))
    with open(path, "wb") as f:
        f.write(b)


def killedAtStartup(node, point, what):
    """Starts a stopped writer armed to die at a startup fault point and checks it died there."""
    os.environ[FAULT_ENV] = f"{point}:kill"
    try:
        code = launchExpectingExit(node, {}, 180)
    finally:
        del os.environ[FAULT_ENV]
    assert code == -signal.SIGKILL, f"{what}: writer exit {code}, expected SIGKILL at {point}"
    assert f"ROBOROVSKI_WRITER_FAULT reached {point}" in latestStderr(node), f"{what}: the log does not show {point}"


CONTROLLER_FATAL = "Shutting down due to controller_emit_signal_exception"


def refuses(node, store, flags, chainArgs, message, what, atStartup, timeout=180):
    """Starts a stopped writer that must stop on its own, and checks it named the problem and rewrote nothing."""
    digest = outputDigest(store)
    small = smallFiles(store, digest)
    swap = dict(flags)
    for k, v in chainArgs:
        swap[k] = v
    code = launchExpectingExit(node, swap, timeout)
    for k, _ in chainArgs:
        while k in node.cmd:
            i = node.cmd.index(k)
            node.cmd.pop(i)
            if i < len(node.cmd) and not node.cmd[i].startswith("--"):
                node.cmd.pop(i)
    assert code is not None, f"{what}: the writer kept running"
    log = latestStderr(node)
    if atStartup:
        assert code != 0, f"{what}: nodeos exited 0 after a startup failure"
    else:
        assert CONTROLLER_FATAL in log, f"{what}: nodeos did not stop through the controller-fatal path"
    assert message in log, f"{what}: the log does not contain '{message}'"
    changed = changedFiles(digest, outputDigest(store))
    if changed:
        for rel in changed:
            path = os.path.join(store, rel)
            size = os.path.getsize(path) if os.path.exists(path) else None
            Print(f"{what}: {rel} changed, now {size} bytes; before: {small.get(rel, '(large)')}")
            if size is not None and size <= 65536:
                with open(path, "rb") as f:
                    Print(f"{what}: {rel} after: {f.read()!r}")
    assert not changed, f"{what}: core storage or the ABI cache changed: {changed}"
    Print(f"{what}: stopped with exit {code} and changed nothing")


def takeSnapshot(prodNode):
    ret = prodNode.createSnapshot()
    assert ret is not None, "snapshot creation failed"
    payload = ret["payload"]
    return payload["snapshot_name"], payload["head_block_num"]


def holdsNoHistory(store):
    if not os.path.isdir(store):
        return True
    if any(d.startswith("history_") for d in os.listdir(store)):
        return False
    try:
        return readManifest(store)["head"] == 0
    except (OSError, AssertionError, struct.error):
        return True


def freshFromSnapshot(node, snapshot):
    node.removeDataDir()
    relaunch(node, f"--snapshot {snapshot}")


try:
    TestHelper.printSystemInfo("BEGIN")
    cluster.setWalletMgr(walletMgr)

    writerArgs = "--plugin eosio::roborovski_writer_plugin --roborovski-writer-headroom-mb 256"
    specificExtraNodeosArgs = {
        prodNodeId: "--plugin eosio::producer_api_plugin --production-pause-vote-timeout-ms 0",
        writerId: writerArgs,
        snapWriterId: writerArgs,
    }
    if cluster.launch(topo="mesh", pnodes=1, totalNodes=3, activateIF=True, biosFinalizer=False,
                      specificExtraNodeosArgs=specificExtraNodeosArgs) is False:
        Utils.cmdError("launcher")
        Utils.errorExit("Failed to stand up cluster.")
    cluster.waitOnClusterSync(blockAdvancing=5)
    cluster.biosNode.kill(signal.SIGTERM)

    prodNode = cluster.getNode(prodNodeId)
    writer = cluster.getNode(writerId)
    snapWriter = cluster.getNode(snapWriterId)
    store = os.path.join(Utils.getNodeDataDir(writerId), "roborovski")
    snapStore = os.path.join(Utils.getNodeDataDir(snapWriterId), "roborovski")
    stop(snapWriter)
    waitCommitted(store, 2, "genesis start", 60)

    what = "nodeos resumes behind published history"
    Print(f"{what}: stop the writer and replay from the block log")
    stop(writer)
    before = committedView(store)
    relaunch(writer, REPLAY)
    keptAndContinues(prodNode, store, before, what)
    Print(f"{what}: kept blocks {min(before[1])}-{before[0]['head']} and continued")

    what = "nodeos resumes ahead of core storage with the buffer"
    headAtStop = writer.getHeadBlockNum()
    stop(writer)
    before = committedView(store)
    stopped = before[0]["head"]
    assert headAtStop > stopped, f"{what}: nodeos head {headAtStop} is not above committed block {stopped}"
    assert f"stopped at committed block {stopped}" in latestStderr(writer), f"{what}: no clean stop log"
    relaunch(writer)
    keptAndContinues(prodNode, store, before, what)
    Print(f"{what}: blocks {stopped + 1}-{headAtStop}, which nodeos did not execute again, came from the buffer")

    what = "required output is in neither committed storage nor the buffer"
    headAtStop = writer.getHeadBlockNum()
    stop(writer)
    stopped = readManifest(store)["head"]
    assert headAtStop > stopped, f"{what}: nodeos head {headAtStop} is not above committed block {stopped}"
    buffer = os.path.join(store, "buffer")
    for name in os.listdir(buffer):
        if name != "writer.lock":
            os.remove(os.path.join(buffer, name))
    refuses(writer, store, {}, [], "is in neither committed storage nor the buffer", what, False)
    before = committedView(store)
    relaunch(writer, REPLAY)
    keptAndContinues(prodNode, store, before, f"{what}, recovered by replay")

    what = "an append or publication was interrupted"
    stop(writer)
    ref = reference(store, what)
    os.environ[FAULT_ENV] = f"core_synced:kill:{prodNode.getIrreversibleBlockNum() + 8}"
    try:
        relaunch(writer)
        code = waitForExit(writer, 180)
    finally:
        del os.environ[FAULT_ENV]
    assert code == -signal.SIGKILL, f"{what}: writer exit {code}, expected SIGKILL"
    markDead(writer)
    assert "ROBOROVSKI_WRITER_FAULT reached core_synced" in latestStderr(writer), f"{what}: the log does not show core_synced"
    before = committedView(store)
    checkKept(ref, before, f"{what} after the kill")
    assert before[0]["head"] > ref[0]["head"], f"{what}: nothing was committed past the reference before the kill"
    relaunch(writer, REPLAY)
    keptAndContinues(prodNode, store, ref, what)
    keptAndContinues(prodNode, store, before, f"{what}, against the view the kill left")
    Print(f"{what}: committed blocks through {before[0]['head']} kept, none stored twice")

    what = "the committed head record differs from the stored head block"
    stop(writer)
    controlPaths = [os.path.join(store, "control", name) for name in ("manifest", "published")]
    with open(controlPaths[0], "rb") as f:
        original = f.read()
    forged = bytearray(original)
    forged[64] ^= 0xFF
    forged[124:128] = struct.pack("<I", crc32c(bytes(forged[:124])))
    for path in controlPaths:
        with open(path, "wb") as f:
            f.write(forged)
    head = readManifest(store)["head"]
    refuses(writer, store, {}, [], f"committed head block {head}", what, True)
    for path in controlPaths:
        with open(path, "wb") as f:
            f.write(original)
    before = committedView(store)
    relaunch(writer, REPLAY)
    keptAndContinues(prodNode, store, before, f"{what}, after the operator restored the manifest")

    what = "committed history has a conflicting identity"
    stop(writer)
    before = committedView(store)
    sliceDir, _ = headSlice(store)
    saved = {p: open(p, "rb").read() for p in controlPaths + [os.path.join(sliceDir, n) for n in ("data.log", "blocks.index")]}
    num, _ = rewriteHeadID(store)
    refuses(writer, store, {}, [(REPLAY, None)], "in committed history; stop and repair core storage", what, False)
    for path, data in saved.items():
        with open(path, "wb") as f:
            f.write(data)
    relaunch(writer, REPLAY)
    keptAndContinues(prodNode, store, before, f"{what}, after the operator restored block {num}")

    what = "nodeos cannot open its saved state after a crash"
    ref = committedView(store)
    writer.kill(signal.SIGKILL)
    markDead(writer)
    before = committedView(store)
    checkKept(ref, before, f"{what} after the kill")
    code = launchExpectingExit(writer, {}, 60)
    assert code not in (None, 0), f"{what}: nodeos started on a dirty database (exit {code})"
    after = committedView(store)
    assert after[1:] == before[1:], f"{what}: committed history changed"
    relaunch(writer, REPLAY)
    keptAndContinues(prodNode, store, before, what)
    Print(f"{what}: nodeos exited {code}; committed history kept and replay continued it")

    what = "the ABI history is missing at startup"
    stop(writer)
    ref = reference(store, what)
    abiData = os.path.join(store, "abis", "abis.dat")
    os.rename(abiData, abiData + ".aside")
    refuses(writer, store, {}, [], "ABI cache holds 0 data", what, True)
    os.rename(abiData + ".aside", abiData)
    relaunch(writer, REPLAY)
    keptAndContinues(prodNode, store, ref, f"{what}, after the operator restored abis.dat")

    what = "adoption interrupted between the binding writes"
    stop(writer)
    ref = reference(store, what)
    for path in (os.path.join(store, "control"), os.path.join(store, "buffer")):
        shutil.rmtree(path)
    for root in (store, os.path.join(store, "abis")):
        os.remove(os.path.join(root, BINDING))
    killedAtStartup(writer, "core_binding_written", what)
    assert os.path.exists(os.path.join(store, BINDING)), f"{what}: no core binding after the kill"
    assert not os.path.exists(os.path.join(store, "abis", BINDING)), f"{what}: the ABI binding was written before the kill"
    assert not os.path.exists(os.path.join(store, "control", "manifest")), f"{what}: a manifest preceded the ABI binding"
    relaunch(writer, REPLAY)
    keptAndContinues(prodNode, store, ref, what)
    Print(f"{what}: the restart finished the adoption of blocks {min(ref[1])}-{ref[0]['head']}")

    what = "chain ID recording interrupted between the binding writes"
    stop(writer)
    ref = reference(store, what)
    chainID = bindingChainID(store)
    assert chainID != bytes(32), f"{what}: the store has no chain ID to record again"
    for root in (store, os.path.join(store, "abis")):
        forgetChainID(root)
    killedAtStartup(writer, "chain_id_core_written", what)
    assert bindingChainID(store) == chainID, f"{what}: the core binding does not hold the chain ID"
    assert bindingChainID(os.path.join(store, "abis")) == bytes(32), f"{what}: the ABI binding was written before the kill"
    relaunch(writer, REPLAY)
    keptAndContinues(prodNode, store, ref, what)
    assert bindingChainID(os.path.join(store, "abis")) == chainID, f"{what}: the restart did not record the chain ID"
    Print(f"{what}: the restart recorded the chain ID in the ABI binding and kept the history")

    what = "new core store and ABI cache from a snapshot"
    snapshot, snapHead = takeSnapshot(prodNode)
    Print(f"{what}: snapshot at block {snapHead}")
    genesisCmd = snapWriter.cmd[:]
    shutil.rmtree(snapStore, ignore_errors=True)
    snapWriter.removeDataDir()
    code = launchExpectingExit(snapWriter, {"--snapshot": snapshot}, 180)
    snapWriter.cmd = genesisCmd[:]
    assert code not in (None, 0), f"{what}: nodeos exit {code}, expected a refusal"
    assert f"cannot start a new store at block {snapHead + 1}" in latestStderr(snapWriter), \
        f"{what}: the log does not name block {snapHead + 1}"
    assert holdsNoHistory(snapStore), f"{what}: the refused store holds history"
    Print(f"{what}: refused with exit {code} and wrote no history")

    what = "new core store and ABI cache from genesis"
    shutil.rmtree(snapStore, ignore_errors=True)
    snapWriter.removeDataDir()
    assert snapWriter.relaunch(skipGenesis=False, timeout=120), f"{what}: nodeos did not start from genesis"
    waitCommitted(snapStore, snapHead + 20, what)
    m, blocks, _, _ = committedView(snapStore)
    checkContiguous(m, blocks, what)
    assert min(blocks) == 2, f"{what}: history starts at {min(blocks)}, expected 2"
    assert readManifest(snapStore)["abiFloor"] == 0, f"{what}: the ABI floor is not 0"
    assert "history starts at block 2" in latestStderr(snapWriter), f"{what}: no seed log line"
    verifyStore(snapStore, what, oracle)
    stop(snapWriter)
    Print(f"{what}: history from block 2 through {readManifest(snapStore)['head']}")

    what = "new core store on chain state past block 1"
    kept = snapStore + ".kept"
    os.rename(snapStore, kept)
    code = launchExpectingExit(snapWriter, {}, 180)
    snapWriter.cmd = genesisCmd[:]
    assert code not in (None, 0), f"{what}: nodeos exit {code}, expected a refusal"
    assert "cannot start a new store at block" in latestStderr(snapWriter), f"{what}: no refusal in the log"
    assert holdsNoHistory(snapStore), f"{what}: the refused store holds history"
    Print(f"{what}: refused with exit {code} and wrote no history")

    what = "new core store from a snapshot below the block log's head"
    snapWriter.removeDataDir(rmBlocks=False)
    code = launchExpectingExit(snapWriter, {"--snapshot": snapshot}, 180)
    snapWriter.cmd = genesisCmd[:]
    log = latestStderr(snapWriter)
    assert code not in (None, 0), f"{what}: nodeos exit {code}, expected a refusal"
    assert "Roborovski writer failed in block start" in log, f"{what}: the refusal did not come from the first block"
    assert f"cannot start a new store at block {snapHead + 1}" in log, f"{what}: the log does not name block {snapHead + 1}"
    assert holdsNoHistory(snapStore), f"{what}: the refused store holds history"
    shutil.rmtree(snapStore)
    os.rename(kept, snapStore)
    Print(f"{what}: refused with exit {code} and wrote no history")

    what = "snapshot too new to execute the first missing block"
    stopped = readManifest(snapStore)["head"]
    while prodNode.getIrreversibleBlockNum() < stopped + 10:
        time.sleep(0.5)
    newSnapshot, newHead = takeSnapshot(prodNode)
    assert newHead > stopped + 1, f"{what}: the new snapshot at {newHead} is not past block {stopped + 1}"
    snapWriter.removeDataDir()
    refuses(snapWriter, snapStore, {}, [("--snapshot", newSnapshot)],
            f"cannot name block {stopped + 1}; restore from a snapshot at or below block {stopped}", what, True)

    what = "compatible history through N with a snapshot at or below N"
    before = committedView(snapStore)
    assert snapHead <= before[0]["head"]
    freshFromSnapshot(snapWriter, snapshot)
    keptAndContinues(prodNode, snapStore, before, what)
    Print(f"{what}: verified blocks {snapHead + 1}-{before[0]['head']} and appended from {before[0]['head'] + 1}")

    for node in (writer, snapWriter, prodNode):
        stop(node)
    oracle.check(os.path.join(Utils.getNodeDataDir(prodNodeId), "blocks"))

    testSuccessful = True
finally:
    TestHelper.shutdown(cluster, walletMgr, testSuccessful=testSuccessful, dumpErrorDetails=args.dump_error_details)

exit(0 if testSuccessful else 1)
