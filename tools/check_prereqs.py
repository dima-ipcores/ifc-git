#!/usr/bin/env python3
# Copyright (c) 2026 DVV
# Revision: 0.12
# SPDX-License-Identifier: MPL-2.0
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

"""Check the build and runtime tools required by IFC Git."""

import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


failures = 0


def result(label, error=None):
    global failures
    if error:
        failures += 1
        print(f"FAIL {label}: {error}")
    else:
        print(f"OK   {label}")


def command(label, args):
    try:
        completed = subprocess.run(args, capture_output=True, text=True)
    except OSError as exc:
        result(label, str(exc))
        return
    if completed.returncode:
        detail = completed.stderr.strip() or completed.stdout.strip()
        result(label, detail.splitlines()[-1] if detail else f"exit status {completed.returncode}")
    else:
        result(label)


if sys.version_info < (3, 8):
    result("Python 3.8+", f"found {sys.version.split()[0]}")
    sys.exit(1)
result("Python 3.8+")
if sys.platform != "linux":
    result("Linux memfd and /proc", f"unsupported platform {sys.platform}")
else:
    try:
        fd = os.memfd_create("ifc-git-prereq", 0)
        try:
            os.write(fd, b"IFC")
            if Path(f"/proc/self/fd/{fd}").read_bytes() != b"IFC":
                raise OSError("/proc/self/fd did not expose the memfd")
        finally:
            os.close(fd)
    except (AttributeError, OSError) as exc:
        result("Linux memfd and /proc", str(exc))
    else:
        result("Linux memfd and /proc")

try:
    compiler = shlex.split(os.environ.get("IFC_GIT_CHECK_CC", "cc"))
    flags = shlex.split(os.environ.get("IFC_GIT_CHECK_CFLAGS", "-std=gnu11 -fopenmp"))
    if not compiler:
        raise ValueError("empty compiler command")
    with tempfile.TemporaryDirectory(prefix="ifc-git-prereq-") as directory:
        output = str(Path(directory) / "openmp")
        source = "#include <omp.h>\nint main(void) { return omp_get_max_threads() < 1; }\n"
        built = subprocess.run([*compiler, *flags, "-x", "c", "-", "-o", output],
                               input=source, capture_output=True, text=True)
        if built.returncode:
            detail = built.stderr.strip() or built.stdout.strip()
            raise RuntimeError(detail.splitlines()[-1] if detail else "compilation failed")
        executed = subprocess.run([output], capture_output=True, text=True)
        if executed.returncode:
            raise RuntimeError("compiled OpenMP program failed to run")
except (OSError, RuntimeError, ValueError) as exc:
    result("C compiler with OpenMP", str(exc))
else:
    result("C compiler with OpenMP")

command("Git", ["git", "--version"])
command("Git LFS", ["git", "lfs", "version"])
command("lz4", ["lz4", "--version"])

if failures:
    print(f"{failures} prerequisite check(s) failed")
    sys.exit(1)
print("ALL PREREQUISITES PASSED")
