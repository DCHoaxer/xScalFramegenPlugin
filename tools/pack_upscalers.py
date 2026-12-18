"""Packs DLSSFrameGen files for xScal: <dir> <out> (XNXPACK1) or --pack2 <root> <out> <path>... (XNXPACK2).
Header: magic, count, reserved, 32-byte id; entries: path, offset, sizes, method, SHA-256; then data.
The id hashes every entry path, size and file hash, so it changes when a file does."""

import hashlib
import os
import struct
import sys
import zlib

MAGIC_PACK = b"XNXPACK1"
MAGIC_PACK2 = b"XNXPACK2"
METHOD_STORED = 0
METHOD_DEFLATE = 1


def collect(root):
    files = []
    for directory, _, names in os.walk(root):
        for name in names:
            path = os.path.join(directory, name)
            relative = os.path.relpath(path, root).replace(os.sep, "/")
            files.append((relative, path))
    files.sort()
    return files


def collect_listed(root, listed):
    files = []
    for name in listed:
        path = os.path.join(root, name)
        if os.path.isdir(path):
            prefix = name.replace(os.sep, "/").rstrip("/") + "/"
            files.extend((prefix + relative, full) for relative, full in collect(path))
        elif os.path.isfile(path):
            files.append((name.replace(os.sep, "/"), path))
        else:
            sys.exit(f"error: {path} does not exist")
    files.sort()
    return files


def main():
    if len(sys.argv) >= 5 and sys.argv[1] == "--pack2":
        root, output = sys.argv[2], sys.argv[3]
        magic, files = MAGIC_PACK2, collect_listed(root, sys.argv[4:])
    elif len(sys.argv) == 3:
        root, output = sys.argv[1], sys.argv[2]
        magic, files = MAGIC_PACK, collect(root)
    else:
        sys.exit("usage: pack_upscalers.py <upscalers directory> <output pack>\n"
                 "       pack_upscalers.py --pack2 <root> <output pack> <path>...")
    entries = []
    for relative, path in files:
        with open(path, "rb") as source:
            data = source.read()
        compressor = zlib.compressobj(9, zlib.DEFLATED, -15)
        packed = compressor.compress(data) + compressor.flush()
        method = METHOD_DEFLATE
        if len(packed) >= len(data):
            packed, method = data, METHOD_STORED
        entries.append((relative.encode("utf-8"), data, packed, method,
                        hashlib.sha256(data).digest()))
    if not entries:
        sys.exit(f"error: {root} contains no files")

    pack_id = hashlib.sha256()
    for path, data, _, _, digest in entries:
        pack_id.update(struct.pack("<I", len(path)) + path)
        pack_id.update(struct.pack("<Q", len(data)) + digest)

    index_size = sum(4 + len(path) + 8 * 3 + 4 + 32 for path, *_ in entries)
    offset = len(magic) + 8 + 32 + index_size
    index = bytearray()
    for path, data, packed, method, digest in entries:
        index += struct.pack("<I", len(path)) + path
        index += struct.pack("<QQQI", offset, len(packed), len(data), method) + digest
        offset += len(packed)

    temporary = output + ".tmp"
    with open(temporary, "wb") as pack:
        pack.write(magic + struct.pack("<II", len(entries), 0) + pack_id.digest())
        pack.write(index)
        for _, _, packed, _, _ in entries:
            pack.write(packed)
    os.replace(temporary, output)
    unpacked = sum(len(data) for _, data, *_ in entries)
    print(f"Packed {len(entries)} files, {unpacked} bytes into "
          f"{os.path.getsize(output)} bytes: {output}")


if __name__ == "__main__":
    main()
