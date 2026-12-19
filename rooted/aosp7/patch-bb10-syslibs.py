#!/usr/bin/env python3
"""Copy BB10 Passport C/runtime shared libraries into out_dir and strip unused
DT_NEEDED entries (such as libcpp-ne.so.4) so Dinkumware C++ does not collide
with GNU libstdc++.so.6 inside QNX's flat ELF symbol namespace.
"""
import os
import struct
import sys


def remove_needed(src: str, dst: str, target_names: set[str]) -> None:
    data = bytearray(open(src, "rb").read())
    e_phoff = struct.unpack_from("<I", data, 28)[0]
    e_phentsize = struct.unpack_from("<H", data, 42)[0]
    e_phnum = struct.unpack_from("<H", data, 44)[0]

    loads = []
    dyn_off = 0
    dyn_sz = 0
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_offset, p_vaddr, _, p_filesz, _, _, _ = struct.unpack_from(
            "<IIIIIIII", data, off
        )
        if p_type == 1:  # PT_LOAD
            loads.append((p_vaddr, p_vaddr + p_filesz, p_offset))
        elif p_type == 2:  # PT_DYNAMIC
            dyn_off, dyn_sz = p_offset, p_filesz

    def v2f(va: int) -> int:
        for s, e, fo in loads:
            if s <= va < e:
                return fo + (va - s)
        raise RuntimeError(f"Unmapped dynamic vaddr 0x{va:x} in {src}")

    entries = []
    strtab_va = None
    for off in range(dyn_off, dyn_off + dyn_sz, 8):
        tag, val = struct.unpack_from("<iI", data, off)
        entries.append((tag, val))
        if tag == 5:  # DT_STRTAB
            strtab_va = val
        if tag == 0:
            break

    if strtab_va is None:
        raise RuntimeError(f"Missing DT_STRTAB in {src}")
    strtab_off = v2f(strtab_va)

    def get_str(idx: int) -> str:
        end = data.index(0, strtab_off + idx)
        return data[strtab_off + idx : end].decode("ascii", errors="replace")

    new_entries = [
        (t, v) for (t, v) in entries if not (t == 1 and get_str(v) in target_names)
    ]
    while len(new_entries) < len(entries):
        new_entries.append((0, 0))
    for i, (t, v) in enumerate(new_entries):
        struct.pack_into("<iI", data, dyn_off + i * 8, t, v)

    os.makedirs(os.path.dirname(dst), exist_ok=True)
    with open(dst, "wb") as f:
        f.write(data)
    os.chmod(dst, 0o755)


def main() -> int:
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <inspect_dir> <out_lib_dir>", file=sys.stderr)
        return 2
    inspect_dir, out_lib_dir = sys.argv[1], sys.argv[2]
    for name in ("libbionic.so", "libz.so", "libm_android.so"):
        src = os.path.join(inspect_dir, name)
        if not os.path.exists(src):
            print(f"ERROR: Missing {src}", file=sys.stderr)
            return 1
        dst = os.path.join(out_lib_dir, name)
        remove_needed(src, dst, {"libcpp-ne.so.4"})
        print(f"Prepared {dst} (stripped libcpp-ne.so.4)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
