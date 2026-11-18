"""
Two "disks" with the same tiny API: RealDisk (files in a folder, real fsync) and SimDisk (in
memory, with a faithful crash model). Every engine in this folder writes through this API, so
the same code can be benchmarked on real files and crash-tested thousands of times in memory.

Key idea: a write() that returned is NOT durable. It sits in the OS page cache until fsync();
a power cut drops everything not yet fsynced, and the last write in flight can be torn (only a
prefix reaches the platter/flash). The *directory* is a file too: a newly created or renamed
file can vanish after a crash unless the directory was fsynced. SimDisk models exactly that:

    per file  : durable bytes + pending (page-cache) bytes; fsync(file) moves pending -> durable
    namespace : live name->file map + durable name->file map; sync_dir() moves live -> durable
    crash()   : namespace := durable namespace; each file := durable + random prefix of pending
                (optionally with one garbage byte at the end, like a half-written sector)

SimDisk can also raise Crash at the N-th mutating operation, so a test can kill an engine in the
middle of a flush, a compaction or a manifest swap and check that recovery is correct.

Run:
    python storage_engines/disk.py
"""
from __future__ import annotations

import os
import random


class Crash(Exception):
    """Raised by SimDisk when the injected crash point is reached."""


class Counters:
    def __init__(self):
        self.bytes_written = 0
        self.bytes_read = 0
        self.reads = 0
        self.fsyncs = 0

    def snapshot(self) -> dict:
        return dict(self.__dict__)


class _File:
    __slots__ = ("durable", "pending")

    def __init__(self):
        self.durable = bytearray()
        self.pending = bytearray()

    def data(self) -> bytes:
        return bytes(self.durable + self.pending)


class SimDisk:
    def __init__(self):
        self.live = {}
        self.durable_ns = {}
        self.c = Counters()
        self.crash_countdown = -1  # <0: never crash
        self.rng = random.Random(0)

    def arm_crash(self, after_ops: int, rng: random.Random) -> None:
        self.crash_countdown = after_ops
        self.rng = rng

    def _tick(self) -> bool:
        """Count one mutating op; True if this op is where the power fails."""
        if self.crash_countdown < 0:
            return False
        if self.crash_countdown == 0:
            self.crash_countdown = -1
            return True
        self.crash_countdown -= 1
        return False

    def create(self, name: str) -> None:
        if self._tick():
            raise Crash(f"create {name}")
        self.live[name] = _File()

    def append(self, name: str, data: bytes) -> int:
        f = self.live[name]
        off = len(f.durable) + len(f.pending)
        if self._tick():
            f.pending += data[:self.rng.randrange(len(data) + 1)]  # torn write
            raise Crash(f"append {name}")
        f.pending += data
        self.c.bytes_written += len(data)
        return off

    def fsync(self, name: str) -> None:
        if self._tick():
            raise Crash(f"fsync {name}")
        f = self.live[name]
        f.durable += f.pending
        f.pending = bytearray()
        self.c.fsyncs += 1

    def sync_dir(self) -> None:
        if self._tick():
            raise Crash("sync_dir")
        self.durable_ns = dict(self.live)
        self.c.fsyncs += 1

    def rename(self, src: str, dst: str) -> None:
        if self._tick():
            raise Crash(f"rename {src}")
        self.live[dst] = self.live.pop(src)

    def delete(self, name: str) -> None:
        if self._tick():
            raise Crash(f"delete {name}")
        self.live.pop(name, None)

    def read(self, name: str, offset: int, length: int) -> bytes:
        f = self.live[name]
        data = bytes(f.durable[offset:offset + length])
        if len(data) < length:  # the rest lives in the page cache (not yet fsynced)
            start = max(0, offset - len(f.durable))
            data += bytes(f.pending[start:start + length - len(data)])
        self.c.reads += 1
        self.c.bytes_read += len(data)
        return data

    def read_all(self, name: str) -> bytes:
        return self.read(name, 0, self.size(name))

    def size(self, name: str) -> int:
        f = self.live[name]
        return len(f.durable) + len(f.pending)

    def exists(self, name: str) -> bool:
        return name in self.live

    def list(self) -> list:
        return sorted(self.live)

    def total_bytes(self) -> int:
        return sum(self.size(n) for n in self.live)

    def crash(self, rng: random.Random, torn: bool = True, garbage: bool = True) -> dict:
        """Power failure: lose unsynced bytes and unsynced directory entries."""
        lost = 0
        self.live = dict(self.durable_ns)
        seen = set()
        for name in sorted(self.live):  # sorted, not set order: crashes must be reproducible
            f = self.live[name]
            if id(f) in seen:
                continue
            seen.add(id(f))
            keep = rng.randrange(len(f.pending) + 1) if torn and f.pending else 0
            lost += len(f.pending) - keep
            tail = bytearray(f.pending[:keep])
            if garbage and tail and rng.random() < 0.5:
                tail[-1] ^= 0xFF
            f.durable += tail
            f.pending = bytearray()
        self.durable_ns = dict(self.live)
        self.crash_countdown = -1
        return {"lost_bytes": lost}


class RealDisk:
    """The same API over a real directory. fsync is real; sync_dir is a no-op on Windows,
    where a directory cannot be opened for fsync (NTFS journals metadata itself).
    One cached handle per file (opening a file costs far more than writing 50 bytes)."""

    def __init__(self, root: str):
        self.root = root
        os.makedirs(root, exist_ok=True)
        self.c = Counters()
        self.handles = {}

    def _p(self, name: str) -> str:
        return os.path.join(self.root, name)

    def _h(self, name: str):
        if name not in self.handles:
            self.handles[name] = open(self._p(name), "a+b")
        return self.handles[name]

    def _close(self, name: str) -> None:
        h = self.handles.pop(name, None)
        if h is not None:
            h.close()

    def close(self) -> None:
        for name in list(self.handles):
            self._close(name)

    def create(self, name: str) -> None:
        self._close(name)
        open(self._p(name), "wb").close()

    def append(self, name: str, data: bytes) -> int:
        f = self._h(name)
        f.seek(0, os.SEEK_END)
        off = f.tell()
        f.write(data)
        self.c.bytes_written += len(data)
        return off

    def fsync(self, name: str) -> None:
        f = self._h(name)
        f.flush()
        os.fsync(f.fileno())
        self.c.fsyncs += 1

    def sync_dir(self) -> None:
        if os.name != "nt":
            fd = os.open(self.root, os.O_RDONLY)
            try:
                os.fsync(fd)
            finally:
                os.close(fd)
        self.c.fsyncs += 1

    def rename(self, src: str, dst: str) -> None:
        self._close(src)
        self._close(dst)
        os.replace(self._p(src), self._p(dst))

    def delete(self, name: str) -> None:
        self._close(name)
        if os.path.exists(self._p(name)):
            os.remove(self._p(name))

    def read(self, name: str, offset: int, length: int) -> bytes:
        f = self._h(name)
        f.flush()
        f.seek(offset)
        data = f.read(length)
        self.c.reads += 1
        self.c.bytes_read += len(data)
        return data

    def read_all(self, name: str) -> bytes:
        return self.read(name, 0, self.size(name))

    def size(self, name: str) -> int:
        if name in self.handles:
            self.handles[name].flush()
        return os.path.getsize(self._p(name))

    def exists(self, name: str) -> bool:
        return os.path.exists(self._p(name))

    def list(self) -> list:
        return sorted(os.listdir(self.root))

    def total_bytes(self) -> int:
        return sum(self.size(n) for n in self.list())


def main() -> None:
    rng = random.Random(1)
    d = SimDisk()
    d.create("a.log")
    d.sync_dir()
    d.append("a.log", b"hello ")
    d.fsync("a.log")
    d.append("a.log", b"world, not yet fsynced")
    d.create("b.log")
    d.append("b.log", b"file whose directory entry was never synced")
    d.fsync("b.log")
    print("before crash:", {n: d.read_all(n) for n in d.list()})
    info = d.crash(rng)
    print("after crash: ", {n: d.read_all(n) for n in d.list()}, info)
    print("\nb.log was fsynced but vanished: its directory entry was never made durable.")


if __name__ == "__main__":
    main()
