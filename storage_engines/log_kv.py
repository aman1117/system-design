"""
The simplest databases that work: an append-only log, then the same log with an in-memory hash
index (Bitcask, the storage engine Basho shipped with Riak).

Key idea: appending is the fastest thing a disk can do, so every write (and every delete, as a
"tombstone") is appended to the active data file. Lookups:

    SimplestDB  scan the whole log, keep the last value seen       O(total bytes) per get
    LogKV       keydir: key -> (file, offset, size, seq) in RAM     exactly 1 disk read per get

The price of LogKV: every key must fit in RAM (the keydir), range scans are impossible (a hash
has no order), and overwritten values pile up as garbage until a *merge* (compaction) rewrites
the live records of the old, immutable files into new files plus small *hint* files that let
the next start-up rebuild the keydir without reading values. Each record carries a CRC and a
sequence number: the CRC detects a torn tail after a crash; the sequence number makes recovery
correct even if a merge was interrupted and old and merged copies of a record both exist.

Record format:   crc32 | seq (u64) | key len (u16) | value len (u32, 0xFFFFFFFF = tombstone) | key | value

Run:
    python storage_engines/log_kv.py
"""
from __future__ import annotations

import random
import struct
import zlib

from disk import SimDisk

_HEAD = struct.Struct("<IQHI")   # crc, seq, klen, vlen
_HINT = struct.Struct("<IQHQI")  # crc, seq, klen, value offset, vlen
TOMB_LEN = 0xFFFFFFFF


def encode(seq: int, key: bytes, value) -> bytes:
    vlen = TOMB_LEN if value is None else len(value)
    body = struct.pack("<QHI", seq, len(key), vlen) + key + (value or b"")
    return struct.pack("<I", zlib.crc32(body)) + body


def scan_records(data: bytes):
    """Yield (offset, seq, key, value_offset, value_or_None) until the first bad record."""
    pos = 0
    while pos + _HEAD.size <= len(data):
        crc, seq, klen, vlen = _HEAD.unpack_from(data, pos)
        n = klen + (0 if vlen == TOMB_LEN else vlen)
        end = pos + _HEAD.size + n
        if end > len(data) or zlib.crc32(data[pos + 4:end]) != crc:
            return
        key = data[pos + _HEAD.size:pos + _HEAD.size + klen]
        voff = pos + _HEAD.size + klen
        yield pos, seq, key, voff, (None if vlen == TOMB_LEN else data[voff:end])
        pos = end


class SimplestDB:
    """db_set appends; db_get scans everything. Correct, durable-ish, and O(n) per read."""

    def __init__(self, disk, name: str = "simple.log"):
        self.disk, self.name, self.seq = disk, name, 0
        if not disk.exists(name):
            disk.create(name)

    def put(self, key: str, value) -> None:
        self.seq += 1
        self.disk.append(self.name, encode(self.seq, key.encode(),
                                           None if value is None else value.encode()))

    def get(self, key: str):
        kb, found = key.encode(), None
        for _, _, k, _, v in scan_records(self.disk.read_all(self.name)):
            if k == kb:
                found = v
        return None if found is None else found.decode()


class LogKV:
    def __init__(self, disk, max_file_bytes: int = 64 * 1024, sync: bool = True,
                 merge_ratio: float = 0.0):
        self.disk, self.max_file_bytes, self.sync = disk, max_file_bytes, sync
        self.merge_ratio = merge_ratio  # auto-merge when dead/total exceeds this (0 = manual)
        self.keydir = {}                # key(bytes) -> (file, value offset, value len, seq)
        self.seq = 0
        self.next_id = 1
        self.active = None
        self.user_bytes = 0
        self.merges = 0
        self.merge_written = 0
        self._live = 0                  # bytes of live records, kept incrementally
        self._disk = 0                  # bytes in data files, kept incrementally
        self.recovery = {}
        self._recover()

    # ----------------------------------------------------------------- writes
    def put(self, key: str, value: str) -> None:
        self._append(key.encode(), value.encode())

    def delete(self, key: str) -> None:
        if key.encode() in self.keydir:
            self._append(key.encode(), None)

    def _append(self, key: bytes, value) -> None:
        self.seq += 1
        rec = encode(self.seq, key, value)
        off = self.disk.append(self.active, rec)
        if self.sync:
            self.disk.fsync(self.active)
        self.user_bytes += len(key) + (0 if value is None else len(value))
        self._disk += len(rec)
        old = self.keydir.pop(key, None)
        if old is not None:
            self._live -= _HEAD.size + len(key) + old[2]
        if value is not None:
            self.keydir[key] = (self.active, off + _HEAD.size + len(key), len(value), self.seq)
            self._live += len(rec)
        if self.disk.size(self.active) >= self.max_file_bytes:
            self._roll()
        if self.merge_ratio and self.dead_fraction() > self.merge_ratio:
            self.merge()

    def _roll(self) -> None:
        if self.active is not None:
            self.disk.fsync(self.active)
        self.active = "data-%06d.bitcask" % self.next_id
        self.next_id += 1
        self.disk.create(self.active)
        self.disk.sync_dir()

    # ------------------------------------------------------------------ reads
    def get(self, key: str):
        e = self.keydir.get(key.encode())
        if e is None:
            return None
        f, off, n, _ = e
        return self.disk.read(f, off, n).decode()  # exactly one I/O

    # ------------------------------------------------------------------ merge
    def data_files(self) -> list:
        return [n for n in self.disk.list() if n.endswith(".bitcask")]

    def disk_bytes(self) -> int:
        return sum(self.disk.size(n) for n in self.data_files())

    def live_bytes(self) -> int:
        return sum(len(k) + n + _HEAD.size for k, (_, _, n, _) in self.keydir.items())

    def dead_fraction(self) -> float:
        return 1 - self._live / self._disk if self._disk else 0.0

    def merge(self) -> None:
        """Rewrite the live records of every immutable file into fresh files + hint files.
        Order matters for crash safety: new files are fsynced and the directory synced
        BEFORE any old file is deleted; seq numbers resolve duplicates if we die in between."""
        self._roll()
        old = {n for n in self.data_files() if n != self.active}
        out, hint, written = None, None, 0
        moved = {}
        for key, (f, off, n, seq) in sorted(self.keydir.items(), key=lambda kv: kv[1][3]):
            if f not in old:
                continue
            if out is None or self.disk.size(out) >= self.max_file_bytes:
                if out is not None:
                    self.disk.fsync(out)
                    self.disk.fsync(hint)
                out = "data-%06d.bitcask" % self.next_id
                hint = "data-%06d.hint" % self.next_id
                self.next_id += 1
                self.disk.create(out)
                self.disk.create(hint)
            value = self.disk.read(f, off, n)
            rec = encode(seq, key, value)
            pos = self.disk.append(out, rec)
            body = _HINT.pack(0, seq, len(key), pos + _HEAD.size + len(key), n)[4:] + key
            self.disk.append(hint, struct.pack("<I", zlib.crc32(body)) + body)
            moved[key] = (out, pos + _HEAD.size + len(key), n, seq)
            written += len(rec)
        if out is not None:
            self.disk.fsync(out)
            self.disk.fsync(hint)
        self.disk.sync_dir()
        self.keydir.update(moved)
        for n in sorted(old):
            self._disk -= self.disk.size(n)
            self.disk.delete(n)
            self.disk.delete(n.replace(".bitcask", ".hint"))
        self.disk.sync_dir()
        self.merges += 1
        self.merge_written += written
        self._disk += written

    # --------------------------------------------------------------- recovery
    def _recover(self) -> None:
        best = {}  # key -> (seq, file, voff, vlen or None)
        torn = 0
        files = sorted(self.data_files())
        for f in files:
            fid = int(f[5:11])
            self.next_id = max(self.next_id, fid + 1)
            hint = f.replace(".bitcask", ".hint")
            if self.disk.exists(hint):
                h, pos = self.disk.read_all(hint), 0
                while pos + _HINT.size <= len(h):
                    crc, seq, klen, voff, vlen = _HINT.unpack_from(h, pos)
                    key = h[pos + _HINT.size:pos + _HINT.size + klen]
                    if len(key) < klen or zlib.crc32(h[pos + 4:pos + _HINT.size + klen]) != crc:
                        break
                    pos += _HINT.size + klen
                    if key not in best or best[key][0] < seq:
                        best[key] = (seq, f, voff, vlen)
                continue  # merged files contain no tombstones
            data = self.disk.read_all(f)
            end = 0
            for pos, seq, key, voff, value in scan_records(data):
                end = voff + (0 if value is None else len(value))
                if key not in best or best[key][0] < seq:
                    best[key] = (seq, f, voff, None if value is None else len(value))
            torn += len(data) - end
        for key, (seq, f, voff, vlen) in best.items():
            self.seq = max(self.seq, seq)
            if vlen is not None:
                self.keydir[key] = (f, voff, vlen, seq)
        self._live, self._disk = self.live_bytes(), self.disk_bytes()
        self.recovery = {"files": len(files), "keys": len(self.keydir), "torn_bytes": torn}
        self._roll()  # always start a fresh active file: never append after a torn tail


def main() -> None:
    rng = random.Random(0)
    disk = SimDisk()
    simple = SimplestDB(disk)
    for i in range(2000):
        simple.put("k%d" % rng.randrange(500), "v%d" % i)
    disk.c.bytes_read = 0
    simple.get("k7")
    print(f"SimplestDB: 2,000 writes, one get reads {disk.c.bytes_read:,} bytes (the whole log)")

    disk = SimDisk()
    db = LogKV(disk, max_file_bytes=16 * 1024)
    model = {}
    for i in range(20000):
        k = "user%05d" % rng.randrange(2000)
        if rng.random() < 0.05:
            db.delete(k)
            model.pop(k, None)
        else:
            v = "value-%d-" % i + "x" * 30
            db.put(k, v)
            model[k] = v
    disk.c.reads = disk.c.bytes_read = 0
    for k in list(model)[:100]:
        assert db.get(k) == model[k]
    print(f"LogKV: 20,000 writes over 2,000 keys -> {len(db.data_files())} files, "
          f"{db.disk_bytes():,} B on disk, {db.live_bytes():,} B live "
          f"(space amp {db.disk_bytes() / db.live_bytes():.1f}x); 100 gets = {disk.c.reads} reads")
    db.merge()
    print(f"after merge: {len(db.data_files())} files, {db.disk_bytes():,} B "
          f"(space amp {db.disk_bytes() / db.live_bytes():.2f}x)")
    db2 = LogKV(disk)
    ok = all(db2.get(k) == v for k, v in model.items()) and len(db2.keydir) == len(model)
    print(f"restart from hint files + log: {db2.recovery}, all {len(model)} keys correct: {ok}")


if __name__ == "__main__":
    main()
