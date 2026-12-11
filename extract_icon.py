"""Extract every RT_GROUP_ICON from a PE file back into a .ico file."""
import struct
import sys


def read_pe(path):
    data = open(path, "rb").read()
    if data[:2] != b"MZ":
        raise SystemExit("not a PE file")
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe:pe + 4] != b"PE\0\0":
        raise SystemExit("no PE signature")
    nsec = struct.unpack_from("<H", data, pe + 6)[0]
    optsz = struct.unpack_from("<H", data, pe + 20)[0]
    opt = pe + 24
    magic = struct.unpack_from("<H", data, opt)[0]
    ddoff = opt + (112 if magic == 0x20B else 96)
    res_rva, res_size = struct.unpack_from("<II", data, ddoff + 16)
    secs = []
    so = opt + optsz
    for i in range(nsec):
        base = so + i * 40
        vsize, vaddr, rawsize, rawptr = struct.unpack_from("<IIII", data, base + 8)
        secs.append((vaddr, max(vsize, rawsize), rawptr))
    return data, res_rva, res_size, secs


def rva_to_off(rva, secs):
    for vaddr, size, rawptr in secs:
        if vaddr <= rva < vaddr + size:
            return rawptr + (rva - vaddr)
    raise SystemExit("RVA 0x%x not mapped" % rva)


def walk_dir(data, base_off, secs, path, out):
    """Yield (type_id, name_id, lang_id, data_bytes) for every resource leaf."""
    rva = struct.unpack_from("<I", data, base_off + 16)[0] if False else None
    raise NotImplementedError


def main(path, out_path):
    data, res_rva, res_size, secs = read_pe(path)
    root = rva_to_off(res_rva, secs)

    def entries(off):
        named, ids = struct.unpack_from("<HH", data, off + 12)
        n = named + ids
        for i in range(n):
            name, target = struct.unpack_from("<II", data, off + 16 + i * 8)
            yield name, target

    groups = []          # list of (group_id, lang, bytes)
    icons = {}           # (icon_id, lang) -> bytes
    for name, target in entries(root):
        if not (target & 0x80000000):
            continue
        type_id = name & 0x7FFFFFFF
        type_off = root + (target & 0x7FFFFFFF)
        for name2, target2 in entries(type_off):
            if not (target2 & 0x80000000):
                continue
            name_id = name2 & 0x7FFFFFFF
            name_off = root + (target2 & 0x7FFFFFFF)
            for name3, target3 in entries(name_off):
                if target3 & 0x80000000:
                    continue
                lang_id = name3 & 0x7FFFFFFF
                doff = root + target3
                rva, size = struct.unpack_from("<II", data, doff)
                blob = data[rva_to_off(rva, secs):rva_to_off(rva, secs) + size]
                if type_id == 14:
                    groups.append((name_id, lang_id, blob))
                elif type_id == 3:
                    icons[(name_id, lang_id)] = blob

    print("%s: %d icon group(s), %d icon image(s)" % (path, len(groups), len(icons)))
    if not groups:
        raise SystemExit("no RT_GROUP_ICON")

    for gid, glang, blob in groups:
        reserved, rtype, count = struct.unpack_from("<HHH", blob, 0)
        print("  group id=%d lang=%d type=%d images=%d" % (gid, glang, rtype, count))
        imgs = []
        for i in range(count):
            w, h, cc, res, planes, bits, nbytes, iid = struct.unpack_from("<BBBBHHIH", blob, 6 + i * 14)
            # find the image in any language (prefer the group's language)
            raw = icons.get((iid, glang)) or icons.get((iid, 0)) or next(
                (v for (k, l), v in icons.items() if k == iid), None)
            if raw is None:
                print("    !! image %d missing" % iid)
                continue
            print("    %dx%d %dbpp %d bytes (id %d)" % (w or 256, h or 256, bits, len(raw), iid))
            imgs.append((w, h, cc, res, planes, bits, raw))
        if not imgs:
            continue
        header = struct.pack("<HHH", 0, 1, len(imgs))
        offset = 6 + 16 * len(imgs)
        body = b""
        dirs = b""
        for w, h, cc, res, planes, bits, raw in imgs:
            dirs += struct.pack("<BBBBHHII", w, h, cc, res, planes, bits, len(raw), offset)
            body += raw
            offset += len(raw)
        out = out_path if len(groups) == 1 else out_path.replace(".ico", "_%d.ico" % gid)
        open(out, "wb").write(header + dirs + body)
        print("  wrote %s (%d bytes)" % (out, 6 + 16 * len(imgs) + len(body)))


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
