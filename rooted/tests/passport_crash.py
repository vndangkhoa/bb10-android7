"""Read a QNX ARM core from stdin, retaining only address metadata for the host crash."""
import struct
import sys
from pathlib import Path


def read_exact(stream, size):
    data = stream.read(size)
    if len(data) != size:
        raise SystemExit("Missing or truncated core. Check the device's crash log.")
    return data


def notes(data):
    offset = 0
    while offset + 12 <= len(data):
        namesz, size, kind = struct.unpack_from("<III", data, offset)
        offset += 12
        name = data[offset:offset + namesz].rstrip(b"\0")
        offset += (namesz + 3) & ~3
        if name == b"QNX" and offset + size <= len(data):
            yield kind, data[offset:offset + size]
        offset += (size + 3) & ~3


def main(stream):
    header = read_exact(stream, 52)
    if header[:6] != b"\x7fELF\x01\x01" or struct.unpack_from("<HH", header, 16) != (4, 40):
        raise SystemExit("Expected a little-endian ELF32 ARM core.")
    phoff = struct.unpack_from("<I", header, 28)[0]
    stride, count = struct.unpack_from("<HH", header, 42)
    if not 52 <= phoff <= 1048576 or stride != 32:
        raise SystemExit("Unsupported program header layout.")
    read_exact(stream, phoff - 52)
    segments = list(struct.iter_unpack("<8I", read_exact(stream, stride * count)))
    cursor = phoff + stride * count
    # Match the linked binary's ELF header and build ID even with address randomization.
    with Path("dist/bb10-android7-host").open("rb") as host:
        prefix = read_exact(host, 384)
    registers = None
    thread = None
    host_base = None
    for kind, offset, addr, _, size, _, _, _ in sorted(segments, key=lambda s: s[1]):
        if kind not in (1, 4) or not size or offset < cursor:
            continue
        while cursor < offset:
            cursor += len(read_exact(stream, min(65536, offset - cursor)))
        data = read_exact(stream, min(size, 8388608 if kind == 4 else len(prefix)))
        cursor += len(data)
        if kind == 1 and data == prefix:
            host_base = addr
        if kind == 4:
            for tag, payload in notes(data):
                # QNT_CORE_STATUS and QNT_CORE_GREG, from QNX sys/elf_notes.h.
                if tag == 8 and len(payload) >= 52:
                    thread = struct.unpack_from("<II", payload)
                    if thread[1] == 1:
                        ip, sp, stack, tls, length = struct.unpack_from("<QQQQI", payload, 16)
                        print(f"pid={thread[0]} tid=1 ip={ip:#x} sp={sp:#x} stack={stack:#x} size={length}")
                        registers = (ip, sp, 0)
                if tag == 9 and thread and thread[1] == 1 and len(payload) >= 68:
                    sp, lr, ip = struct.unpack_from("<III", payload, 52)
                    registers = (ip, sp, lr)
    while stream.read(65536):
        pass
    if host_base is not None:
        print(f"Matched host build at {host_base:#x}")
    if registers is None:
        print("No main thread registers. Compare executable mappings with the logged fault IP.")
    for _, _, addr, _, _, length, flags, _ in (s for s in segments if s[0] == 1):
        end = addr + length
        hits = []
        for label, value in zip(("pc", "sp", "lr"), registers or ()):
            if addr <= value < end:
                hits.append(f"{label}={value:#x} (+{value - addr:#x})")
        if hits or flags & 1:
            perms = "".join(c if flags & bit else "-" for bit, c in [(4,"r"), (2,"w"), (1,"x")])
            print(f"{addr:#010x}-{end:#010x} {perms}", *hits)


if __name__ == "__main__":
    main(sys.stdin.buffer)
