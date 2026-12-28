#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Дерево файлов — в текст: тип, права, владелец, размер, sha256 содержимого, путь (и цель ссылки).

Так сравнивают каталог сборки с тем, что получилось в образе (после обратной распаковки):
    python3 fstree.py КАТАЛОГ > fstree.txt
"""
import hashlib
import os
import stat
import sys


def walk(root):
    out = []
    for dirpath, dirnames, filenames in os.walk(root, followlinks=False):
        dirnames.sort()
        for name in sorted(dirnames + filenames):
            path = os.path.join(dirpath, name)
            rel = os.path.relpath(path, root)
            st = os.lstat(path)
            kind = stat.S_IFMT(st.st_mode)
            perm = stat.S_IMODE(st.st_mode)
            if kind == stat.S_IFLNK:
                out.append(f"L {perm:o} {st.st_uid} {st.st_gid} {rel} -> {os.readlink(path)}")
            elif kind == stat.S_IFDIR:
                out.append(f"D {perm:o} {st.st_uid} {st.st_gid} {rel}")
            elif kind == stat.S_IFREG:
                h = hashlib.sha256()
                with open(path, "rb") as f:
                    for chunk in iter(lambda: f.read(1 << 20), b""):
                        h.update(chunk)
                out.append(f"F {perm:o} {st.st_uid} {st.st_gid} {st.st_size} {h.hexdigest()} {rel}")
            else:
                out.append(f"? {kind:o} {perm:o} {st.st_uid} {st.st_gid} {rel}")
    return sorted(out)


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    for line in walk(sys.argv[1]):
        print(line)
