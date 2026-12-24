#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""A THP codec written from docs/THP.md alone, checked against docs/thp-vectors.json.

Nothing here comes from toe's C++: the tables below are §3 and §5 of the spec,
typed in by hand. That this passes is the evidence that the document and the
vectors are enough to write a codec in another language -- and it is about the
size such a codec is.

    python3 tools/thp_vectors.py [docs/thp-vectors.json]
"""
import base64
import json
import struct
import sys

# §5: every message's body, in wire order. A record is a tuple of field types.
TABINFO = ("u64", "str", "str", "str", "u16", "u16", "u8", "u64", "str")
PORT = ("u8", "u16", "str")
BODY = {
    0x01: ("hello", ["u16", "str", "str", ["str"]]),
    0x02: ("tabs", [[TABINFO]]),
    0x03: ("open", ["u32", "u16", "u16", "str", ["str"], ["pair"], "u8", "str"]),
    0x04: ("opened", ["u32", "str"]),
    0x05: ("attach", ["u16", "u16", "u64", ["str"], "u8"]),
    0x06: ("snapshot", ["u64", "str", "u16", "u16", "bytes"]),
    0x07: ("out", ["bytes"]),
    0x08: ("in", ["bytes"]),
    0x09: ("size", ["u16", "u16", "u16", "u16"]),
    0x0A: ("sized", ["u16", "u16"]),
    0x0B: ("ack", ["u64"]),
    0x0C: ("checkpoint", ["u64", "str", "bytes"]),
    0x0D: ("detach", []),
    0x0E: ("end", ["u8"]),
    0x0F: ("ended", ["i32"]),
    0x10: ("meta", ["str", "str", "str"]),
    0x11: ("layout", ["str", "bytes"]),
    0x12: ("claim", []),
    0x13: ("handoff", ["str", "u64", "u64", "u64", "u32", ["u64"]]),
    0x14: ("ping", ["u64"]),
    0x15: ("pong", ["u64"]),
    0x16: ("took", ["u64"]),
    0x17: ("mode", ["u8"]),
    0x20: ("listen", ["u32", "str"]),
    0x21: ("listening", ["u32", "str", "str"]),
    0x22: ("connect", ["u32", "u32", "str"]),
    0x23: ("connected", ["u32", "str"]),
    0x24: ("data", ["u32", "bytes"]),
    0x25: ("credit", ["u32", "u32"]),
    0x26: ("shut", ["u32", "u8"]),
    0x27: ("ports", [[PORT]]),
    0x7E: ("error", ["u32", "str"]),
    0x7F: ("bye", []),
}
INT = {"u8": "<B", "u16": "<H", "u32": "<I", "u64": "<Q", "i32": "<i"}
MAX_LIST = 65536


def put(t, v):
    if isinstance(t, tuple):  # rec: its length, then its fields
        body = b"".join(put(ft, fv) for ft, fv in zip(t, v))
        return struct.pack("<I", len(body)) + body
    if isinstance(t, list):  # list<T>
        return struct.pack("<I", len(v)) + b"".join(put(t[0], x) for x in v)
    if t in INT:
        return struct.pack(INT[t], v)
    if t == "str":
        b = v.encode()
        return struct.pack("<I", len(b)) + b
    if t == "pair":
        return put("str", v[0]) + put("str", v[1])
    if t == "bytes":
        return bytes.fromhex(v["bytes"])
    raise ValueError(t)


def encode(type_, tab, fields):
    body = b"".join(put(t, v) for t, v in zip(BODY[type_][1], fields))
    return struct.pack("<IBQ", 9 + len(body), type_, tab) + body


class Reader:
    """§3: past the end, every field reads as its zero value."""

    def __init__(self, b):
        self.b, self.at, self.ok = b, 0, True

    def left(self):
        return len(self.b) - self.at

    def fail(self):
        self.ok, self.at = False, len(self.b)

    def get(self, t):
        if isinstance(t, tuple):
            n = self.get("u32")
            if not self.ok or self.left() < n:
                self.fail()
                return [Reader(b"").get(ft) for ft in t]
            inner = Reader(self.b[self.at:self.at + n])
            self.at += n
            return [inner.get(ft) for ft in t]  # fields past the ones known are stepped over
        if isinstance(t, list):
            n = self.get("u32")
            if not self.ok:
                return []
            if n > self.left() or n > MAX_LIST:  # damage, not an allocation
                self.fail()
                return []
            out = []
            for _ in range(n):
                x = self.get(t[0])
                if not self.ok:
                    break
                out.append(x)
            return out
        if t in INT:
            size = struct.calcsize(INT[t])
            if self.left() < size:
                self.fail()
                return 0
            (v,) = struct.unpack_from(INT[t], self.b, self.at)
            self.at += size
            return v
        if t == "str":
            n = self.get("u32")
            if not self.ok or self.left() < n:
                self.fail()
                return ""
            s = self.b[self.at:self.at + n].decode(errors="replace")
            self.at += n
            return s
        if t == "pair":
            return [self.get("str"), self.get("str")]
        if t == "bytes":
            rest = self.b[self.at:]
            self.at = len(self.b)
            return {"bytes": rest.hex()}
        raise ValueError(t)


def decode(stream):
    """The first message of a stream: a dict, None (nothing to read yet, or only frames to skip), or "damage"."""
    at = 0
    while len(stream) - at >= 4:
        (n,) = struct.unpack_from("<I", stream, at)
        if n < 9:
            return "damage"
        if len(stream) - at - 4 < n:
            return None  # half a frame is no frame
        type_, tab = struct.unpack_from("<BQ", stream, at + 4)
        body = stream[at + 13:at + 4 + n]
        at += 4 + n
        if type_ not in BODY:
            continue  # rule 1: skipped
        r = Reader(body)
        return {"name": BODY[type_][0], "type": type_, "tab": tab, "fields": [r.get(t) for t in BODY[type_][1]]}
    return None


def wrap(frame, key=None):
    """§2.2: a frame as APC strings, 3072 bytes to a string."""
    parts = [frame[i:i + 3072] for i in range(0, len(frame), 3072)] or [b""]
    out = ""
    for i, p in enumerate(parts):
        last = i + 1 == len(parts)
        out += "\x1b_thp" + (";" if last else "+") + (key + ";" if key else "") + base64.b64encode(p).decode() + "\x1b\\"
    return out


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "docs/thp-vectors.json"
    v = json.load(open(path))
    bad = 0

    def check(ok, what):
        nonlocal bad
        if not ok:
            bad += 1
            print("  FAIL  " + what)

    for f in v["frames"]:
        wire = bytes.fromhex(f["hex"])
        check(encode(f["type"], f["tab"], f["fields"]) == wire, "encode " + f["name"])
        got = decode(wire)
        check(isinstance(got, dict) and got["name"] == f["name"] and got["tab"] == f["tab"] and got["fields"] == f["fields"], "decode " + f["name"])
    for d in v["decoding"]:
        check(decode(bytes.fromhex(d["hex"])) == d["reads_as"], "rule " + d["rule"] + ": " + d["what"])
    key = "k3J9xQa0k3J9xQa0k3J9xQ"
    for c in v["inband"]:
        if "frame" not in c:
            continue
        frame = bytes.fromhex(c["frame"])
        check(c["text"] in (wrap(frame), wrap(frame, key)), "in-band: " + c["what"])
    n = 2 * len(v["frames"]) + len(v["decoding"]) + sum(1 for c in v["inband"] if "frame" in c)
    print(("  ok    " if bad == 0 else "  FAIL  ") + f"{n - bad} of {n} vectors hold for a codec written from the spec alone")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
