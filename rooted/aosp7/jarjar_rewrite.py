#!/usr/bin/env python3
"""Minimal jarjar-compatible JVM .class constant-pool & path rewriter."""

import os
import re
import shutil
import struct
import sys


def compile_rules(rules_path):
    """Parse jarjar-rules.txt lines (`rule <src>.** <dst>`) into compiled regex pairs."""
    slash_rules = []
    dot_rules = []
    with open(rules_path, "r") as f:
        for raw in f:
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            parts = line.split()
            if len(parts) != 3 or parts[0] != "rule":
                raise ValueError(f"Unsupported jarjar rule: {raw!r}")
            src_pat, dst_pat = parts[1], parts[2]
            if not src_pat.endswith(".**"):
                raise ValueError(f"Only .** prefix rules supported: {src_pat!r}")
            src_pkg = src_pat[:-3]
            if dst_pat.endswith(".@0"):
                dst_pkg = dst_pat[:-3] + "." + src_pkg
            elif dst_pat.endswith(".@1"):
                dst_pkg = dst_pat[:-3]
            else:
                raise ValueError(f"Unsupported jarjar dst pattern: {dst_pat!r}")

            src_slash = src_pkg.replace(".", "/")
            dst_slash = dst_pkg.replace(".", "/")
            # Match at string start, after ^/, after descriptor 'L', or non-identifier char.
            slash_re = re.compile(
                r"(?:(?<=^)|(?<=^/)|(?<=L)|(?<=[^A-Za-z0-9_$/]))"
                + re.escape(src_slash)
                + r"(?=/|$)"
            )
            dot_re = re.compile(
                r"(?:(?<=^)|(?<=[^A-Za-z0-9_$.]))"
                + re.escape(src_pkg)
                + r"(?=\.|$)"
            )
            slash_rules.append((slash_re, dst_slash, src_slash))
            dot_rules.append((dot_re, dst_pkg))
    return slash_rules, dot_rules


def rewrite_utf8(text, slash_rules, dot_rules):
    # Prevent chaining multiple rules on an already rewritten string by checking single match.
    for regex, dst_slash, _ in slash_rules:
        if regex.search(text):
            text = regex.sub(dst_slash, text)
    for regex, dst_pkg in dot_rules:
        if regex.search(text):
            text = regex.sub(dst_pkg, text)
    return text


def rewrite_class_bytes(data, slash_rules, dot_rules):
    if data[:4] != b"\xCA\xFE\xBA\xBE":
        return data
    pos = 8
    (cp_count,) = struct.unpack_from(">H", data, pos)
    pos += 2

    out = bytearray(data[:10])
    i = 1
    while i < cp_count:
        tag = data[pos]
        pos += 1
        out.append(tag)
        if tag == 1:  # CONSTANT_Utf8
            (length,) = struct.unpack_from(">H", data, pos)
            pos += 2
            raw_bytes = data[pos : pos + length]
            pos += length
            try:
                text = raw_bytes.decode("utf-8")
                new_text = rewrite_utf8(text, slash_rules, dot_rules)
                new_bytes = new_text.encode("utf-8")
            except UnicodeDecodeError:
                new_bytes = raw_bytes
            out.extend(struct.pack(">H", len(new_bytes)))
            out.extend(new_bytes)
            i += 1
        elif tag in (3, 4):  # Integer, Float
            out.extend(data[pos : pos + 4])
            pos += 4
            i += 1
        elif tag in (5, 6):  # Long, Double (occupies 2 CP entries)
            out.extend(data[pos : pos + 8])
            pos += 8
            i += 2
        elif tag in (7, 8, 16):  # Class, String, MethodType
            out.extend(data[pos : pos + 2])
            pos += 2
            i += 1
        elif tag in (9, 10, 11, 12, 18):  # Fieldref, Methodref, InterfaceMethodref, NameAndType, InvokeDynamic
            out.extend(data[pos : pos + 4])
            pos += 4
            i += 1
        elif tag == 15:  # MethodHandle
            out.extend(data[pos : pos + 3])
            pos += 3
            i += 1
        else:
            raise ValueError(f"Unknown constant pool tag {tag} at offset {pos - 1}")

    out.extend(data[pos:])
    return bytes(out)


def rewrite_tree(src_dir, dst_dir, rules_path):
    slash_rules, dot_rules = compile_rules(rules_path)
    if os.path.exists(dst_dir):
        shutil.rmtree(dst_dir)
    os.makedirs(dst_dir, exist_ok=True)

    count = 0
    for root, _, files in os.walk(src_dir):
        rel_root = os.path.relpath(root, src_dir)
        for fn in files:
            src_path = os.path.join(root, fn)
            rel_path = fn if rel_root == "." else os.path.join(rel_root, fn)
            rel_posix = rel_path.replace(os.sep, "/")
            new_rel = rel_posix
            for regex, dst_slash, _ in slash_rules:
                if regex.search(new_rel):
                    new_rel = regex.sub(dst_slash, new_rel)
            dst_path = os.path.join(dst_dir, new_rel.replace("/", os.sep))
            os.makedirs(os.path.dirname(dst_path), exist_ok=True)
            if fn.endswith(".class"):
                with open(src_path, "rb") as f:
                    data = f.read()
                rewritten = rewrite_class_bytes(data, slash_rules, dot_rules)
                with open(dst_path, "wb") as f:
                    f.write(rewritten)
            else:
                shutil.copy2(src_path, dst_path)
            count += 1
    return count


if __name__ == "__main__":
    if len(sys.argv) != 4:
        print(f"Usage: {sys.argv[0]} <src_classes_dir> <dst_classes_dir> <jarjar-rules.txt>", file=sys.stderr)
        sys.exit(1)
    n = rewrite_tree(sys.argv[1], sys.argv[2], sys.argv[3])
    print(f"Rewrote {n} files -> {sys.argv[2]}")
