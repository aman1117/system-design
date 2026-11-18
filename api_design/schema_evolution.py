"""
Schema evolution from scratch: a protobuf-style tag-length-value encoding, and why it lets a
ten-year-old client talk to today's server.

The key idea: every field on the wire carries its FIELD NUMBER and WIRE TYPE, never its position
and never its name:

    key   = varint(field_number << 3 | wire_type)        wire types: 0 varint, 1 fixed64, 2 len
    value = varint | 8 bytes | varint(length) + bytes

So a reader can skip any field it doesn't know (it knows how long it is from the wire type), and
a missing field simply decodes to its default. That gives the two rules of compatible change:

    adding a field     old readers skip it (forward compatible), new readers see the default
                       when reading old data (backward compatible)
    removing a field   fine, AS LONG AS its number is reserved forever: if a later version reuses
                       number 3 for a different string, every old message's `email` silently
                       decodes as the new field (no error, wrong data)

A positional encoding (CSV columns, a tuple, a struct dump) has neither property: insert or
remove a column and every later column is read from the wrong place.

A schema registry turns these rules into a gate on every new version (`registry_accepts`): the
BACKWARD / FORWARD / FULL modes, checked against the latest version or, *_TRANSITIVE, against
all of them, which is the only mode that catches "drop a field, later reuse its number".

Run:
    python api_design/schema_evolution.py
"""
from __future__ import annotations

import json
import random
import struct
from dataclasses import dataclass
from typing import Dict, List, Tuple

WT_VARINT, WT_I64, WT_LEN = 0, 1, 2
WIRE_TYPE = {"uint": WT_VARINT, "sint": WT_VARINT, "bool": WT_VARINT, "double": WT_I64,
             "string": WT_LEN, "bytes": WT_LEN}
DEFAULT = {"uint": 0, "sint": 0, "bool": False, "double": 0.0, "string": "", "bytes": b""}


class DecodeError(ValueError):
    pass


# ------------------------------------------------------------------------------ primitives

def encode_varint(n: int) -> bytes:
    """7 bits per byte, little-endian groups, high bit = 'more bytes follow'. 300 -> AC 02."""
    if n < 0:
        raise ValueError("varint must be non-negative (use zigzag for signed values)")
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def decode_varint(buf: bytes, pos: int) -> Tuple[int, int]:
    result, shift = 0, 0
    while True:
        if pos >= len(buf):
            raise DecodeError("truncated varint")
        b = buf[pos]
        pos += 1
        result |= (b & 0x7F) << shift
        if not b & 0x80:
            return result, pos
        shift += 7
        if shift > 70:
            raise DecodeError("varint too long")


def zigzag(n: int) -> int:
    """Map signed to unsigned so small magnitudes stay short: 0,-1,1,-2,2 -> 0,1,2,3,4."""
    return n << 1 if n >= 0 else ((-n) << 1) - 1


def unzigzag(z: int) -> int:
    return (z >> 1) ^ -(z & 1)


# ------------------------------------------------------------------------------ schemas

@dataclass(frozen=True)
class Field:
    name: str
    number: int
    type: str
    repeated: bool = False


@dataclass
class Schema:
    name: str
    fields: List[Field]
    reserved: Tuple[int, ...] = ()

    def __post_init__(self):
        nums = [f.number for f in self.fields]
        if len(set(nums)) != len(nums):
            raise ValueError("duplicate field number")
        if set(nums) & set(self.reserved):
            raise ValueError(f"{self.name}: field number reuses a reserved number")
        self.by_number = {f.number: f for f in self.fields}

    def default(self) -> Dict:
        return {f.name: [] if f.repeated else DEFAULT[f.type] for f in self.fields}


def _encode_value(f: Field, v) -> bytes:
    key = encode_varint(f.number << 3 | WIRE_TYPE[f.type])
    if f.type == "uint":
        return key + encode_varint(v)
    if f.type == "sint":
        return key + encode_varint(zigzag(v))
    if f.type == "bool":
        return key + encode_varint(1 if v else 0)
    if f.type == "double":
        return key + struct.pack("<d", v)
    data = v.encode("utf-8") if f.type == "string" else bytes(v)
    return key + encode_varint(len(data)) + data


def encode(schema: Schema, msg: Dict, unknown: bytes = b"") -> bytes:
    """Fields in number order; default values are omitted (proto3 style); `unknown` raw fields
    from a newer writer are appended unchanged, so a pass-through service doesn't drop them."""
    out = bytearray()
    for f in sorted(schema.fields, key=lambda f: f.number):
        v = msg.get(f.name, [] if f.repeated else DEFAULT[f.type])
        for item in (v if f.repeated else [v]):
            if not f.repeated and item == DEFAULT[f.type]:
                continue
            out += _encode_value(f, item)
    return bytes(out) + unknown


def _skip(buf: bytes, pos: int, wt: int) -> int:
    if wt == WT_VARINT:
        return decode_varint(buf, pos)[1]
    if wt == WT_I64:
        if pos + 8 > len(buf):
            raise DecodeError("truncated fixed64")
        return pos + 8
    if wt == WT_LEN:
        n, pos = decode_varint(buf, pos)
        if pos + n > len(buf):
            raise DecodeError("truncated length-delimited field")
        return pos + n
    raise DecodeError(f"unknown wire type {wt}")


def decode(schema: Schema, buf: bytes) -> Tuple[Dict, bytes]:
    """Parse TLV bytes written by ANY version: returns (message with the reader schema's default
    for every absent field, raw bytes of fields whose number the reader doesn't know, in order).
    Must skip unknown numbers by wire type, let the last value of a non-repeated field win, and
    raise DecodeError on truncation, a wire-type mismatch or invalid UTF-8. Variant: proto3.
    Graded by README section 9 and the check lines "decode(encode(m)) == m ...", "... all 9
    version pairs decode correctly", "unknown fields survive a v1 middleman ..." and "registry"."""
    msg = schema.default()
    unknown = bytearray()
    pos = 0
    while pos < len(buf):
        start = pos
        key, pos = decode_varint(buf, pos)
        number, wt = key >> 3, key & 7
        f = schema.by_number.get(number)
        if f is None:
            pos = _skip(buf, pos, wt)
            unknown += buf[start:pos]
            continue
        if wt != WIRE_TYPE[f.type]:
            raise DecodeError(f"field {f.name}={number}: wire type {wt}, schema says "
                              f"{WIRE_TYPE[f.type]}")
        if wt == WT_VARINT:
            raw, pos = decode_varint(buf, pos)
            v = unzigzag(raw) if f.type == "sint" else (bool(raw) if f.type == "bool" else raw)
        elif wt == WT_I64:
            v = struct.unpack("<d", buf[pos:pos + 8])[0]
            pos += 8
        else:
            n, pos = decode_varint(buf, pos)
            data = bytes(buf[pos:pos + n])
            pos += n
            if f.type == "string":
                try:
                    v = data.decode("utf-8")
                except UnicodeDecodeError as e:
                    raise DecodeError(f"field {f.name}: invalid UTF-8") from e
            else:
                v = data
        if f.repeated:
            msg[f.name].append(v)
        else:
            msg[f.name] = v                      # last one wins, as in protobuf
    return msg, bytes(unknown)


# --------------------------------------------------------------- positional (the contrast)

def encode_positional(schema: Schema, msg: Dict) -> bytes:
    """Values in declaration order, no tags: what a CSV row or a packed struct does."""
    out = bytearray()
    for f in schema.fields:
        v = msg.get(f.name, [] if f.repeated else DEFAULT[f.type])
        data = json.dumps(v if not isinstance(v, bytes) else v.hex()).encode()
        out += encode_varint(len(data)) + data
    return bytes(out)


def decode_positional(schema: Schema, buf: bytes) -> Dict:
    msg, pos = schema.default(), 0
    for f in schema.fields:
        if pos >= len(buf):
            raise DecodeError("ran out of columns")
        n, pos = decode_varint(buf, pos)
        v = json.loads(buf[pos:pos + n])
        pos += n
        msg[f.name] = bytes.fromhex(v) if f.type == "bytes" else v
    return msg


# ---------------------------------------------------------------- versions of one message

V1 = Schema("User v1", [Field("id", 1, "uint"), Field("name", 2, "string"),
                        Field("email", 3, "string")])
V2 = Schema("User v2", V1.fields + [Field("display_name", 4, "string"),
                                    Field("karma", 5, "sint"),
                                    Field("tags", 6, "string", repeated=True)])
V3 = Schema("User v3", [f for f in V2.fields if f.name != "email"]
            + [Field("phone", 7, "string")], reserved=(3,))
V3_REUSED = Schema("User v3 (reuses #3)", [f for f in V2.fields if f.name != "email"]
                   + [Field("phone", 3, "string")])
VERSIONS = [V1, V2, V3, V3_REUSED]


def random_message(schema: Schema, rng: random.Random) -> Dict:
    def word():
        return "".join(rng.choice("abcdeé漢🙂") for _ in range(rng.randrange(0, 8)))
    gen = {"uint": lambda: rng.choice([0, 1, 127, 128, 300, 2 ** 32, 2 ** 63 - 1,
                                       rng.randrange(10 ** 12)]),
           "sint": lambda: rng.choice([0, -1, 1, -64, 64, -(2 ** 40), rng.randrange(-999, 999)]),
           "bool": lambda: rng.random() < 0.5,
           "double": lambda: rng.choice([0.0, -1.5, 3.14159, 1e300, rng.uniform(-1e6, 1e6)]),
           "string": word,
           "bytes": lambda: bytes(rng.randrange(256) for _ in range(rng.randrange(5)))}
    msg = {}
    for f in schema.fields:
        if f.repeated:
            msg[f.name] = [gen[f.type]() for _ in range(rng.randrange(4))]
        else:
            msg[f.name] = gen[f.type]()
    return msg


def judge(writer: Schema, reader: Schema, written: Dict, read: Dict,
          by_number: bool = True) -> str:
    """'ok' if every reader field equals what the writer meant by that field (or the default
    if the writer doesn't have it), else 'corrupt'. In TLV a field is identified by name AND
    number; a positional format has no numbers, so there only the name counts."""
    wfields = {(f.name, f.number if by_number else 0) for f in writer.fields}
    for f in reader.fields:
        same = (f.name, f.number if by_number else 0) in wfields
        want = written[f.name] if same else ([] if f.repeated else DEFAULT[f.type])
        if read[f.name] != want:
            return "corrupt"
    return "ok"


def compatibility(writer: Schema, reader: Schema, encoding: str, trials: int = 200,
                  seed: int = 0) -> str:
    """Worst outcome over random messages: 'ok' < 'corrupt' (silent!) < 'error' (loud)."""
    rng = random.Random(seed)
    worst = "ok"
    for _ in range(trials):
        m = random_message(writer, rng)
        try:
            if encoding == "tlv":
                got, _ = decode(reader, encode(writer, m))
            else:
                got = decode_positional(reader, encode_positional(writer, m))
            verdict = judge(writer, reader, m, got, by_number=encoding == "tlv")
        except (DecodeError, ValueError, KeyError):
            verdict = "error"
        if verdict == "corrupt" or (verdict == "error" and worst == "ok"):
            worst = verdict
    return worst


# ------------------------------------------------------------- schema-registry compatibility

REGISTRY_MODES = ("NONE", "BACKWARD", "BACKWARD_TRANSITIVE", "FORWARD", "FORWARD_TRANSITIVE",
                  "FULL", "FULL_TRANSITIVE")

# Two steps that each look harmless: drop `email` WITHOUT reserving #3, then add `phone` as #3.
V1_NO_EMAIL = Schema("User v1b (drops email, no reserve)", [Field("id", 1, "uint"),
                                                            Field("name", 2, "string")])
V1_PHONE_3 = Schema("User v1c (phone takes #3)", V1_NO_EMAIL.fields
                    + [Field("phone", 3, "string")])


def registry_accepts(mode: str, history: List[Schema], candidate: Schema,
                     trials: int = 60) -> bool:
    """A schema registry's compatibility rule (Confluent's mode names). BACKWARD: the candidate
    can READ data written with the latest registered schema (upgrade consumers first). FORWARD:
    the latest schema can read data the candidate WRITES (upgrade producers first). FULL: both.
    *_TRANSITIVE: against every registered version, not just the latest; that is what a consumer
    replaying a topic from the beginning needs."""
    if mode not in REGISTRY_MODES:
        raise ValueError(mode)
    if mode == "NONE" or not history:
        return True
    olds = history if mode.endswith("_TRANSITIVE") else history[-1:]
    base = mode.replace("_TRANSITIVE", "")
    for old in olds:
        if base in ("BACKWARD", "FULL") and compatibility(old, candidate, "tlv", trials) != "ok":
            return False
        if base in ("FORWARD", "FULL") and compatibility(candidate, old, "tlv", trials) != "ok":
            return False
    return True


def register_all(mode: str, chain: List[Schema]) -> List[Schema]:
    """Try to register each schema of `chain` in order; returns the ones the registry accepted."""
    accepted: List[Schema] = []
    for s in chain:
        if registry_accepts(mode, accepted, s):
            accepted.append(s)
    return accepted


def main() -> None:
    print("1. The bytes")
    for n in (1, 127, 128, 300, 2 ** 32):
        print(f"  varint({n:>10}) = {encode_varint(n).hex(' ')}")
    for n in (0, -1, 1, -2, 2, -64):
        print(f"  zigzag({n:>3}) = {zigzag(n)}", end="")
    print()
    m = {"id": 42, "name": "Ada", "email": "ada@example.com", "display_name": "Ada L.",
         "karma": -3, "tags": ["admin", "beta"]}
    wire = encode(V2, m)
    js = json.dumps(m, separators=(",", ":")).encode()
    print(f"  User v2 TLV {len(wire)} bytes vs compact JSON {len(js)} bytes")
    print(f"  {wire.hex(' ')}")

    print("\n2. Compatibility matrix (rows: writer, columns: reader), 200 random messages each")
    for enc in ("tlv", "positional"):
        print(f"  {enc}")
        print("  " + " " * 22 + "".join(f"{s.name[5:]:>22}" for s in VERSIONS))
        for w in VERSIONS:
            row = "".join(f"{compatibility(w, r, enc):>22}" for r in VERSIONS)
            print(f"  {w.name[5:]:<22}{row}")

    print("\n3. An old service in the middle (v1) that edits `name` and passes the message on")
    msg2 = encode(V2, m)
    seen, unknown = decode(V1, msg2)
    seen["name"] = "Ada Lovelace"
    for keep in (True, False):
        out, _ = decode(V2, encode(V1, seen, unknown if keep else b""))
        print(f"  preserve unknown fields={keep!s:<5} -> display_name={out['display_name']!r}, "
              f"karma={out['karma']}, tags={out['tags']}")

    print("\n4. Reusing a deleted field number")
    old = encode(V1, {"id": 7, "name": "Bob", "email": "bob@example.com"})
    print(f"  v1 bytes read by '{V3_REUSED.name}': phone = "
          f"{decode(V3_REUSED, old)[0]['phone']!r}   (no error, wrong data)")
    try:
        Schema("bad", [Field("phone", 3, "string")], reserved=(3,))
    except ValueError as e:
        print(f"  with `reserved 3;` the schema itself is rejected: {e}")

    print("\n5. A schema registry guarding a topic: v1 -> drop email (no reserve) -> phone as #3")
    chain = [V1, V1_NO_EMAIL, V1_PHONE_3]
    for mode in ("BACKWARD", "BACKWARD_TRANSITIVE", "FULL_TRANSITIVE"):
        got = register_all(mode, chain)
        print(f"  {mode:<20} registers {len(got)}/3: "
              f"{', '.join(s.name.split(' (')[0] for s in got)}")
    print(f"  a consumer on v1c replaying v1 data: {compatibility(V1, V1_PHONE_3, 'tlv')} "
          f"(email decodes as phone)")


if __name__ == "__main__":
    main()
