"""Makes src/shader_list.bin, the list of shaders and pipelines that src/gowj_preload.cpp prepares at the first start.

    shader_index <CookedXbox360> index.bin
    python tools/build_shader_list.py index.bin src/shader_list.bin <cache/shaders/shareable> [more stores ...]

A store is what the runtime wrote while the game was played. The list has hashes, render states and the words of the
vertex shaders that the console fills in from the vertex format; no code of the game. Needs numpy and xxhash.
"""
import collections
import os
import struct
import sys

import numpy as np
import xxhash

PIPELINE = 72


def read_index(path):
    b = open(path, "rb").read()
    p = 4
    names = []
    for _ in range(struct.unpack_from("<I", b)[0]):
        names.append(b[p + 1 : p + 1 + b[p]].decode())
        p += 1 + b[p]
    codes = {}
    while p < len(b):
        h, pixel, size, count = struct.unpack_from("<QIII", b, p)
        p += 20
        packages = struct.unpack_from("<%dH" % count, b, p)
        p += count * 2
        codes[h] = (pixel, packages, b[p : p + size])
        p += size
    return names, codes


def read_store(folder):
    b = open(os.path.join(folder, "4D530A26.xsh"), "rb").read()
    shaders = {}
    p = 8
    while p + 12 <= len(b):
        h, info = struct.unpack_from("<QI", b, p)
        n = (info & 0x7FFFFFFF) * 4
        code = b[p + 12 : p + 12 + n]
        if len(code) != n or xxhash.xxh3_64_intdigest(code) != h:
            break
        shaders[h] = (info >> 31, code)
        p += 12 + n
    d = open(os.path.join(folder, "4D530A26.rtv.d3d12.xpso"), "rb").read()
    pipelines = []
    for p in range(12, len(d) - PIPELINE + 1, PIPELINE):
        r = d[p : p + PIPELINE]
        if xxhash.xxh3_64_intdigest(r[8:]) != struct.unpack_from("<Q", r)[0]:
            break
        pipelines.append(r)
    return b[:8], d[:12], shaders, pipelines


def main():
    names, codes = read_index(sys.argv[1])
    headers, shaders, pipelines = None, {}, {}
    for folder in sys.argv[3:]:
        a, b, s, d = read_store(folder)
        if headers and headers != (a, b):
            sys.exit(folder + ": made by another version of the runtime")
        headers = (a, b)
        for h, v in s.items():
            shaders.setdefault(h, v)
        for r in d:
            pipelines.setdefault(r[:8], r)

    by_size = collections.defaultdict(list)
    for h, (pixel, _, code) in codes.items():
        by_size[pixel, len(code)].append(h)
    tables = {}
    records, lost = {}, {}
    for h, (pixel, code) in shaders.items():
        if h in codes:
            records[h] = (h, pixel, len(code) // 4, [])
            continue
        key = pixel, len(code)
        if key not in by_size:
            lost[h] = "no code of this length"
            continue
        if key not in tables:
            tables[key] = np.frombuffer(b"".join(codes[x][2] for x in by_size[key]), ">u4").reshape(len(by_size[key]), -1)
        mine = np.frombuffer(code, ">u4")
        differs = tables[key] != mine
        best = int(differs.sum(1).argmin())
        words = np.flatnonzero(differs[best])
        # Only vertex fetches are filled in by the console: three words each. More than that is another shader.
        if len(words) > max(4, len(mine) // 3):
            lost[h] = "%d of %d words differ" % (len(words), len(mine))
            continue
        records[h] = (by_size[key][best], pixel, len(mine), [(int(w), int(mine[w])) for w in words])

    good = [r for r in pipelines.values() if all(h == 0 or h in records for h in (struct.unpack_from("<Q", r, 8)[0], struct.unpack_from("<Q", r, 24)[0]))]
    used = {h for r in good for h in (struct.unpack_from("<Q", r, 8)[0], struct.unpack_from("<Q", r, 24)[0]) if h}
    records = {h: v for h, v in records.items() if h in used}

    # The fewest packages that hold everything.
    need = {v[0] for v in records.values()}
    holds = collections.defaultdict(set)
    for h in need:
        for p in codes[h][1]:
            holds[p].add(h)
    packages = []
    while need:
        p = max(holds, key=lambda x: (len(holds[x] & need), "_LOC_" not in names[x], -x))
        packages.append(names[p])
        need -= holds[p]

    patches = [x for v in records.values() for x in v[3]]
    out = b"GPL1" + headers[0] + headers[1] + struct.pack("<5I", len(packages), len(records), len(patches), len(good), PIPELINE)
    out += b"".join(bytes([len(n)]) + n.encode() for n in packages)
    out += b"".join(struct.pack("<QQIII", h, v[0], v[1], v[2], len(v[3])) for h, v in records.items())
    out += b"".join(struct.pack("<II", *x) for x in patches) + b"".join(good)
    open(sys.argv[2], "wb").write(out)
    print("%d shaders (%d filled in, %d words), %d of %d pipelines, %d packages, %d bytes; %d shaders not found" % (
        len(records), sum(1 for v in records.values() if v[3]), len(patches), len(good), len(pipelines), len(packages), len(out), len(lost)))
    for h, why in lost.items():
        print("  %016X %s: %s" % (h, "pixel" if shaders[h][0] else "vertex", why))


if __name__ == "__main__":
    main()
