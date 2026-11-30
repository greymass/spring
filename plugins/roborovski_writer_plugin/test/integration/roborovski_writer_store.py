import glob
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from datetime import datetime

from TestHarness import Utils

Print = Utils.Print

# Reads a Roborovski store's committed view the way a reader would, for the writer gate tests.

MANIFEST = struct.Struct("<8sII16s16sQII32sQIIQII")
INDEX_ENTRY = struct.Struct("<IQIQQ")
ABI_ENTRY = struct.Struct("<IQQ")
ABI_RECORD_HEADER = struct.Struct("<IQI")
RECORD_OVERHEAD = 8


def readManifest(store, name="manifest"):
    with open(os.path.join(store, "control", name), "rb") as f:
        raw = f.read()
    (magic, _, _, coreUUID, abiUUID, epoch, head, abiIndexLen, headID,
     sliceDataEnd, sliceIndexLen, abiFloor, abiDataEnd, _, _) = MANIFEST.unpack(raw)
    assert magic == b"RBMANIF\0", f"bad manifest magic {magic}"
    return {"epoch": epoch, "head": head, "abiIndexLen": abiIndexLen, "headID": headID.hex(), "abiFloor": abiFloor,
            "sliceDataEnd": sliceDataEnd, "sliceIndexLen": sliceIndexLen, "abiDataEnd": abiDataEnd}


def readPublished(store):
    return readManifest(store, "published")


def servedHead(store):
    """(epoch, head) a reader sees through control/published, or (0, 0) before the first publish."""
    try:
        p = readPublished(store)
    except FileNotFoundError:
        return (0, 0)
    return (p["epoch"], p["head"])


def committedView(store, abiRoot=None):
    """Digest of every committed record, plus the committed ABI data and index bytes."""
    m = readManifest(store)
    blocks = {}
    for sliceDir in sorted(glob.glob(os.path.join(store, "history_*-*"))):
        first, last = (int(x) for x in os.path.basename(sliceDir)[len("history_"):].split("-"))
        if first > m["head"]:
            continue
        headSlice = first <= m["head"] <= last
        with open(os.path.join(sliceDir, "blocks.index"), "rb") as f:
            index = f.read()
        count = m["sliceIndexLen"] if headSlice else struct.unpack_from("<I", index, 0)[0]
        with open(os.path.join(sliceDir, "data.log"), "rb") as f:
            data = f.read()
        if headSlice:
            data = data[:m["sliceDataEnd"]]
        for i in range(count):
            num, offset, size, _, _ = INDEX_ENTRY.unpack_from(index, 4 + i * INDEX_ENTRY.size)
            end = offset + RECORD_OVERHEAD + size
            assert end <= len(data), f"block {num} lies past committed data in {sliceDir}"
            assert num not in blocks, f"block {num} stored twice"
            blocks[num] = hashlib.sha256(data[offset:end]).hexdigest()
    abiRoot = abiRoot or os.path.join(store, "abis")
    abiData = readCommittedPrefix(os.path.join(abiRoot, "abis.dat"), m["abiDataEnd"])
    abiIndex = readCommittedPrefix(os.path.join(abiRoot, "abis.index"), m["abiIndexLen"] * ABI_ENTRY.size)
    return m, blocks, abiData, abiIndex


def readCommittedPrefix(path, size):
    try:
        with open(path, "rb") as f:
            data = f.read()
    except FileNotFoundError:
        data = b""
    assert len(data) >= size, f"{path} holds {len(data)} bytes, but the manifest commits {size}"
    return data[:size]


def checkContiguous(m, blocks, stage):
    nums = sorted(blocks)
    assert nums, f"{stage}: no committed blocks"
    assert nums[-1] == m["head"], f"{stage}: last stored block {nums[-1]}, manifest head {m['head']}"
    assert nums == list(range(nums[0], nums[-1] + 1)), f"{stage}: committed blocks have a gap"


def latestStderr(node):
    files = sorted(glob.glob(os.path.join(Utils.getNodeDataDir(node.nodeId), "stderr.*.txt")), key=os.path.getmtime)
    with open(files[-1]) as f:
        return f.read()


def markDead(node):
    node.pid = None
    node.killed = True


def waitForExit(node, timeout):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if node.popenProc.poll() is not None:
            return node.popenProc.returncode
        time.sleep(0.2)
    return None


class HeadWatcher(threading.Thread):
    """Polls control/published as a reader would and records any move backwards."""

    def __init__(self, store, start):
        super().__init__(daemon=True)
        self.store, self.last, self.stop, self.regressed = store, start, threading.Event(), None

    def run(self):
        while not self.stop.is_set():
            try:
                m = readPublished(self.store)
            except (OSError, AssertionError, struct.error):
                time.sleep(0.01)
                continue
            if (m["epoch"], m["head"]) < self.last:
                self.regressed = (self.last, (m["epoch"], m["head"]))
                return
            self.last = (m["epoch"], m["head"])
            time.sleep(0.02)


def launchExpectingExit(node, swapFlags, timeout):
    """Starts a stopped node with swapped flags and returns its exit code, or None if it is still running."""
    cmd = node.cmd[:]
    for flag in ("--genesis-json", "--genesis-timestamp"):
        if flag in cmd:
            i = cmd.index(flag)
            del cmd[i:i + 2]
    for k, v in swapFlags.items():
        if k in cmd:
            cmd[cmd.index(k) + 1] = v
        else:
            cmd.extend([k] if v is None else [k, v])
    node.popenProc = node.launchCmd(cmd, node.data_dir, launch_time=datetime.now().strftime("%Y_%m_%d_%H_%M_%S"))
    node.pid = node.popenProc.pid
    node.cmd = cmd
    code = waitForExit(node, timeout)
    if code is None:
        node.popenProc.kill()
        node.popenProc.wait()
    markDead(node)
    return code


def committedBlockIDs(store, nums):
    """Block IDs stored in the committed records of the given blocks, read with the zstd command."""
    m = readManifest(store)
    ids = {}
    for sliceDir in sorted(glob.glob(os.path.join(store, "history_*-*"))):
        first, last = (int(x) for x in os.path.basename(sliceDir)[len("history_"):].split("-"))
        wanted = [n for n in nums if first <= n <= min(last, m["head"])]
        if not wanted:
            continue
        with open(os.path.join(sliceDir, "blocks.index"), "rb") as f:
            index = f.read()
        with open(os.path.join(sliceDir, "data.log"), "rb") as f:
            data = f.read()
        entries = {}
        for i in range((len(index) - 4) // INDEX_ENTRY.size):
            num, offset, size, _, _ = INDEX_ENTRY.unpack_from(index, 4 + i * INDEX_ENTRY.size)
            entries[num] = (offset, size)
        for n in wanted:
            offset, size = entries[n]
            payload = data[offset + 4:offset + 4 + size]
            if payload[:4] == b"\x28\xb5\x2f\xfd":
                payload = subprocess.run(["zstd", "-dcq"], input=payload, capture_output=True, check=True).stdout
            ids[n] = payload[8:40].hex()
    return ids


def crc32c(data):
    crc = 0xFFFFFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 if crc & 1 else 0)
    return crc ^ 0xFFFFFFFF


def viewThrough(view, upTo):
    """The part of a committed view at or below block upTo: what a reset to upTo must retain."""
    m, blocks, abiData, abiIndex = view
    keep = 0
    while keep * ABI_ENTRY.size < len(abiIndex) and ABI_ENTRY.unpack_from(abiIndex, keep * ABI_ENTRY.size)[0] <= upTo:
        keep += 1
    dataEnd = 0
    if keep:
        offset = ABI_ENTRY.unpack_from(abiIndex, (keep - 1) * ABI_ENTRY.size)[2]
        dataEnd = offset + ABI_RECORD_HEADER.size + ABI_RECORD_HEADER.unpack_from(abiData, offset)[2]
    return m, {n: d for n, d in blocks.items() if n <= upTo}, abiData[:dataEnd], abiIndex[:keep * ABI_ENTRY.size]


def checkKept(reference, now, what):
    """Every committed record, ABI index entry and ABI content byte of the reference is unchanged in now."""
    _, refBlocks, refABI, refIndex = reference
    _, blocks, abiData, abiIndex = now
    assert refBlocks, f"{what}: the reference holds no committed blocks"
    for num, digest in refBlocks.items():
        assert blocks.get(num) == digest, f"{what}: committed block {num} changed"
    assert abiIndex[:len(refIndex)] == refIndex, f"{what}: committed ABI index entries changed"
    assert abiData[:len(refABI)] == refABI, f"{what}: committed ABI content changed"
    return f"{len(refBlocks)} blocks {min(refBlocks)}-{max(refBlocks)}, {len(refIndex) // ABI_ENTRY.size} ABI entries, {len(refABI)} ABI bytes"


COREVERIFY_ENV = "ROBOROVSKI_COREVERIFY"


def requireCoreverify():
    """The gates' pass check needs coreverify; without it a gate reports itself skipped, never passed."""
    if not os.environ.get(COREVERIFY_ENV):
        Print(f"SKIPPED: set {COREVERIFY_ENV} to a coreverify binary")
        sys.exit(77)


def coreverify(store):
    """Runs the full validator over the committed view and returns its JSON report."""
    out = subprocess.run([os.environ[COREVERIFY_ENV], "--data-path", store, "--full", "--output-json"],
                         capture_output=True, text=True)
    try:
        return json.loads(out.stdout)
    except json.JSONDecodeError:
        raise AssertionError(f"coreverify exit {out.returncode} without a report: {out.stderr.strip()}")


def checkCoreverify(store, what):
    m = readManifest(store)
    report = coreverify(store)
    errors = [i for i in report.get("issues") or [] if i["severity"] == "ERROR"]
    assert report["status"] == "passed", f"{what}: coreverify failed: {errors[:5]}"
    summary = report["summary"]
    assert summary["committed_head"] >= m["head"], \
        f"{what}: coreverify validated through {summary['committed_head']}, manifest head {m['head']}"
    return summary


class IDOracle:
    """Collects the block IDs stores commit and checks them against an independent block log with spring-util."""

    def __init__(self):
        self.claims = {}
        self.checks = 0

    def record(self, store, what, nums=None):
        if nums is None:
            nums = sorted(committedView(store)[1])
        for num, bid in committedBlockIDs(store, nums).items():
            prev = self.claims.setdefault(num, (bid, what))
            assert prev[0] == bid, f"{what}: block {num} is {bid}, but {prev[1]} stored {prev[0]}"
        self.checks += 1
        return len(nums)

    def check(self, blocksDir, what="block IDs"):
        assert self.claims, f"{what}: no block IDs were recorded"
        nums = sorted(self.claims)
        chain = blockLogIDs(blocksDir, nums[0], nums[-1])
        for num in nums:
            bid, by = self.claims[num]
            assert num in chain, f"{what}: block {num} ({by}) is not in the block log"
            assert chain[num] == bid, f"{what}: block {num} stored by {by} is {bid}, the block log has {chain[num]}"
        Print(f"{what}: {len(nums)} stored block IDs {nums[0]}-{nums[-1]} from {self.checks} checks match the block log")


def blockLogIDs(blocksDir, first, last):
    """Block IDs in a stopped node's block log, read by spring-util from a copy so the original is untouched."""
    springUtil = os.environ.get("ROBOROVSKI_SPRING_UTIL", os.path.join(os.getcwd(), "bin", "spring-util"))
    with tempfile.TemporaryDirectory() as tmp:
        for name in ("blocks.log", "blocks.index"):
            shutil.copy(os.path.join(blocksDir, name), tmp)
        out = subprocess.run([springUtil, "block-log", "print-log", "--blocks-dir", tmp, "--first", str(first),
                              "--last", str(last), "--as-json-array", "--no-pretty-print"],
                             capture_output=True, text=True)
    assert out.returncode == 0, f"spring-util print-log exit {out.returncode}: {out.stderr.strip()[-500:]}"
    return {b["block_num"]: b["id"] for b in json.loads(out.stdout)}


def verifyStore(store, what, oracle, reference=None, now=None, abiRoot=None):
    """The gates' pass check: committed bytes kept, the full validator passes, and stored IDs go to the oracle."""
    now = now or committedView(store, abiRoot)
    parts = []
    if reference is not None:
        parts.append("kept " + checkKept(reference, now, what))
    summary = checkCoreverify(store, what)
    parts.append(f"coreverify passed through block {summary['committed_head']} ({summary['total_blocks']} blocks)")
    parts.append(f"{oracle.record(store, what, sorted(now[1]))} IDs recorded")
    Print(f"{what}: " + "; ".join(parts))


ZSTD_MAGIC = b"\x28\xb5\x2f\xfd"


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


def rewriteHeadID(store):
    """Rewrites the committed head block in place with one byte of its ID changed, and commits that ID in the manifest."""
    sliceDir, m = headSlice(store)
    num = m["head"]
    i, (_, offset, size, globMin, globMax) = indexEntry(sliceDir, num)
    assert offset + RECORD_OVERHEAD + size == m["sliceDataEnd"], f"block {num} is not the last committed record"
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
        f.truncate(offset)
        f.seek(offset)
        f.write(record)
    with open(os.path.join(sliceDir, "blocks.index"), "r+b") as f:
        f.seek(4 + i * INDEX_ENTRY.size)
        f.write(INDEX_ENTRY.pack(num, offset, len(frame), globMin, globMax))
    for name in ("manifest", "published"):
        path = os.path.join(store, "control", name)
        with open(path, "rb") as f:
            raw = bytearray(f.read())
        raw[64:96] = forged[8:40]
        struct.pack_into("<Q", raw, 96, offset + len(record))
        struct.pack_into("<I", raw, 124, crc32c(bytes(raw[:124])))
        with open(path, "wb") as f:
            f.write(raw)
    return num, bytes(forged[8:40]).hex()
