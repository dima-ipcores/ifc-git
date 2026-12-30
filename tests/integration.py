#!/usr/bin/env python3
# Copyright (c) 2026 DVV
# Revision: 0.13
# SPDX-License-Identifier: MPL-2.0
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

"""End-to-end local Git/LFS test for import, deltas, checkpoint, and merge."""
import json
from pathlib import Path
import subprocess
import tempfile

PACKAGE = Path(__file__).resolve().parents[1]
SCRIPT = PACKAGE / "ifc-git"
PARSER = PACKAGE / "build/ifcparse"
HEADER = "ISO-10303-21;\nHEADER;\nFILE_SCHEMA(('IFC4'));\nENDSEC;\nDATA;\n"
TAIL = "ENDSEC;\nEND-ISO-10303-21;\n"


def call(cwd, *args, expect=True):
    p = subprocess.run(args, cwd=cwd, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if expect and p.returncode:
        raise AssertionError(f"{args}: {p.stdout}\n{p.stderr}")
    return p


def model(path, names):
    records = [f"#{i}=IFCWALL('0{i:021d}',$,'{name}',$,$,$,$,$,$);\n"
               for i, name in enumerate(names, 1)]
    path.write_text(HEADER + "".join(records) + TAIL)


with tempfile.TemporaryDirectory(prefix="ifc-git-test-") as work:
    root = Path(work)
    call(root, "git", "init", "-q", "-b", "main")
    call(root, "git", "config", "user.name", "IFC test")
    call(root, "git", "config", "user.email", "ifc-test@example.invalid")
    base = root / "base.ifc"
    ours = root / "ours.ifc"
    theirs = root / "theirs.ifc"
    names = [f"Wall {i}" for i in range(1, 40)]
    model(base, names)
    old = base.read_bytes()
    call(root, str(SCRIPT), "import", "office", str(base), "--chunk-size", "1024")
    base.unlink()
    manifest = json.loads((root / "ifc-git-models/office/state.json").read_text())
    assert len(manifest["checkpoint"]["chunks"]) > 1
    chunk = manifest["checkpoint"]["chunks"][0]["path"]
    pointer = call(root, "git", "show", f"HEAD:{chunk}").stdout
    assert pointer.startswith("version https://git-lfs.github.com/spec/v1\n")
    initial = call(root, "git", "rev-parse", "HEAD").stdout.strip()
    modified = names.copy(); modified[0] = "Ours"
    model(ours, modified)
    call(root, str(SCRIPT), "save", "office", str(ours))
    ours.unlink()
    call(root, str(SCRIPT), "verify", "office")
    out = root / "opened.ifc"
    call(root, str(SCRIPT), "open", "office", str(out), "--revision", initial)
    assert out.read_bytes() == old
    out.unlink()
    state = json.loads((root / "ifc-git-models/office/state.json").read_text())
    assert len(state["deltas"]) == 1
    first_delta = state["deltas"][0]["parts"][0]
    assert call(root, "git", "show", f"HEAD:{first_delta}").stdout.startswith("#")
    call(root, str(SCRIPT), "checkpoint", "office", "--chunk-size", "1024")
    call(root, str(SCRIPT), "verify", "office")
    checkpoint_rev = call(root, "git", "rev-parse", "HEAD").stdout.strip()
    call(root, "git", "checkout", "-q", "-b", "side", initial)
    changed = names.copy(); changed[1] = "Theirs"
    model(theirs, changed)
    call(root, str(SCRIPT), "save", "office", str(theirs))
    theirs.unlink()
    call(root, "git", "checkout", "-q", "main")
    call(root, str(SCRIPT), "merge", "office", "side")
    call(root, str(SCRIPT), "verify", "office")
    final = root / "merged.ifc"
    call(root, str(SCRIPT), "open", "office", str(final))
    contents = final.read_text()
    assert "'Ours'" in contents and "'Theirs'" in contents
    parsed = call(root, str(PARSER), str(final), "--threads", "2").stdout
    assert "problems     0 malformed records, 0 stray statements, 0 duplicate ids, 0 unindexable ids" in parsed
    assert "threads      1," in call(root, str(PARSER), str(final)).stdout
    lexical = root / "lexical.ifc"
    lexical.write_text(HEADER +
                       "#1=IFCX('quoted; #999=IFCX(''escaped;''), end');\n"
                       "#2=IFCY(/* comment; #888=IFCX() */#1,'more; text');\n" + TAIL)
    auto_index = root / "auto.index"
    scalar_index = root / "scalar.index"
    auto_report = call(root, str(PARSER), str(lexical), "--threads", "4",
                       "--min-chunk", "1", "--dump-index", str(auto_index)).stdout
    scalar_report = call(root, str(PARSER), str(lexical), "--threads", "4",
                         "--min-chunk", "1", "--scalar", "--dump-index", str(scalar_index)).stdout
    assert "scanner      scalar" in scalar_report
    assert "problems     0 malformed records, 0 stray statements, 0 duplicate ids, 0 unindexable ids" in auto_report
    assert auto_index.read_bytes() == scalar_index.read_bytes()
    lexical.unlink(); auto_index.unlink(); scalar_index.unlink()
    assert len(call(root, "git", "rev-list", "--parents", "-n", "1", "HEAD").stdout.split()) == 3
    assert not call(root, "git", "status", "--porcelain", "--", "ifc-git-models").stdout.strip()
    call(root, str(SCRIPT), "verify", "office", "--revision", checkpoint_rev)
    final.unlink()
    before_conflict = call(root, "git", "rev-parse", "HEAD").stdout.strip()
    call(root, "git", "checkout", "-q", "-b", "conflict_side", checkpoint_rev)
    conflicting = modified.copy(); conflicting[1] = "Conflicting edit"
    model(theirs, conflicting)
    call(root, str(SCRIPT), "save", "office", str(theirs))
    theirs.unlink()
    call(root, "git", "checkout", "-q", "main")
    rejected = call(root, str(SCRIPT), "merge", "office", "conflict_side", expect=False)
    assert rejected.returncode and "conflict" in rejected.stderr.lower()
    assert call(root, "git", "rev-parse", "HEAD").stdout.strip() == before_conflict
    assert not (root / ".git/MERGE_HEAD").exists()
    print("IFC-GIT TESTS PASSED")
