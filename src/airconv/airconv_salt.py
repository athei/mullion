#!/usr/bin/env python3
"""Write airconv_salt.h, which defines AIRCONV_SALT: a hash of everything in
the source tree and in LLVM that decides the code airconv generates. The
caches' file names carry it beside AIRCONV_VERSION (src/winemetal/unix/cache.c,
ShaderCacheVersionTag in src/mullion/mullion_shader_cache.cpp), so a cache
that another airconv wrote is never read.

Usage: airconv_salt.py <output> <source root> <LLVM include directory>

From the source root it hashes every file under src/airconv (airconv's
sources, its Metal shaders and its build files), libs (the DXBC parser it
links) and include (the headers of the include paths it is compiled with).
Names starting with a dot are skipped. From LLVM it hashes
llvm/Config/llvm-config.h, which has the version, and
llvm/Support/VCSRevision.h, which has the commit of a build from git, as far
as they exist.

Each file enters with its path relative to the source root or to the LLVM
include directory, in a fixed order, so the same sources give the same salt
in any checkout. The output is rewritten only when the salt changes, so that
an unchanged salt rebuilds nothing.
"""

import hashlib
import os
import sys

SOURCE_DIRS = ("src/airconv", "libs", "include")
LLVM_FILES = ("llvm/Config/llvm-config.h", "llvm/Support/VCSRevision.h")


def tree_files(root, top):
    for dirpath, dirnames, filenames in os.walk(os.path.join(root, top)):
        dirnames[:] = [d for d in dirnames if not d.startswith(".") and d != "__pycache__"]
        for name in filenames:
            if not name.startswith("."):
                path = os.path.join(dirpath, name)
                yield os.path.relpath(path, root).replace(os.sep, "/"), path


def main():
    output, source_root, llvm_include = sys.argv[1:]
    files = []
    for top in SOURCE_DIRS:
        files.extend(("src:" + rel, path) for rel, path in tree_files(source_root, top))
    for rel in LLVM_FILES:
        path = os.path.join(llvm_include, rel)
        if os.path.isfile(path):
            files.append(("llvm:" + rel, path))
    digest = hashlib.sha256()
    for name, path in sorted(files):
        with open(path, "rb") as f:
            data = f.read()
        digest.update(b"%s\0%d\0" % (name.encode(), len(data)))
        digest.update(data)
    text = '#define AIRCONV_SALT "%s"\n' % digest.hexdigest()[:16]
    try:
        with open(output) as f:
            if f.read() == text:
                return
    except FileNotFoundError:
        pass
    with open(output, "w") as f:
        f.write(text)


if __name__ == "__main__":
    main()
