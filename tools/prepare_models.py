#!/usr/bin/env python3
# Copyright (c) 2026 DVV
# Revision: 0.12
# SPDX-License-Identifier: MPL-2.0
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

"""Fetch the NordicLCA architectural IFC test models outside source control."""

import argparse
import hashlib
import os
from pathlib import Path
import shutil
import sys
import urllib.request
import uuid
import zipfile

ARCHIVE_URL = "https://www.nordicsustainableconstruction.com/Media/638593249820446520/ARCH.zip"
MEMBER_PREFIX = "ARCH/IFC/"

# SHA-256 and byte count of the 16 publisher IFCs used by the project.
MODELS = {
    "ARK_NordicLCA_Housing_Concrete_As-Built_Revit.ifc": ("0b501ab5222724ebab7cad7b94ea132c07dc517588f946f77e51b6f43ec6a883", 80459189),
    "ARK_NordicLCA_Housing_Concrete_BuildingPermit_Revit.ifc": ("6a54e82f12f5101d1c46bf83257116c7151e52b76a680652d33f9982c63bab57", 80243925),
    "ARK_NordicLCA_Housing_Terrain-Concrete_BuildingPermit_Revit.ifc": ("c3946ee408ae0d598c44581f2b3e3c9d963d9611fb10dd141a411c1138073be6", 10929484),
    "ARK_NordicLCA_Housing_Terrain-Timber_As-built_Archicad.ifc": ("157c9b27efe7f7643643f89e0dfe5f8fcd6922fe407acc930d234aec4f512998", 10828921),
    "ARK_NordicLCA_Housing_Terrain-Timber_BuildingPermit_Revit.ifc": ("813a4d2a2aefcf927c47b1ccb09fe206e93982f0652ae398fc0d2a17fa5c6b4e", 10964381),
    "ARK_NordicLCA_Housing_Timber_As-Built_Revit.ifc": ("95d4eb0b5aa8073cd574e28235841a9ca187b330d4cb2b386071ad521e90364b", 85026512),
    "ARK_NordicLCA_Housing_Timber_As-built_Archicad.ifc": ("4ee7ebc8a960ffb930349d14fb6c47fa912000781b469e45d17618ecbb31732d", 11469393),
    "ARK_NordicLCA_Housing_Timber_BuildingPermit_Revit.ifc": ("9f107414642bc57b4403e58ec53f4a289ce8a955a7acba35a047ec15ef9e33ef", 84834807),
    "ARK_NordicLCA_Office_Concrete_As-Built_Revit.ifc": ("b2f530eba8b4424c4542b98e9a2c7bbcc726367f21b2740f3074e4a6ce917382", 83761311),
    "ARK_NordicLCA_Office_Concrete_BuildingPermit_Archicad.ifc": ("fc55a20495e3298b3d88840eabc61b6cc1b6bc35af5fd236d2527ac15523b1c7", 38996920),
    "ARK_NordicLCA_Office_Concrete_BuildingPermit_Revit.ifc": ("bc3bd3366a3c413ce74840300a590f59102b740118ef37898e906253b6b7c08d", 82294444),
    "ARK_NordicLCA_Office_Terrain_Concrete_BuildingPermit_Archicad.ifc": ("525511ba8c6fab0df2c6eca302cffd85320da1806180c2d3d7eeb5d4ec37f5b1", 190787),
    "ARK_NordicLCA_Office_Terrain_Concrete_BuildingPermit_Revit.ifc": ("efe164b29316e5b8959152bb883cfbb70555ee9a787114b4a22d7c43ea72ea63", 2841182),
    "ARK_NordicLCA_Office_Terrain_Timber_BuildingPermit_Revit.ifc": ("4defb5d158fcbd6dc3098c423c153e6fc2778796bda1cf5c4fe33c86199ff39b", 2033808),
    "ARK_NordicLCA_Office_Timber_As-Built_Revit.ifc": ("f99b62ccadd9d625c64c4b68f89eda544ea8cac5986970d0a21473d9fcb3fd76", 81357305),
    "ARK_NordicLCA_Office_Timber_BuildingPermit_Revit.ifc": ("df2abffbce24e40af83c7fecaccd6ccf0e8c18aa0e9ab1c4f635b25d1fcb02f5", 80494660),
}


def digest(path):
    value = hashlib.sha256()
    with path.open("rb") as stream:
        while block := stream.read(1024 * 1024):
            value.update(block)
    return value.hexdigest()


def download(url, archive):
    partial = archive.with_name(archive.name + ".part")
    offset = partial.stat().st_size if partial.exists() else 0
    headers = {"User-Agent": "ifc-git/0.12"}
    if offset:
        headers["Range"] = f"bytes={offset}-"
    request = urllib.request.Request(url, headers=headers)
    print(f"Fetching {url}", flush=True)
    with urllib.request.urlopen(request, timeout=60) as response:
        if offset and response.status != 206:
            raise RuntimeError("publisher did not honor the resume range; remove " + str(partial))
        with partial.open("ab" if offset else "wb") as target:
            shutil.copyfileobj(response, target, length=1024 * 1024)
    if not zipfile.is_zipfile(partial):
        raise RuntimeError("download is not a complete ZIP archive: " + str(partial))
    os.replace(partial, archive)


def extract(archive, destination, names):
    with zipfile.ZipFile(archive) as source:
        for name in names:
            expected_hash, expected_size = MODELS[name]
            member = MEMBER_PREFIX + name
            info = source.getinfo(member)
            if info.file_size != expected_size:
                raise RuntimeError(f"publisher model size changed: {member}")
            target = destination / name
            temporary = destination / ("." + name + "." + uuid.uuid4().hex + ".part")
            try:
                with source.open(info) as input_file, temporary.open("xb") as output_file:
                    shutil.copyfileobj(input_file, output_file, length=1024 * 1024)
                if digest(temporary) != expected_hash:
                    raise RuntimeError(f"publisher model checksum changed: {member}")
                os.link(temporary, target)  # refuse to overwrite a model added meanwhile
                print(f"Fetched {target}")
            finally:
                temporary.unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--models-dir", type=Path, default=Path("models"),
                        help="ignored directory for extracted IFCs (default: ./models)")
    parser.add_argument("--only", action="append", choices=sorted(MODELS),
                        help="fetch one named IFC; repeat to select a pair")
    parser.add_argument("--archive", type=Path,
                        help="use an existing ARCH.zip instead of downloading it")
    parser.add_argument("--offline", action="store_true",
                        help="verify existing models without a network download")
    args = parser.parse_args()
    destination = args.models_dir.resolve()
    destination.mkdir(parents=True, exist_ok=True)
    names = sorted(set(args.only or MODELS))
    missing = []
    for name in names:
        target = destination / name
        if not target.exists():
            missing.append(name)
        elif target.stat().st_size != MODELS[name][1] or digest(target) != MODELS[name][0]:
            parser.exit(1, f"prepare_models: existing file differs from publisher version: {target}\n")
    if not missing:
        print(f"Verified {len(names)} IFC model(s) in {destination}")
        return
    if args.offline:
        parser.exit(1, "prepare_models: models are missing and --offline was set\n")
    archive = args.archive.resolve() if args.archive else destination / "ARCH.zip"
    owned_archive = args.archive is None
    try:
        if not archive.exists():
            download(ARCHIVE_URL, archive)
        extract(archive, destination, missing)
        if owned_archive:
            archive.unlink()
    except (OSError, RuntimeError, KeyError, zipfile.BadZipFile) as exc:
        parser.exit(1, f"prepare_models: {exc}\n")
    print(f"Verified {len(names)} IFC model(s) in {destination}")


if __name__ == "__main__":
    main()
