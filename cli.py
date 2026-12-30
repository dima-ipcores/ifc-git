#!/usr/bin/env python3
# Copyright (c) 2026 DVV
# Revision: 0.1
# SPDX-License-Identifier: MPL-2.0
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

"""Git history of compact IFC deltas and Git LFS checkpoint chunks.

IFC replay uses Linux memfd files; only the final requested export is written to disk.
"""
import argparse
import contextlib
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import uuid

MODEL_ROOT = "ifc-git-models"
VERSION = "0.1"
ATTR = "ifc-git-models/*/checkpoint/*.lz4 filter=lfs diff=lfs merge=lfs -text"
CHUNK_SIZE = 256 * 1024 * 1024
PART_SIZE = 1024 * 1024
BUF = 1024 * 1024
TOOL_ROOT = Path(__file__).resolve().parent


class Error(Exception):
    pass


def run(args, *, data=None, fds=(), cwd=None, quiet=False):
    result = subprocess.run(args, input=data, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, pass_fds=fds, cwd=cwd)
    if result.returncode:
        detail = result.stderr.decode("utf-8", "replace").strip()
        raise Error(f"{' '.join(map(str, args[:3]))} failed: {detail}")
    if not quiet and result.stderr:
        sys.stderr.buffer.write(result.stderr)
    return result.stdout


def git(root, *args, data=None):
    return run(["git", "-C", str(root), *args], data=data, quiet=True)


def root_dir():
    return Path(git(Path.cwd(), "rev-parse", "--show-toplevel").decode().strip())


def model_dir(name):
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,79}", name) or name in (".", ".."):
        raise Error("model name must contain only letters, digits, dot, dash, or underscore")
    return f"{MODEL_ROOT}/{name}"


def sha(data):
    return hashlib.sha256(data).hexdigest()


def fd_path(fd):
    return f"/proc/self/fd/{fd}"


@contextlib.contextmanager
def memory_file(label, data=None):
    fd = os.memfd_create(label, 0)
    try:
        if data is not None:
            write_all(fd, data)
            os.lseek(fd, 0, os.SEEK_SET)
        yield fd
    finally:
        os.close(fd)


def write_all(fd, data):
    view = memoryview(data)
    while view:
        view = view[os.write(fd, view):]


def file_digest(fd):
    os.lseek(fd, 0, os.SEEK_SET)
    digest = hashlib.sha256()
    size = 0
    while chunk := os.read(fd, BUF):
        digest.update(chunk)
        size += len(chunk)
    os.lseek(fd, 0, os.SEEK_SET)
    return digest.hexdigest(), size


def check_digest(fd, expected_hash, expected_size, label):
    actual_hash, actual_size = file_digest(fd)
    if (actual_hash, actual_size) != (expected_hash, expected_size):
        raise Error(f"{label} checksum or size mismatch")


def read_ref(root, ref, path):
    if not re.fullmatch(r"[A-Za-z0-9_./^~{}-]+", ref) or ref.startswith("-"):
        raise Error("invalid Git revision")
    return git(root, "show", f"{ref}:{path}")


def read_state(root, name, ref=None):
    path = f"{model_dir(name)}/state.json"
    data = read_ref(root, ref, path) if ref else (root / path).read_bytes()
    state = json.loads(data)
    if state.get("format") != 1 or state.get("model") != name:
        raise Error("unsupported or mismatched IFC Git manifest")
    return state


def save_state(root, name, state):
    path = root / model_dir(name) / "state.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(state, indent=2, sort_keys=True) + "\n")


def lz4(data, decompress=False):
    command = ["lz4", "-q", "-c", "-d" if decompress else "-z"]
    return run(command, data=data, quiet=True)


def ensure_lfs(root):
    run(["git", "lfs", "version"], quiet=True)
    git(root, "lfs", "install", "--local")
    attr_path = root / ".gitattributes"
    existing = attr_path.read_text() if attr_path.exists() else ""
    if ATTR not in existing.splitlines():
        attr_path.write_text(existing.rstrip("\n") + ("\n" if existing else "") + ATTR + "\n")


def validate_source(path):
    report = run([str(TOOL_ROOT / "build/ifcparse"), str(path), "--threads", "16"],
                 quiet=True).decode("utf-8", "replace")
    match = re.search(r"^problems\s+(\d+) malformed records, (\d+) stray statements, "
                      r"(\d+) duplicate ids, (\d+) unindexable ids$", report, re.M)
    if not match or any(int(value) for value in match.groups()):
        raise Error("source IFC has malformed records, stray statements, or duplicate/out-of-range IDs")


def chunk_snapshot(root, name, fd, chunk_size):
    if chunk_size < 1024 or chunk_size > 1024 * 1024 * 1024:
        raise Error("chunk size must be between 1 KiB and 1 GiB")
    directory = root / model_dir(name) / "checkpoint"
    directory.mkdir(parents=True, exist_ok=True)
    os.lseek(fd, 0, os.SEEK_SET)
    chunks = []
    while raw := os.read(fd, chunk_size):
        compressed = lz4(raw)
        compressed_hash = sha(compressed)
        relative = f"{model_dir(name)}/checkpoint/{compressed_hash}.lz4"
        target = root / relative
        if target.exists() and sha(target.read_bytes()) != compressed_hash:
            raise Error(f"existing checkpoint chunk is corrupt: {target}")
        if not target.exists():
            target.write_bytes(compressed)
        chunks.append({"path": relative, "raw_sha256": sha(raw), "raw_size": len(raw),
                       "lz4_sha256": compressed_hash})
    digest, size = file_digest(fd)
    return {"chunks": chunks, "sha256": digest, "size": size}


def load_checkpoint(root, checkpoint, ref):
    fd = os.memfd_create("ifc-git-checkpoint", 0)
    try:
        for item in checkpoint["chunks"]:
            pointer = read_ref(root, ref, item["path"])
            if not pointer.startswith(b"version https://git-lfs.github.com/spec/v1\n"):
                raise Error(f"checkpoint is not a Git LFS pointer: {item['path']}")
            compressed = git(root, "lfs", "smudge", data=pointer)
            if sha(compressed) != item["lz4_sha256"]:
                raise Error(f"compressed chunk checksum mismatch: {item['path']}")
            raw = lz4(compressed, True)
            if sha(raw) != item["raw_sha256"] or len(raw) != item["raw_size"]:
                raise Error(f"checkpoint chunk checksum mismatch: {item['path']}")
            write_all(fd, raw)
        check_digest(fd, checkpoint["sha256"], checkpoint["size"], "checkpoint")
        return fd
    except BaseException:
        os.close(fd)
        raise


def diff(root, old_fd, new_path):
    return run([str(TOOL_ROOT / "build/ifcdiff2"), fd_path(old_fd), str(new_path)],
               fds=(old_fd,), quiet=True)


def apply(root, base_fd, delta):
    out = os.memfd_create("ifc-git-replay", 0)
    try:
        with memory_file("ifc-git-delta", delta) as patch_fd:
            run([str(TOOL_ROOT / "build/ifcpatch2"), fd_path(base_fd), fd_path(patch_fd),
                 "--output-fd", str(out)], fds=(base_fd, patch_fd, out), quiet=True)
        os.lseek(out, 0, os.SEEK_SET)
        return out
    except BaseException:
        os.close(out)
        raise


def materialize(root, state, ref):
    fd = load_checkpoint(root, state["checkpoint"], ref)
    try:
        for entry in state["deltas"]:
            delta = b"".join(read_ref(root, ref, p) for p in entry["parts"])
            if sha(delta) != entry["sha256"] or len(delta) != entry["size"]:
                raise Error("delta checksum or size mismatch")
            newer = apply(root, fd, delta)
            os.close(fd)
            fd = newer
            check_digest(fd, entry["result_sha256"], entry["result_size"], "delta result")
        check_digest(fd, state["head_sha256"], state["head_size"], "model")
        return fd
    except BaseException:
        os.close(fd)
        raise


def write_parts(root, name, delta):
    revision = uuid.uuid4().hex
    directory = root / model_dir(name) / "changes" / revision
    directory.mkdir(parents=True)
    parts = []
    for offset in range(0, len(delta), PART_SIZE):
        path = directory / f"part-{offset // PART_SIZE:06d}.ifcdiff2"
        path.write_bytes(delta[offset:offset + PART_SIZE])
        parts.append(path.relative_to(root).as_posix())
    return parts


def clean_model(root, name):
    if git(root, "status", "--porcelain", "--", model_dir(name)).strip():
        raise Error(f"{name} has uncommitted changes; save or restore those first")


def commit_model(root, name, message, include_attr=False):
    paths = [model_dir(name)]
    if include_attr:
        paths.append(".gitattributes")
    git(root, "add", "-A", "--", *paths)
    git(root, "commit", "--only", "-m", message, "--", *paths)


def import_model(root, name, source, chunk_size):
    directory = root / model_dir(name)
    if directory.exists():
        raise Error(f"model {name} already exists")
    source = source.resolve()
    validate_source(source)
    ensure_lfs(root)
    with source.open("rb") as input_file:
        with memory_file("ifc-git-import") as fd:
            while block := input_file.read(BUF):
                write_all(fd, block)
            checkpoint = chunk_snapshot(root, name, fd, chunk_size)
    state = {"format": 1, "model": name, "checkpoint": checkpoint, "deltas": [],
             "head_sha256": checkpoint["sha256"], "head_size": checkpoint["size"]}
    save_state(root, name, state)
    commit_model(root, name, f"IFC import {name}", include_attr=True)
    print(f"Imported {name}: {checkpoint['size']} bytes, {len(checkpoint['chunks'])} LFS chunks")


def add_delta(root, name, state, base_fd, new_path):
    delta = diff(root, base_fd, new_path)
    if not delta:
        raise Error("no IFC changes detected")
    result_fd = apply(root, base_fd, delta)
    try:
        # The diff algorithm intentionally ignores STEP renumbering and selected rounding.
        if diff(root, result_fd, new_path):
            raise Error("replayed delta does not compare equal to imported IFC")
        result_hash, result_size = file_digest(result_fd)
        parts = write_parts(root, name, delta)
        state["deltas"].append({"parts": parts, "sha256": sha(delta),
                                "size": len(delta), "result_sha256": result_hash,
                                "result_size": result_size})
        state["head_sha256"] = result_hash
        state["head_size"] = result_size
        save_state(root, name, state)
        return len(delta), len(parts)
    finally:
        os.close(result_fd)


def save_model(root, name, source):
    clean_model(root, name)
    state = read_state(root, name)
    base_fd = materialize(root, state, "HEAD")
    try:
        size, parts = add_delta(root, name, state, base_fd, source.resolve())
    finally:
        os.close(base_fd)
    commit_model(root, name, f"IFC save {name}")
    print(f"Saved {name}: {size} delta bytes in {parts} Git parts")


def export_fd(fd, output):
    output = output.resolve()
    if output.exists():
        raise Error(f"output already exists: {output}")
    tmp = output.with_name(output.name + ".tmp." + uuid.uuid4().hex)
    try:
        os.lseek(fd, 0, os.SEEK_SET)
        with tmp.open("xb") as stream:
            while block := os.read(fd, BUF):
                stream.write(block)
            stream.flush()
            os.fsync(stream.fileno())
        os.link(tmp, output)
    finally:
        tmp.unlink(missing_ok=True)


def open_model(root, name, ref, output=None):
    state = read_state(root, name, ref)
    fd = materialize(root, state, ref)
    try:
        if output:
            export_fd(fd, output)
            print(f"Opened {name}@{ref} to {output}: {state['head_size']} bytes")
        else:
            print(f"Verified {name}@{ref}: {state['head_size']} bytes, {len(state['deltas'])} deltas")
    finally:
        os.close(fd)


def checkpoint_model(root, name, chunk_size):
    clean_model(root, name)
    state = read_state(root, name)
    fd = materialize(root, state, "HEAD")
    try:
        old = state["checkpoint"]
        current = chunk_snapshot(root, name, fd, chunk_size)
        if current["sha256"] != state["head_sha256"]:
            raise Error("checkpoint changed model bytes")
    finally:
        os.close(fd)
    state["checkpoint"] = current
    state["deltas"] = []
    keep = {x["path"] for x in current["chunks"]}
    for item in old["chunks"]:
        if item["path"] not in keep:
            (root / item["path"]).unlink()
    changes = root / model_dir(name) / "changes"
    if changes.exists():
        for path in changes.rglob("*"):
            if path.is_file():
                path.unlink()
    save_state(root, name, state)
    commit_model(root, name, f"IFC checkpoint {name}")
    print(f"Checkpointed {name}: {len(current['chunks'])} LFS chunks")


def merge_model(root, name, theirs):
    if git(root, "status", "--porcelain").strip():
        raise Error("branch merge requires a clean working tree and index")
    base_ref = git(root, "merge-base", "HEAD", theirs).decode().strip()
    if base_ref == git(root, "rev-parse", theirs).decode().strip():
        raise Error("the requested branch is already an ancestor of HEAD")
    state_base = read_state(root, name, base_ref)
    state_ours = read_state(root, name, "HEAD")
    state_theirs = read_state(root, name, theirs)
    with contextlib.ExitStack() as stack:
        fds = []
        for state, ref in ((state_base, base_ref), (state_ours, "HEAD"), (state_theirs, theirs)):
            fd = materialize(root, state, ref)
            stack.callback(os.close, fd)
            fds.append(fd)
        merged_fd = os.memfd_create("ifc-git-merged", 0)
        stack.callback(os.close, merged_fd)
        # ifcmerge2 launches nested ifcdiff2 processes; all can read our memfds
        # through this process's stable /proc path while the merge call runs.
        run([str(TOOL_ROOT / "build/ifcmerge2"),
             *(f"/proc/{os.getpid()}/fd/{fd}" for fd in fds),
             "--output-fd", str(merged_fd)], fds=(*fds, merged_fd), quiet=True)
        result = subprocess.run(["git", "-C", str(root), "merge", "--no-commit", "--no-ff", theirs],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            conflicts = git(root, "diff", "--name-only", "--diff-filter=U").decode().splitlines()
            others = [p for p in conflicts if not p.startswith(model_dir(name) + "/")]
            if others or (result.returncode and not conflicts):
                raise Error("Git merge has non-model conflicts: " + ", ".join(others))
            git(root, "restore", "--source=HEAD", "--staged", "--worktree", "--", model_dir(name))
            # Feed the merge result through the same checked delta path as save.
            merged_path = Path(f"/proc/{os.getpid()}/fd/{merged_fd}")
            if diff(root, fds[1], merged_path):
                add_delta(root, name, state_ours, fds[1], merged_path)
            git(root, "add", "-A", "--", model_dir(name))
            git(root, "commit", "-m", f"IFC merge {name} from {theirs}")
        except BaseException:
            git(root, "merge", "--abort")
            raise
    print(f"Merged {name} from {theirs}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", action="version", version=f"ifc-git {VERSION}")
    sub = parser.add_subparsers(dest="command", required=True)
    imp = sub.add_parser("import", help="create a model checkpoint in Git LFS")
    imp.add_argument("model"); imp.add_argument("source", type=Path)
    imp.add_argument("--chunk-size", type=int, default=CHUNK_SIZE, help=argparse.SUPPRESS)
    save = sub.add_parser("save", help="commit a compact delta for a new IFC version")
    save.add_argument("model"); save.add_argument("source", type=Path)
    opened = sub.add_parser("open", help="reconstruct a model version")
    opened.add_argument("model"); opened.add_argument("output", type=Path)
    opened.add_argument("--revision", default="HEAD")
    verify = sub.add_parser("verify", help="check checkpoint, deltas, and replay hashes")
    verify.add_argument("model"); verify.add_argument("--revision", default="HEAD")
    point = sub.add_parser("checkpoint", help="start a new LFS checkpoint")
    point.add_argument("model"); point.add_argument("--chunk-size", type=int, default=CHUNK_SIZE,
                                                   help=argparse.SUPPRESS)
    merged = sub.add_parser("merge", help="three-way merge a model branch")
    merged.add_argument("model"); merged.add_argument("theirs")
    args = parser.parse_args()
    try:
        root = root_dir()
        model_dir(args.model)
        if args.command == "import":
            import_model(root, args.model, args.source, args.chunk_size)
        elif args.command == "save":
            save_model(root, args.model, args.source)
        elif args.command == "open":
            open_model(root, args.model, args.revision, args.output)
        elif args.command == "verify":
            open_model(root, args.model, args.revision)
        elif args.command == "checkpoint":
            checkpoint_model(root, args.model, args.chunk_size)
        elif args.command == "merge":
            merge_model(root, args.model, args.theirs)
    except (Error, OSError, ValueError, KeyError, json.JSONDecodeError) as exc:
        parser.exit(1, f"ifc-git: {exc}\n")


if __name__ == "__main__":
    main()
