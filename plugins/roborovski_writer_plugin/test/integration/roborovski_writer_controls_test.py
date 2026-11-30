#!/usr/bin/env python3

import os
import shutil
import signal
import struct
import subprocess
import time
import zlib

from TestHarness import Cluster, TestHelper, Utils, WalletMgr
from roborovski_writer_store import (ABI_RECORD_HEADER, INDEX_ENTRY, IDOracle, checkContiguous, checkCoreverify,
                                     committedView, crc32c, markDead, readManifest, requireCoreverify, verifyStore)

# Damages copies of a verified store one way each; the gates' pass check must fail on every copy.

Print = Utils.Print

requireCoreverify()
args = TestHelper.parse_args({"--dump-error-details", "--keep-logs", "-v", "--leave-running", "--unshared"})
Utils.Debug = args.v
cluster = Cluster(unshared=args.unshared, keepRunning=args.leave_running, keepLogs=args.keep_logs)
walletMgr = WalletMgr(True, port=TestHelper.DEFAULT_WALLET_PORT)
testSuccessful = False

prodNodeId = 0
writerId = 1
ZSTD_MAGIC = b"\x28\xb5\x2f\xfd"


def gateCheck(reference, store, blocksDir, what):
    """The pass check every gate runs, with the block log consulted at once."""
    oracle = IDOracle()
    verifyStore(store, what, oracle, reference)
    oracle.check(blocksDir, what)


def mustFail(check, expect, what):
    try:
        check()
    except AssertionError as e:
        assert expect in str(e), f"{what}: the check failed for another reason: {e}"
        Print(f"{what}: failed as required: {e}")
        return
    raise AssertionError(f"{what}: the pass check accepted the damaged store")


def flipByte(path, at):
    with open(path, "r+b") as f:
        f.seek(at)
        b = f.read(1)[0]
        f.seek(at)
        f.write(bytes([b ^ 0xFF]))


def headSlice(store):
    m = readManifest(store)
    first = (m["head"] - 1) // 10000 * 10000 + 1
    return os.path.join(store, f"history_{first:010d}-{first + 9999:010d}"), m


def indexEntry(sliceDir, num):
    with open(os.path.join(sliceDir, "blocks.index"), "rb") as f:
        index = f.read()
    for i in range((len(index) - 4) // INDEX_ENTRY.size):
        entry = INDEX_ENTRY.unpack_from(index, 4 + i * INDEX_ENTRY.size)
        if entry[0] == num:
            return i, entry
    raise AssertionError(f"block {num} is not in {sliceDir}")


def rewriteBlockID(store, num):
    """Stores block num again with one byte of its ID changed, as a valid record the manifest commits."""
    sliceDir, m = headSlice(store)
    i, (_, offset, size, globMin, globMax) = indexEntry(sliceDir, num)
    dataPath = os.path.join(sliceDir, "data.log")
    with open(dataPath, "rb") as f:
        f.seek(offset + 4)
        frame = f.read(size)
    compressed = frame[:4] == ZSTD_MAGIC
    payload = subprocess.run(["zstd", "-dcq"], input=frame, capture_output=True, check=True).stdout if compressed else frame
    assert struct.unpack_from("<I", payload, 0)[0] == num, f"the record at block {num} names another block"
    forged = bytearray(payload)
    forged[8] ^= 0xFF
    frame = bytes(forged)
    if compressed:
        frame = subprocess.run(["zstd", "-cq"], input=frame, capture_output=True, check=True).stdout
    record = struct.pack("<I", len(frame)) + frame + struct.pack("<I", zlib.crc32(frame))
    with open(dataPath, "r+b") as f:
        f.truncate(m["sliceDataEnd"])
        f.seek(m["sliceDataEnd"])
        f.write(record)
    with open(os.path.join(sliceDir, "blocks.index"), "r+b") as f:
        f.seek(4 + i * INDEX_ENTRY.size)
        f.write(INDEX_ENTRY.pack(num, m["sliceDataEnd"], len(frame), globMin, globMax))
    for name in ("manifest", "published"):
        path = os.path.join(store, "control", name)
        with open(path, "rb") as f:
            raw = bytearray(f.read())
        struct.pack_into("<Q", raw, 96, m["sliceDataEnd"] + len(record))
        struct.pack_into("<I", raw, 124, crc32c(bytes(raw[:124])))
        with open(path, "wb") as f:
            f.write(raw)
    return bytes(forged[8:40]).hex()


try:
    TestHelper.printSystemInfo("BEGIN")
    cluster.setWalletMgr(walletMgr)
    specificExtraNodeosArgs = {
        prodNodeId: "--plugin eosio::producer_api_plugin --production-pause-vote-timeout-ms 0",
        writerId: "--plugin eosio::roborovski_writer_plugin --roborovski-writer-headroom-mb 256",
    }
    if cluster.launch(topo="mesh", pnodes=1, totalNodes=2, activateIF=True, biosFinalizer=False,
                      specificExtraNodeosArgs=specificExtraNodeosArgs) is False:
        Utils.cmdError("launcher")
        Utils.errorExit("Failed to stand up cluster.")
    cluster.waitOnClusterSync(blockAdvancing=5)
    cluster.biosNode.kill(signal.SIGTERM)

    prodNode = cluster.getNode(prodNodeId)
    writer = cluster.getNode(writerId)
    store = os.path.join(Utils.getNodeDataDir(writerId), "roborovski")
    blocksDir = os.path.join(Utils.getNodeDataDir(prodNodeId), "blocks")
    deadline = time.time() + 120
    while time.time() < deadline:
        try:
            if readManifest(store)["head"] >= 60:
                break
        except (OSError, AssertionError, struct.error):
            pass
        time.sleep(0.5)
    for node in (writer, prodNode):
        node.kill(signal.SIGTERM)
        markDead(node)

    reference = committedView(store)
    m, blocks, abiData, abiIndex = reference
    checkContiguous(m, blocks, "reference")
    assert abiData and abiIndex, "the reference holds no committed ABI content"
    gateCheck(reference, store, blocksDir, "undamaged store")

    work = os.path.join(Utils.TestLogRoot, f"roborovski_writer_controls{os.getpid()}")
    os.makedirs(work)

    what = "ABI content altered without its index"
    copy = os.path.join(work, "abi-content")
    shutil.copytree(store, copy)
    flipByte(os.path.join(copy, "abis", "abis.dat"), ABI_RECORD_HEADER.size + 4)
    assert committedView(copy)[3] == abiIndex, f"{what}: the ABI index changed"
    checkCoreverify(copy, f"{what}, coreverify alone")
    mustFail(lambda: gateCheck(reference, copy, blocksDir, what), "committed ABI content changed", what)

    what = "committed block content damaged"
    copy = os.path.join(work, "core-content")
    shutil.copytree(store, copy)
    num = m["head"] - 10
    sliceDir, _ = headSlice(copy)
    _, (_, offset, size, _, _) = indexEntry(sliceDir, num)
    flipByte(os.path.join(sliceDir, "data.log"), offset + 4 + size // 2)
    mustFail(lambda: gateCheck(reference, copy, blocksDir, what), f"committed block {num} changed", what)
    mustFail(lambda: checkCoreverify(copy, f"{what}, coreverify alone"), "coreverify failed", f"{what}, coreverify alone")

    what = "incorrect block ID at a stored height"
    copy = os.path.join(work, "block-id")
    shutil.copytree(store, copy)
    num = m["head"] - 10
    forged = rewriteBlockID(copy, num)
    checkCoreverify(copy, f"{what}, coreverify alone")
    ids = IDOracle()
    ids.record(copy, what)
    mustFail(lambda: ids.check(blocksDir, what), f"block {num} stored by {what} is {forged}", f"{what}, block log alone")
    mustFail(lambda: gateCheck(reference, copy, blocksDir, what), f"committed block {num} changed", what)

    shutil.rmtree(work)
    testSuccessful = True
finally:
    TestHelper.shutdown(cluster, walletMgr, testSuccessful=testSuccessful, dumpErrorDetails=args.dump_error_details)

exit(0 if testSuccessful else 1)
