#!/usr/bin/env python3
"""peak blasphemy: private whole-game Texture2D census -> texture manifest TSV.

SOURCE ONLY. The manifest it emits is derived game data: generate it only
under a private directory, never commit it to this public repo, and stage it
only inside the private inputs tar (see docs / delivery notes). This script
contains no game data; it parses, on the build machine:

  romfs.img index (DMROMFS1) -> UnityFS bundles (LZMA/LZ4/LZ4HC/stored)
  -> serialized files (format 17..22) -> object tables -> Texture2D (28)
     field decode via the file's own type tree, borrowing a same-class,
     same-hash tree from another file when a serialized file strips trees.
     Type-tree string offsets with the high bit set resolve through Unity's
     common-string table, read from the private patched guest `main`
     (--common-strings-from). Without that private input the object tables
     still parse and every Texture2D is still enumerated, but w/h/format/
     mips/stream fields are emitted as explicit unknowns, never guessed.

Per texture the TSV records bundle path + romfs offset/size, node, pathID,
name, w/h/format/mips/complete size/image count/dimension/colour space,
source kind (stream .resS / inline / none / unknown), stream node/offset/
size, source size, decompressed bundle-payload offset of the source bytes,
absolute romfs offset when (and only when) the source range lies inside a
single stored (uncompressed) bundle block or a non-bundle file, and the
SHA-256 of the exact source bytes. Compressed bundles have no contiguous
absolute romfs offset for their payload, so that column is -1 there: the
device build must read the bundle through romfs and decompress, exactly as
Unity does, or use the payload offset against a decompressed bundle cache.
No format conversion happens here; in particular nothing is ASTC-converted.

Usage (private paths only for --out):
  peak_texture_manifest.py --romfs romfs.img \
      --common-strings-from patched/main.patched.bin \
      --out private/texture_manifest.tsv [--summary private/summary.json]

Exit status is non-zero if any bundle/serialized file fails to parse or any
stream range falls outside its node; the manifest is still written with the
failures counted in the summary, so a partial census is never silent.
Only the Python standard library is required; if the `lz4` package is
present it is used for block decompression, else a built-in pure-Python
LZ4 block decoder runs (slower, same bytes).
"""
import argparse
import collections
import hashlib
import json
import lzma
import os
import struct
import sys

CLASS_TEXTURE2D = 28
# Only names we are certain of; the numeric format is authoritative and an
# unlisted number is reported as unknown rather than guessed.
FORMAT_NAMES = {1: "Alpha8", 3: "RGB24", 4: "RGBA32", 10: "DXT1/BC1",
                12: "DXT5/BC3"}

COLUMNS = ["bundle_path", "bundle_romfs_offset", "bundle_size", "in_bundle",
           "node_name", "path_id", "name", "width", "height", "format",
           "format_name", "mip_count", "complete_image_size", "image_count",
           "dimension", "color_space", "source_kind", "stream_node",
           "stream_offset", "stream_size", "inline_size", "source_size",
           "bundle_payload_offset", "romfs_absolute_offset",
           "content_sha256", "fields_unknown"]


# ---------------------------------------------------------------- LZ4 block
def _lz4_block_pure(raw, size):
    out = bytearray()
    p, n = 0, len(raw)
    while p < n:
        token = raw[p]; p += 1
        lit = token >> 4
        if lit == 15:
            while True:
                b = raw[p]; p += 1; lit += b
                if b != 255:
                    break
        out += raw[p:p + lit]; p += lit
        if p >= n:
            break
        off = raw[p] | (raw[p + 1] << 8); p += 2
        if off == 0:
            raise ValueError("LZ4: zero match offset")
        mlen = token & 15
        if mlen == 15:
            while True:
                b = raw[p]; p += 1; mlen += b
                if b != 255:
                    break
        mlen += 4
        start = len(out) - off
        if start < 0:
            raise ValueError("LZ4: match before output start")
        if off >= mlen:
            out += out[start:start + mlen]
        else:  # overlapping match repeats the last `off` bytes
            pat = bytes(out[start:])
            out += (pat * (mlen // off + 1))[:mlen]
    if len(out) != size:
        raise ValueError(f"LZ4: decoded {len(out)} bytes, expected {size}")
    return bytes(out)


try:
    import lz4.block as _lz4_pkg

    def lz4_block(raw, size):
        return _lz4_pkg.decompress(raw, uncompressed_size=size)
except Exception:  # pragma: no cover - depends on build machine
    lz4_block = _lz4_block_pure


def _decomp(raw, size, kind):
    if kind == 0:
        if len(raw) != size:
            raise ValueError("stored block size mismatch")
        return raw
    if kind == 1:  # Unity LZMA: 5 property bytes + raw stream
        props = raw[0]
        dict_size = struct.unpack_from("<I", raw, 1)[0]
        lc, lp, pb = props % 9, (props // 9) % 5, props // 45
        f = lzma.LZMADecompressor(
            lzma.FORMAT_RAW,
            filters=[{"id": lzma.FILTER_LZMA1, "dict_size": dict_size,
                      "lc": lc, "lp": lp, "pb": pb}])
        return f.decompress(raw[5:], size)[:size]
    if kind in (2, 3):  # LZ4 / LZ4HC, same block format
        return lz4_block(raw, size)
    raise ValueError(f"UnityFS: unknown compression {kind}")


# ------------------------------------------------------------------- romfs
def read_romfs_index(path):
    """DMROMFS1 image -> [(guest_path, data_offset, size)] for files."""
    head = struct.Struct("<8sQQQ")
    ent = struct.Struct("<QQIHBB")
    with open(path, "rb") as f:
        magic, ioff, isz, count = head.unpack(f.read(head.size))
        if magic != b"DMROMFS1":
            raise ValueError("not a DMROMFS1 romfs image")
        f.seek(ioff)
        raw = f.read(isz)
    if len(raw) != isz:
        raise ValueError("romfs index truncated")
    pool = raw[count * ent.size:]
    entries = [ent.unpack_from(raw, k * ent.size) for k in range(count)]
    files, todo = [], [(0, "")]
    while todo:
        k, prefix = todo.pop()
        a, b, no, nl, typ, _flags = entries[k]
        if typ == 0:  # directory: a = first child, b = child count
            for c in range(a, a + b):
                ca, _cb, cno, cnl, _ct, _cf = entries[c]
                name = pool[cno:cno + cnl].decode("utf-8", "replace")
                todo.append((c, prefix + "/" + name if prefix else name))
        else:
            files.append((prefix, a, b))
    files.sort()
    return files


# ----------------------------------------------------------------- UnityFS
UNITYFS = b"UnityFS\0"


def _cstr(d, p):
    e = d.index(b"\0", p)
    return d[p:e].decode("utf-8", "replace"), e + 1


def _bundle_header(d):
    fmt = struct.unpack_from(">I", d, 8)[0]
    _, p = _cstr(d, 12)
    _, p = _cstr(d, p)
    size, csz, usz, flags = struct.unpack_from(">qIII", d, p)
    p += 20
    if fmt >= 7:
        p = (p + 15) & ~15
    return fmt, size, csz, usz, flags, p


def bundle_payload(d):
    """(prefix_len, bundle_bytes) if d is / contains a UnityFS bundle."""
    if d[:8] == UNITYFS:
        return 0, d
    start = d.find(UNITYFS, 1, 256)
    if start < 0:
        return None
    try:
        fmt, size, csz, usz, flags, p = _bundle_header(d[start:start + 128])
    except (ValueError, struct.error):
        return None
    end = start + size
    if (6 <= fmt <= 8 and 0 < csz <= size - p and usz >= 24
            and (flags & 0x3F) <= 3 and 0 <= len(d) - end <= 3
            and not any(d[end:])):
        return start, d[start:end]
    return None


def bundle_nodes(d):
    """UnityFS bundle -> (payload_bytes, [(name, payload_off, size)],
    blocks) where blocks = [(decomp_off, decomp_size, comp_off_in_bundle,
    comp_size, compression)] for absolute-offset mapping of stored data."""
    if d[:8] != UNITYFS:
        raise ValueError("not UnityFS")
    _fmt, _size, csz, usz, flags, p = _bundle_header(d)
    if flags & 0x80:  # block info at end
        info_raw = d[len(d) - csz:]
    else:
        info_raw = d[p:p + csz]
        p += csz
    info = _decomp(info_raw, usz, flags & 0x3F)
    q = 16
    nb = struct.unpack_from(">i", info, q)[0]; q += 4
    blocks_meta = []
    for _ in range(nb):
        u, c, f = struct.unpack_from(">IIH", info, q); q += 10
        blocks_meta.append((u, c, f & 0x3F))
    nn = struct.unpack_from(">i", info, q)[0]; q += 4
    nodes = []
    for _ in range(nn):
        off, sz, _f = struct.unpack_from(">qqI", info, q); q += 20
        name, q = _cstr(info, q)
        nodes.append((name, off, sz))
    if flags & 0x200:  # BlockInfoNeedPaddingAtStart
        p = (p + 15) & ~15
    out = bytearray()
    blocks = []
    for u, c, kind in blocks_meta:
        blocks.append((len(out), u, p, c, kind))
        out += _decomp(d[p:p + c], u, kind)
        p += c
    return bytes(out), nodes, blocks


def absolute_offset(payload_off, size, blocks, bundle_romfs_off, prefix):
    """Absolute romfs offset iff [payload_off, +size) lies in one stored
    block; else -1 (compressed payload has no contiguous romfs address)."""
    if payload_off < 0 or size < 0:
        return -1
    for doff, dsize, coff, _csize, kind in blocks:
        if kind == 0 and doff <= payload_off and \
                payload_off + size <= doff + dsize:
            return bundle_romfs_off + prefix + coff + (payload_off - doff)
    return -1


# ------------------------------------------------------------- common strings
def common_strings(image):
    """Unity common-string table in the guest main -> {offset: string}."""
    a = image.find(b"AABB\0AnimationClip\0AnimationCurve\0")
    if a < 0:
        raise ValueError("no Unity common string table in main")
    tab, p = {}, a
    while True:
        e = image.index(b"\0", p)
        if e == p:
            break
        s = image[p:e]
        if not all(0x20 <= ch < 0x7F for ch in s):
            break
        tab[p - a] = s.decode()
        p = e + 1
    return tab


# --------------------------------------------------------- serialized files
class Node:
    __slots__ = ("type", "name", "size", "flags", "kids")

    def __init__(self, t, n, z, f):
        self.type, self.name, self.size, self.flags, self.kids = t, n, z, f, []


PRIM = {"SInt8": "b", "UInt8": "B", "char": "B", "bool": "?",
        "SInt16": "h", "short": "h", "UInt16": "H",
        "unsigned short": "H", "SInt32": "i", "int": "i", "UInt32": "I",
        "unsigned int": "I", "Type*": "i", "SInt64": "q",
        "long long": "q", "UInt64": "Q", "unsigned long long": "Q",
        "FileSize": "Q", "float": "f", "double": "d"}


class Reader:
    def __init__(self, d, le):
        self.d, self.p, self.e = d, 0, "<" if le else ">"

    def u(self, fmt):
        v = struct.unpack_from(self.e + fmt, self.d, self.p)
        self.p += struct.calcsize(self.e + fmt)
        return v[0] if len(v) == 1 else v

    def i32(self):
        v, = struct.unpack_from(self.e + "i", self.d, self.p)
        self.p += 4
        return v

    def align(self):
        self.p = (self.p + 3) & ~3


def _read(r, n):
    if n.type in PRIM and not n.kids:
        v = r.u(PRIM[n.type])
    elif n.type == "string":
        ln = r.i32()
        v = r.d[r.p:r.p + ln]
        r.p += ln
        try:
            v = v.decode("utf-8")
        except UnicodeDecodeError:
            pass
        if n.kids and n.kids[0].flags & 0x4000:
            r.align()
    elif n.kids and n.kids[0].type == "Array":
        arr = n.kids[0]
        cnt = r.i32()
        el = arr.kids[1]
        if el.type in ("UInt8", "char", "SInt8") and not el.kids:
            v = r.d[r.p:r.p + cnt]
            r.p += cnt
        elif el.type in PRIM and not el.kids:
            f = PRIM[el.type]
            w = struct.calcsize(f)
            v = list(struct.unpack_from(r.e + f * cnt, r.d, r.p))
            r.p += w * cnt
        else:
            v = [_read(r, el) for _ in range(cnt)]
        if arr.flags & 0x4000:
            r.align()
    elif n.type == "TypelessData":
        cnt = r.i32()
        v = r.d[r.p:r.p + cnt]
        r.p += cnt
    else:
        v = {k.name: _read(r, k) for k in n.kids}
    if n.flags & 0x4000:
        r.align()
    return v


def is_serialized(d):
    if len(d) < 48:
        return False
    ver = struct.unpack_from(">I", d, 8)[0]
    if not 17 <= ver <= 22 or d[16] not in (0, 1):
        return False
    if ver >= 22:
        msz, fsz, doff = struct.unpack_from(">Iqq", d, 20)
    else:
        msz, fsz, _v, doff = struct.unpack_from(">IIII", d, 0)
    return fsz == len(d) and 0 < msz < fsz and doff <= fsz


def serialized_tables(d, common, trees):
    """-> (little_endian, data_offset, [(class, hash, tree|None)],
    [(path_id, start, size, type_index)]). Records Texture2D trees into
    `trees` and borrows a same-(class,hash) tree when this file has none."""
    _msz, _fsz, ver, doff = struct.unpack_from(">IIII", d, 0)
    if not 17 <= ver <= 22:
        raise ValueError(f"serialized format {ver} unsupported")
    p = 16
    le = d[p] == 0
    p += 4
    if ver >= 22:
        _msz, _fsz, doff, _unk = struct.unpack_from(">Iqqq", d, p)
        p += 28
    r = Reader(d, le)
    r.p = p
    _, r.p = _cstr(d, r.p)   # unity version
    r.i32()                  # target platform
    has_trees = r.u("?")
    tlist = []
    for _ in range(r.i32()):
        cid = r.i32()
        r.u("B")
        r.u("h")
        if cid == 114:
            r.p += 16        # script id
        h = d[r.p:r.p + 16]
        r.p += 16
        root = None
        if has_trees:
            nn, sb = r.i32(), r.i32()
            raw = [r.u("HBBIIiiiQ" if ver >= 19 else "HBBIIiii")
                   for _ in range(nn)]
            buf = d[r.p:r.p + sb]
            r.p += sb

            def st(o, buf=buf):
                if o & 0x80000000:
                    return common.get(o & 0x7FFFFFFF,
                                      f"?{o & 0x7FFFFFFF}")
                return buf[o:buf.index(b"\0", o)].decode("utf-8", "replace")

            stack = []
            for row in raw:
                _v, lv, _tf, to, no, bs, _ix, mf = row[:8]
                nd = Node(st(to), st(no), bs, mf)
                del stack[lv:]
                if stack:
                    stack[-1].kids.append(nd)
                else:
                    root = nd
                stack.append(nd)
            if ver >= 21:
                n = r.i32()
                r.p += 4 * n  # type dependencies
            if cid == CLASS_TEXTURE2D:
                trees.setdefault((cid, h), root)
        elif cid == CLASS_TEXTURE2D:
            root = trees.get((cid, h))
        tlist.append((cid, h, root))
    objs = []
    for _ in range(r.i32()):
        r.align()
        pid = r.u("q")
        start = r.u("q") if ver >= 22 else r.u("I")
        size = r.u("I")
        ti = r.i32()
        objs.append((pid, start, size, ti))
    return le, doff, tlist, objs


# ------------------------------------------------------------------- census
def _esc(s):
    if s is None:
        return ""
    if isinstance(s, bytes):
        s = s.decode("utf-8", "replace")
    return (str(s).replace("\\", "\\\\").replace("\t", "\\t")
            .replace("\n", "\\n").replace("\r", "\\r"))


def census(romfs_path, common):
    files = read_romfs_index(romfs_path)
    rows = []
    stats = collections.Counter()
    romfs_by_path = {path: (off, size) for path, off, size in files}
    romfs_f = open(romfs_path, "rb")  # sibling .resS resolution
    errors = []
    trees = {}
    deferred = []  # serialized nodes whose Texture2D tree was not yet seen

    def _sibling(bundle_path, base):
        cand = (bundle_path.rsplit("/", 1)[0] + "/" + base
                if "/" in bundle_path else base)
        if cand in romfs_by_path:
            off, size = romfs_by_path[cand]
            return cand, off, size
        return None

    def emit(bundle_path, bundle_off, bundle_size, in_bundle, node_name,
             node_payload_off, payload, blocks, prefix, le, doff, tlist,
             objs, defer_ok):
        """Append one row per Texture2D object in a serialized node.
        Returns False if the node must be deferred for a borrowed tree."""
        node_bytes = payload[node_payload_off:
                             node_payload_off + _node_len[0]] \
            if in_bundle else payload
        by_name = {n: (o, s) for n, o, s in _nodes[0]}
        for pid, start, size, ti in objs:
            cid, h, root = tlist[ti]
            if cid != CLASS_TEXTURE2D:
                continue
            if root is None and defer_ok:
                return False
            row = dict.fromkeys(COLUMNS, "")
            row.update(bundle_path=bundle_path,
                       bundle_romfs_offset=bundle_off,
                       bundle_size=bundle_size, in_bundle=int(in_bundle),
                       node_name=node_name, path_id=pid,
                       romfs_absolute_offset=-1, bundle_payload_offset=-1,
                       source_kind="unknown", format_name="unknown")
            unknown = []
            obj = None
            if root is None:
                unknown.append("type_tree")
            else:
                try:
                    r = Reader(node_bytes[doff + start:
                                          doff + start + size], le)
                    obj = _read(r, root)
                    if not isinstance(obj, dict):
                        raise ValueError("Texture2D root is not a struct")
                except Exception as e:  # enumerated, fields unknown
                    errors.append(f"{bundle_path} {node_name} pid={pid}: "
                                  f"decode {type(e).__name__} {e}")
                    unknown.append("decode_failed")
                    obj = None
            if obj is not None:
                def field(key, col):
                    v = obj.get(key)
                    if v is None:
                        unknown.append(col)
                        return ""
                    return v
                row["name"] = _esc(obj.get("m_Name", ""))
                row["width"] = field("m_Width", "width")
                row["height"] = field("m_Height", "height")
                row["format"] = field("m_TextureFormat", "format")
                row["format_name"] = FORMAT_NAMES.get(row["format"],
                                                      "unknown")
                row["mip_count"] = field("m_MipCount", "mip_count")
                row["complete_image_size"] = field(
                    "m_CompleteImageSize", "complete_image_size")
                row["image_count"] = field("m_ImageCount", "image_count")
                row["dimension"] = field("m_TextureDimension", "dimension")
                row["color_space"] = field("m_ColorSpace", "color_space")
                inline = obj.get("image data") or b""
                row["inline_size"] = len(inline)
                sd = obj.get("m_StreamData") or {}
                soff, ssize = sd.get("offset"), sd.get("size")
                spath = sd.get("path") or ""
                row["stream_offset"] = "" if soff is None else soff
                row["stream_size"] = "" if ssize is None else ssize
                src = None
                if ssize:
                    base = spath.rsplit("/", 1)[-1]
                    row["stream_node"] = base
                    row["source_kind"] = "stream"
                    row["source_size"] = ssize
                    if base in by_name:
                        noff, nsize = by_name[base]
                        if 0 <= soff and soff + ssize <= nsize:
                            src = payload[noff + soff:noff + soff + ssize]
                            row["bundle_payload_offset"] = noff + soff
                            if in_bundle:
                                row["romfs_absolute_offset"] = \
                                    absolute_offset(noff + soff, ssize,
                                                    blocks, bundle_off,
                                                    prefix)
                            else:
                                row["romfs_absolute_offset"] = \
                                    bundle_off + noff + soff
                        else:
                            errors.append(
                                f"{bundle_path} pid={pid}: stream range "
                                f"{soff}+{ssize} outside {base} ({nsize})")
                            unknown.append("stream_range")
                    elif _sibling(bundle_path, base) is not None:
                        # Non-bundle serialized file (Data/*.assets): its
                        # .resS is a sibling file in romfs, not a node.
                        spath_full, soff_abs, ssize_file = \
                            _sibling(bundle_path, base)
                        row["stream_node"] = spath_full
                        if 0 <= soff and soff + ssize <= ssize_file:
                            romfs_f.seek(soff_abs + soff)
                            src = romfs_f.read(ssize)
                            if len(src) != ssize:
                                src = None
                                unknown.append("stream_range")
                            else:
                                row["romfs_absolute_offset"] = \
                                    soff_abs + soff
                        else:
                            errors.append(
                                f"{bundle_path} pid={pid}: stream range "
                                f"{soff}+{ssize} outside {spath_full} "
                                f"({ssize_file})")
                            unknown.append("stream_range")
                    else:
                        errors.append(f"{bundle_path} pid={pid}: stream "
                                      f"node {base!r} not in bundle")
                        unknown.append("stream_node")
                elif inline:
                    row["source_kind"] = "inline"
                    row["source_size"] = len(inline)
                    src = inline
                    # Exact offset of the inline bytes inside the object is
                    # not tracked by the generic decode: payload/absolute
                    # offsets stay -1 rather than approximate.
                    unknown.append("inline_offset")
                else:
                    row["source_kind"] = "none"
                    row["source_size"] = 0
                    src = b""
                if src is not None:
                    row["content_sha256"] = hashlib.sha256(src).hexdigest()
                else:
                    unknown.append("content_sha256")
            else:
                for col in ("width", "height", "format", "mip_count",
                            "complete_image_size", "source_size",
                            "content_sha256"):
                    if col not in unknown:
                        unknown.append(col)
            row["fields_unknown"] = ",".join(unknown)
            rows.append(row)
        return True

    # Mutable context for emit() (node list / node length of current file).
    _nodes = [[]]
    _node_len = [0]

    def process(path, off, size, data, defer_ok=True, count=True):
        found = bundle_payload(data)
        if found is not None:
            prefix, bundle = found
            try:
                payload, nodes, blocks = bundle_nodes(bundle)
            except Exception as e:
                if count:
                    stats["bundle_errors"] += 1
                    errors.append(f"{path}: bundle {type(e).__name__} {e}")
                return
            # Parse every serialized node's tables first: if a Texture2D
            # tree must be borrowed and none has been seen yet, defer the
            # whole file before emitting any row (no partial duplicates).
            parsed = []
            for name, noff, nsize in nodes:
                node = payload[noff:noff + nsize]
                if not is_serialized(node):
                    continue
                try:
                    parsed.append((name, noff, nsize,
                                   serialized_tables(node, common, trees)))
                except Exception as e:
                    if count:
                        stats["serialized_errors"] += 1
                        errors.append(f"{path} {name}: tables "
                                      f"{type(e).__name__} {e}")
            if defer_ok and any(
                    cid == CLASS_TEXTURE2D and root is None
                    for _n, _o, _s, (_le, _d, tlist, objs) in parsed
                    for _pid, _st, _sz, ti in objs
                    for cid, _h, root in [tlist[ti]]):
                deferred.append((path, off, size))
                return
            if count:
                stats["bundles"] += 1
                stats["bundle_nodes"] += len(nodes)
                stats["serialized_nodes"] += len(parsed)
                for name, _noff, nsize in nodes:
                    if name.endswith(".resS"):
                        stats["ress_nodes"] += 1
                        stats["ress_bytes"] += nsize
            _nodes[0] = nodes
            for name, noff, nsize, (le, doff, tlist, objs) in parsed:
                _node_len[0] = nsize
                emit(path, off, size, True, name, noff, payload, blocks,
                     prefix, le, doff, tlist, objs, False)
        else:
            _nodes[0] = [(path, 0, size)]
            if not is_serialized(data):
                if count:
                    stats["non_bundle_files"] += 1
                return
            try:
                le, doff, tlist, objs = serialized_tables(data, common,
                                                          trees)
            except Exception as e:
                if count:
                    stats["non_bundle_files"] += 1
                    stats["serialized_errors"] += 1
                    errors.append(f"{path}: tables {type(e).__name__} {e}")
                return
            if defer_ok and any(
                    tlist[ti][0] == CLASS_TEXTURE2D
                    and tlist[ti][2] is None
                    for _pid, _st, _sz, ti in objs):
                deferred.append((path, off, size))
                return
            if count:
                stats["non_bundle_files"] += 1
                stats["serialized_nodes"] += 1
            _node_len[0] = size
            emit(path, off, size, False, path, 0, data, [], 0,
                 le, doff, tlist, objs, False)

    with open(romfs_path, "rb") as f:
        for path, off, size in files:
            stats["romfs_files"] += 1
            stats["romfs_file_bytes"] += size
            f.seek(off)
            data = f.read(size)
            if len(data) != size:
                errors.append(f"{path}: short read {len(data)}/{size}")
                continue
            process(path, off, size, data)
        # Second pass only for files deferred awaiting a borrowed tree;
        # by now every tree in the game has been collected.
        seen = set()
        for path, off, size in deferred:
            if (path, off) in seen:
                continue
            seen.add((path, off))
            stats["deferred_files"] += 1
            f.seek(off)
            # Deferred files were not counted in pass one, so count here.
            process(path, off, size, f.read(size), defer_ok=False)

    romfs_f.close()
    rows.sort(key=lambda r: (r["bundle_path"], r["node_name"],
                             r["path_id"]))
    return rows, stats, errors


def summarise(rows, stats, errors):
    per_format = {}
    for r in rows:
        key = str(r["format"]) if r["format"] != "" else "unknown"
        e = per_format.setdefault(key, {"count": 0, "source_bytes": 0,
                                        "name": r["format_name"]})
        e["count"] += 1
        e["source_bytes"] += r["source_size"] if \
            isinstance(r["source_size"], int) else 0
    return {
        "romfs_files": stats["romfs_files"],
        "romfs_file_bytes": stats["romfs_file_bytes"],
        "bundles": stats["bundles"],
        "non_bundle_files": stats["non_bundle_files"],
        "bundle_nodes": stats["bundle_nodes"],
        "serialized_nodes": stats["serialized_nodes"],
        "ress_nodes": stats["ress_nodes"],
        "ress_bytes": stats["ress_bytes"],
        "texture_rows": len(rows),
        "texture_rows_in_bundles": sum(r["in_bundle"] for r in rows),
        "texture_rows_outside_bundles":
            sum(1 - r["in_bundle"] for r in rows),
        "source_bytes_total": sum(
            r["source_size"] for r in rows
            if isinstance(r["source_size"], int)),
        "complete_image_bytes_total": sum(
            r["complete_image_size"] for r in rows
            if isinstance(r["complete_image_size"], int)),
        "streamed": sum(1 for r in rows if r["source_kind"] == "stream"),
        "inline": sum(1 for r in rows if r["source_kind"] == "inline"),
        "no_source": sum(1 for r in rows if r["source_kind"] == "none"),
        "unknown_source": sum(1 for r in rows
                              if r["source_kind"] == "unknown"),
        "rows_with_unknown_fields":
            sum(1 for r in rows if r["fields_unknown"]),
        "rows_with_absolute_romfs_offset":
            sum(1 for r in rows
                if isinstance(r["romfs_absolute_offset"], int)
                and r["romfs_absolute_offset"] >= 0),
        "per_format": dict(sorted(per_format.items(),
                                  key=lambda kv: -kv[1]["count"])),
        "bundle_errors": stats["bundle_errors"],
        "serialized_errors": stats["serialized_errors"],
        "deferred_files": stats["deferred_files"],
        "errors": errors[:50],
        "error_count": len(errors),
    }


BUNDLE_COLUMNS = ["path", "romfs_offset", "size", "category", "is_bundle"]

def bundle_category(path):
    """Whole-game coverage category (audit census: scene 718, FMOD bank
    79, video mp4 20, font 1, other bundle 590 = 1,408 bundles; plus
    20 non-bundle files). Priority order matters: mp4/bank/font before
    scene, exactly as the census classification."""
    low = path.lower()
    if low.endswith(".bundle"):
        if "mp4" in low:
            return "video", 1
        if "bank" in low:
            return "audio_fmod_bank", 1
        if "font" in low:
            return "font", 1
        if "scene" in low:
            return "scene", 1
        return "other_bundle", 1
    if low.endswith((".json", ".xml", ".dat", ".config")):
        return "metadata_catalog", 0
    return "nonbundle_other", 0

def bundle_manifest_rows(romfs_path):
    rows = []
    for path, off, size in read_romfs_index(romfs_path):
        cat, is_bundle = bundle_category(path)
        rows.append({"path": path, "romfs_offset": off, "size": size,
                     "category": cat, "is_bundle": is_bundle})
    return rows


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--romfs", required=True, help="private romfs.img")
    ap.add_argument("--common-strings-from",
                    help="private patched guest main carrying Unity's "
                         "common-string table (field decode)")
    ap.add_argument("--out", required=True,
                    help="manifest TSV path (PRIVATE directory only)")
    ap.add_argument("--summary", help="optional summary JSON path (private)")
    ap.add_argument("--bundle-out",
                    help="whole-game bundle/file manifest TSV (PRIVATE only): "
                         "every romfs file with coverage category, for "
                         "first-launch page-warm + [peak-coverage] counts")
    args = ap.parse_args(argv)

    common = {}
    if args.common_strings_from:
        with open(args.common_strings_from, "rb") as f:
            common = common_strings(f.read())
        print(f"common strings: {len(common)}")
    else:
        print("WARNING: no --common-strings-from; Texture2D fields will "
              "be explicit unknowns", file=sys.stderr)

    rows, stats, errors = census(args.romfs, common)
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "w", encoding="utf-8", newline="\n") as f:
        f.write("\t".join(COLUMNS) + "\n")
        for r in rows:
            f.write("\t".join(_esc(r[c]) for c in COLUMNS) + "\n")
    if args.bundle_out:
        brows = bundle_manifest_rows(args.romfs)
        os.makedirs(os.path.dirname(os.path.abspath(args.bundle_out)),
                    exist_ok=True)
        with open(args.bundle_out, "w", encoding="utf-8", newline="\n") as f:
            f.write("\t".join(BUNDLE_COLUMNS) + "\n")
            for r in brows:
                f.write("\t".join(_esc(r[c]) for c in BUNDLE_COLUMNS) + "\n")
        cats = collections.Counter(r["category"] for r in brows)
        print("bundle_manifest rows", len(brows), "bundles",
              sum(r["is_bundle"] for r in brows), dict(sorted(cats.items())))
    summary = summarise(rows, stats, errors)
    summary["manifest_bytes"] = os.path.getsize(args.out)
    h = hashlib.sha256()
    with open(args.out, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    summary["manifest_sha256"] = h.hexdigest()
    print(json.dumps(summary, indent=1, sort_keys=True))
    if args.summary:
        with open(args.summary, "w", encoding="utf-8") as f:
            json.dump(summary, f, indent=1, sort_keys=True)
            f.write("\n")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
