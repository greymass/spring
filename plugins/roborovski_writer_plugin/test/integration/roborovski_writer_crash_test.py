#!/usr/bin/env python3

import os
import signal
import time

from TestHarness import Cluster, TestHelper, Utils, WalletMgr
from roborovski_writer_store import (HeadWatcher, IDOracle, checkContiguous, checkKept, committedView, latestStderr, markDead,
                                     readManifest, requireCoreverify, servedHead, verifyStore, waitForExit)

# Kills the writer at each live persistence boundary and checks recovery without operator action.

Print = Utils.Print

requireCoreverify()
args = TestHelper.parse_args({"--dump-error-details", "--keep-logs", "-v", "--leave-running", "--unshared"})
Utils.Debug = args.v
cluster = Cluster(unshared=args.unshared, keepRunning=args.leave_running, keepLogs=args.keep_logs)
walletMgr = WalletMgr(True, port=TestHelper.DEFAULT_WALLET_PORT)
testSuccessful = False

prodNodeId = 0
writerNodeId = 1
FAULT_ENV = "ROBOROVSKI_WRITER_FAULT"
LIVE_POINTS = ["buffer_synced", "abi_synced", "core_synced", "manifest_renamed", "manifest_dir_synced", "published_renamed"]


def crashAndRecover(prodNode, writer, store, point, oracle):
    Print(f"Fault {point}: stop the writer and record the committed reference")
    writer.kill(signal.SIGTERM)
    reference = committedView(store)
    checkContiguous(reference[0], reference[1], f"{point} reference")
    assert reference[2] and reference[3], f"{point}: the reference holds no committed ABI content"
    verifyStore(store, f"{point} reference", oracle)

    fromBlock = prodNode.getIrreversibleBlockNum() + 8
    os.environ[FAULT_ENV] = f"{point}:kill:{fromBlock}"
    try:
        writer.relaunch(timeout=30)
        code = waitForExit(writer, 180)
    finally:
        del os.environ[FAULT_ENV]
    assert code == -signal.SIGKILL, f"{point}: writer exit {code}, expected SIGKILL"
    markDead(writer)
    log = latestStderr(writer)
    assert f"ROBOROVSKI_WRITER_FAULT reached {point}" in log, f"{point}: the log does not show the fault point"

    killed = committedView(store)
    checkContiguous(killed[0], killed[1], f"{point} after the kill")
    checkKept(reference, killed, f"{point} after the kill")
    assert killed[0]["head"] > reference[0]["head"], \
        f"{point}: the writer committed nothing past the reference block {reference[0]['head']} before the kill"
    Print(f"Fault {point}: killed with block {killed[0]['head']} committed; restart with the replay a dirty chainbase needs")

    watcher = HeadWatcher(store, servedHead(store))
    watcher.start()
    replay = None if "--replay-blockchain" in writer.cmd else "--replay-blockchain"
    assert writer.relaunch(chainArg=replay, timeout=120), f"{point}: writer did not restart"
    target = prodNode.getIrreversibleBlockNum() + 5
    deadline = time.time() + 120
    while readManifest(store)["head"] < target and time.time() < deadline:
        time.sleep(0.5)
    watcher.stop.set()
    watcher.join()
    assert watcher.regressed is None, f"{point}: a reader saw the head move from {watcher.regressed[0]} to {watcher.regressed[1]}"

    after = committedView(store)
    assert after[0]["head"] >= target, f"{point}: writer reached {after[0]['head']}, expected {target}"
    assert after[0]["epoch"] == reference[0]["epoch"], f"{point}: epoch changed across the crash"
    checkContiguous(after[0], after[1], f"{point} after recovery")
    checkKept(killed, after, f"{point} after recovery, against the view the kill left")
    verifyStore(store, f"{point} after recovery", oracle, reference, after)


try:
    TestHelper.printSystemInfo("BEGIN")
    cluster.setWalletMgr(walletMgr)

    specificExtraNodeosArgs = {
        prodNodeId: "--plugin eosio::producer_api_plugin --production-pause-vote-timeout-ms 0",
        writerNodeId: "--plugin eosio::roborovski_writer_plugin --roborovski-writer-headroom-mb 256",
    }
    if cluster.launch(topo="mesh", pnodes=1, totalNodes=2, activateIF=True, biosFinalizer=False,
                      specificExtraNodeosArgs=specificExtraNodeosArgs) is False:
        Utils.cmdError("launcher")
        Utils.errorExit("Failed to stand up cluster.")
    cluster.waitOnClusterSync(blockAdvancing=5)
    cluster.biosNode.kill(signal.SIGTERM)

    prodNode = cluster.getNode(prodNodeId)
    writer = cluster.getNode(writerNodeId)
    store = os.path.join(Utils.getNodeDataDir(writerNodeId), "roborovski")

    deadline = time.time() + 60
    while not os.path.exists(os.path.join(store, "control", "manifest")) and time.time() < deadline:
        time.sleep(0.5)
    m, blocks, _, _ = committedView(store)
    checkContiguous(m, blocks, "first commit")

    oracle = IDOracle()
    for point in LIVE_POINTS:
        crashAndRecover(prodNode, writer, store, point, oracle)

    writer.kill(signal.SIGTERM)
    prodNode.kill(signal.SIGTERM)
    oracle.check(os.path.join(Utils.getNodeDataDir(prodNodeId), "blocks"))

    testSuccessful = True
finally:
    TestHelper.shutdown(cluster, walletMgr, testSuccessful=testSuccessful, dumpErrorDetails=args.dump_error_details)

exitCode = 0 if testSuccessful else 1
exit(exitCode)
