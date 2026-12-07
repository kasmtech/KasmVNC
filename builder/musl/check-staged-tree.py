#!/usr/bin/env python3
"""Reject staged trees with entries that are unsafe to sign into an APK.

Allowed: root-owned directories (0755), regular files (0644 or 0755), and
relative symlinks that never climb above the tree root. That keeps every link
inside the staged tree while signing, so none can reach the signing container's
own files. After installation the host's filesystem decides where a link ends
up: its target may be any host path, and need not be in the package.
"""
import os
import stat
import sys

MAX_SYMLINKS = 40  # Linux's limit for one lookup


def resolves_inside(root, link):
    """Follow link as the kernel would, but reject any `..` above the tree root.

    On the installed host `..` stops at /, but in the signing container it climbs
    out of the tree. A target that climbs out and comes back in through the tree's
    own name (`../../../root/x`) therefore resolves to different files in the two
    places, and passes a realpath check during staging.
    """
    parts = os.path.relpath(link, root).split(os.sep)[:-1]
    pending = os.readlink(link).split('/')
    followed = 1  # the link itself counts toward the limit
    while pending:
        name = pending.pop(0)
        if name in ('', '.'):
            continue
        if name == '..':
            if not parts:
                return False
            parts.pop()
            continue
        parts.append(name)
        path = os.path.join(root, *parts)
        if os.path.islink(path):
            target = os.readlink(path)
            followed += 1
            if followed > MAX_SYMLINKS or os.path.isabs(target):
                return False
            parts.pop()
            pending = target.split('/') + pending
    return True


def entries(root):
    yield root
    for directory, dirs, files in os.walk(root):
        for name in dirs + files:
            yield os.path.join(directory, name)


def check(tree):
    if os.path.islink(tree) or not os.path.isdir(tree):
        raise RuntimeError('Staged tree is not a directory: ' + tree)
    root = os.path.realpath(tree)
    for path in entries(root):
        info = os.lstat(path)
        mode = stat.S_IMODE(info.st_mode)
        if stat.S_ISLNK(info.st_mode):
            safe = not os.path.isabs(os.readlink(path)) and resolves_inside(root, path)
        elif stat.S_ISDIR(info.st_mode):
            safe = mode == 0o755
        elif stat.S_ISREG(info.st_mode):
            safe = mode in (0o644, 0o755)
        else:
            safe = False
        if not safe or info.st_uid or info.st_gid:
            raise RuntimeError('Unsafe staged entry: ' + os.path.relpath(path, root))


if __name__ == '__main__':
    for tree in sys.argv[1:]:
        check(tree)
