# Read-only water scan of one worldspace in an ESM (evidence for NOTES-water.md, not a data generator):
# WRLD default water height (DNAM) / water form (NAM2), and per exterior CELL the HasWater flag (DATA 0x02), the water
# height (XCLW; FLT_MAX or absent = worldspace default) and water form override (XCWT). These are the record fields the
# engine's TESObjectCELL::GetExteriorWaterHeight / ExtraCellWaterType come from, which b5 WaterData reads at runtime.
# Copy of the Snow Cover WRLD/LAND scanner (record walking only). Usage: python -I vyn_water_scan.py <esm> <WorldEditorID>
import collections
import struct
import sys
import zlib

path, want = sys.argv[1], sys.argv[2].lower()
data = open(path, "rb").read()  # read only


def subrecords(buf):
    i = 0
    while i + 6 <= len(buf):
        t = buf[i:i + 4].decode("latin1")
        n = struct.unpack_from("<H", buf, i + 4)[0]
        if t == "XXXX":
            big = struct.unpack_from("<I", buf, i + 6)[0]
            i += 10
            t = buf[i:i + 4].decode("latin1")
            yield t, buf[i + 6:i + 6 + big]
            i += 6 + big
            continue
        yield t, buf[i + 6:i + 6 + n]
        i += 6 + n


def record_body(off):
    size, flags = struct.unpack_from("<II", data, off + 4)
    body = data[off + 24:off + 24 + size]
    return zlib.decompress(body[4:]) if flags & 0x40000 else body


worlds, cells = {}, []


def walk(start, end, world):
    i = start
    while i < end:
        t = data[i:i + 4]
        size = struct.unpack_from("<I", data, i + 4)[0]
        if t == b"GRUP":
            gtype = struct.unpack_from("<i", data, i + 12)[0]
            w = worlds.get(struct.unpack_from("<I", data, i + 8)[0], {}).get("edid", "?") if gtype == 1 else world
            walk(i + 24, i + size, w)
            i += size
            continue
        if t == b"WRLD":
            info = {"fid": struct.unpack_from("<I", data, i + 12)[0], "edid": ""}
            for st, sd in subrecords(record_body(i)):
                if st == "EDID":
                    info["edid"] = sd.rstrip(b"\0").decode("latin1")
                elif st == "DNAM":
                    info["dnam"] = struct.unpack_from("<ff", sd)
                elif st == "NAM2":
                    info["water"] = struct.unpack_from("<I", sd)[0]
            worlds[info["fid"]] = info
        elif t == b"CELL" and world and world.lower() == want:
            c = {"xclc": None, "flags": 0, "xclw": None, "xcwt": None}
            for st, sd in subrecords(record_body(i)):
                if st == "XCLC":
                    c["xclc"] = struct.unpack_from("<ii", sd)
                elif st == "DATA":
                    c["flags"] = sd[0]
                elif st == "XCLW":
                    c["xclw"] = struct.unpack_from("<f", sd)[0]
                elif st == "XCWT":
                    c["xcwt"] = struct.unpack_from("<I", sd)[0]
            if c["xclc"] is not None:
                cells.append(c)
        i += 24 + size


walk(0, len(data), None)
ws = next(w for w in worlds.values() if w["edid"].lower() == want)
print(f"WRLD {ws['edid']} {ws['fid']:08X} DNAM(land, water)={ws.get('dnam')} NAM2 water={ws.get('water', 0):08X}")
wet = [c for c in cells if c["flags"] & 0x02]
own = [c for c in wet if c["xclw"] is not None and c["xclw"] < 2147483600.0]
print(f"exterior cells {len(cells)}, HasWater {len(wet)}, own XCLW {len(own)}, XCWT override {sum(c['xcwt'] is not None for c in wet)}")
hist = collections.Counter(round(c["xclw"]) for c in own)
print("own XCLW heights (top 12):", hist.most_common(12))
print("water forms (XCWT, top 8):", collections.Counter(f"{c['xcwt']:08X}" for c in wet if c["xcwt"] is not None).most_common(8))
