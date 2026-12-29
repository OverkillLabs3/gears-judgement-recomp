"""Makes src/light_slots.bin from the output of tools/light_slots.cpp: build_light_slots.py <list> <out>

One entry of 24 bytes for each shader that draws a surface with the light of the level, sorted by its hash (of vertex
shaders what gowj_ucode.h leaves). What the fields are is in gowj_path.cpp (Entry)."""

import struct
import sys

PIXEL = "TBasePassPixelShader"
NONE = 255
# How the light of the level gets to a surface.
TEXTURE, VERTEX, HARMONICS, ONE_LAMP, SEVERAL, NOTHING = range(6)
found = {}
clash = 0


def slots(block):
    return [struct.unpack_from(">3H", block, i * 6) for i in range(len(block) // 6)]


def constants(slot):
    """First constant of a parameter, and how many."""
    at, size, buffer = slot
    whole = size and not (at % 16 or size % 16 or buffer) and at // 16 + size // 16 <= 64
    return (at // 16, size // 16) if whole else (NONE, 0)


with open(sys.argv[1]) as lines:
    for line in lines:
        code, kind, name, start, end = line.split()
        start, end = slots(bytes.fromhex(start).ljust(132, b"\0")), slots(bytes.fromhex(end))
        light, sky, textures = 0, NONE, NONE
        used = []
        if kind == "P" and name.startswith(PIXEL):
            policy = name[len(PIXEL) :]
            if constants(end[1])[1] == 1 and constants(end[2])[1] == 1:
                sky = constants(end[1])[0] | (constants(end[2])[0] << 8)
            if "LightMapTexturePolicy" in policy:
                way = TEXTURE
                first = next((i for i in range(4) if start[i][1] == 2), 0)
                textures = start[first][0] if start[first][1] == 2 else NONE
                used = [start[first + 1]]
                if "Shadowed" in policy:
                    used.append(start[first + (7 if "DistanceField" in policy else 6)])
            elif policy.startswith("FSHLightLightMap"):
                way = HARMONICS
                used = [start[0], start[6]]
            elif policy.startswith("FDirectionalLightLightMap"):
                way = ONE_LAMP
                used = start[0:1]
            elif "MultiType" in policy:
                way = SEVERAL
                used = [start[2], start[14] if start[14][1] == 112 else (0, 0, 0)]
            elif "VertexLightMap" in policy:
                way = VERTEX
                used = start[2:3] if "Shadowed" in policy else []
            else:
                way = NOTHING
        elif kind == "P" and name.startswith("TLightPixelShaderFSphericalHarmonicLightPolicy"):
            way = HARMONICS
            used = [start[1], start[0]]
        elif kind == "V" and "VertexLightMapPolicy" in name:
            way = VERTEX
            used = start[0:1]
        elif kind == "V" and "FDirectionalLightLightMapPolicy" in name:
            way = ONE_LAMP
        else:
            continue
        first = constants(used[0])[0] if used else NONE
        if kind == "V" and way == ONE_LAMP and start[0][1] == 16 and not start[0][0] % 16:
            first = start[0][0] // 16  # where its one lamp stands. It holds no light, so it is not in the mask
        harmonics = constants(used[1])[0] if way in (HARMONICS, SEVERAL) else NONE
        for slot in used:
            at, count = constants(slot)
            if count:
                light |= ((1 << count) - 1) << at
        entry = (light, sky if sky != NONE else 0xFFFF, way, textures & 0xFF, first, harmonics, kind == "V", "Shadowed" in name)
        old = found.get(int(code, 16))
        if old and old != entry:
            clash += 1
            continue
        found[int(code, 16)] = entry

with open(sys.argv[2], "wb") as out:
    for code in sorted(found):
        out.write(struct.pack("<QQHBBBBBB", code, *found[code]))
print(len(found), "shaders,", clash, "uses that differ")
