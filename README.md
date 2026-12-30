<!--
Copyright (c) 2026 DVV
Revision: 0.13
SPDX-License-Identifier: MPL-2.0
This Source Code Form is subject to the terms of the Mozilla Public
License, v. 2.0. If a copy of the MPL was not distributed with this
file, You can obtain one at https://mozilla.org/MPL/2.0/.
-->

# IFC Git

Large IFC exports can contain millions of records, while an ordinary save can
renumber STEP records without changing the model. Keeping every export as a
full Git or Git LFS snapshot makes history costly to store, difficult to review,
and difficult to merge. IFC Git tracks record and reference changes instead:
it keeps compact deltas in Git, periodic compressed checkpoints in LFS, and
provides commands to reconstruct and merge model versions.

Revision **0.13**. Copyright (c) 2026 DVV. Licensed under the
[Mozilla Public License 2.0](LICENSE).

The `ifc-git` CLI runs inside a Git repository for model history and leaves
source IFC files intact. That repository stores its history under
`ifc-git-models/<name>/`. Keep the model repository separate from this public
source repository, `git@github.com:dima-ipcores/ifc-git.git`.

This repository contains the CLI, C parser, diff, patch and merge sources,
build rules, tests, and documentation. The checked-in `src/ifcroot_types.h`
contains the type lookup for IFC2X3, IFC4, and IFC4X3; regenerating it requires
separately supplied IFC EXPRESS schema files. With `IFC2X3_TC1.exp`, `IFC4.exp`,
and `IFC4X3_ADD2.exp` in one directory, run
`python3 tools/gen_root_types.py --schema-dir /path/to/schemas`.

The goal is to support any IFC version. Revision 0.13 accepts `FILE_SCHEMA`
values `IFC2X3`, `IFC4`, `IFC4X3`, and `IFC4X3_ADD2`, but end-to-end testing so
far covers only IFC4, using the NordicLCA models and synthetic stadium files.
Other schema values currently fail during GlobalId indexing.

## Prepare

Run `make check-prereqs` to check Linux `memfd` and `/proc`, Python 3.8+,
the C compiler with OpenMP, Git, Git LFS, and the `lz4` command. It reports
missing tools but does not install them. Then build the IFC tools with `make`;
`make test` runs the prerequisite check as well as the integration test.
Set your Git author name and email before committing. Import configures Git
LFS for the local repository and adds a narrow `.gitattributes` rule for
checkpoint chunks.

The public source repository does not contain the sample IFCs. Fetch the 16
architectural models into the ignored local `models/` directory:

```sh
make prepare-models
```

The script downloads the publisher's roughly 1.58 GB ARCH.zip, extracts only
the 16 IFC files (about 747 MB), checks their SHA-256 values, and removes the
downloaded archive on success. The [NordicLCA BIM4LCA publisher](https://www.nordicsustainableconstruction.com/knowledge/2024/august/bim4lca-files)
makes these models available under CC BY-SA 4.0; that data license is separate
from this project's MPL 2.0 code license.

Create a separate Git repository to try versioning a downloaded model:

```sh
ifc_git_source="$(pwd -P)"
mkdir ../ifc-git-demo
cd ../ifc-git-demo
git init
"$ifc_git_source/ifc-git" import office "$ifc_git_source/models/ARK_NordicLCA_Office_Concrete_BuildingPermit_Revit.ifc"
"$ifc_git_source/ifc-git" save office "$ifc_git_source/models/ARK_NordicLCA_Office_Concrete_As-Built_Revit.ifc"
"$ifc_git_source/ifc-git" verify office
"$ifc_git_source/ifc-git" open office /tmp/office-current.ifc
"$ifc_git_source/ifc-git" open office /tmp/office-old.ifc --revision HEAD~1
"$ifc_git_source/ifc-git" checkpoint office
```

`import`, `save`, and `checkpoint` each make a Git commit limited to that model
(and `.gitattributes` on import). `open` refuses to overwrite an existing file.
`verify` reconstructs the selected revision in RAM and checks every stored
chunk, delta, and result checksum. `checkpoint` replaces the active delta chain
with a new LFS snapshot; earlier checkpoints and deltas remain in Git history.

To combine divergent model branches, check out the destination branch and run:

```sh
"$ifc_git_source/ifc-git" merge office other-branch
```

This computes the Git merge base, reconstructs all three IFC versions, runs
`ifcmerge2`, then makes a normal two-parent Git merge commit. The working tree
and index must be clean. An IFC conflict is reported before Git changes the
branch. Conflicts in other tracked files also stop the merge.

Push the repository with `git push`; Git LFS uploads referenced checkpoint
chunks to a remote that supports LFS. Clones and historical opens require
access to those LFS objects.

## Storage and integrity

The `state.json` manifest records a format version, each checkpoint chunk's
compressed and uncompressed SHA-256, each delta part, and the hash and byte
length after every replay step. Checkpoints use independent LZ4 frames over
256 MiB uncompressed chunks by default. Delta parts are at most 1 MiB and are
stored as ordinary Git blobs. During replay, IFC materializations stay in RAM
backed Linux file descriptors until an explicit `open` export writes one to disk.

Import checks the source's record syntax and duplicate or out-of-range STEP
IDs. Delta application and merging check record links and conflicting IDs;
full EXPRESS attribute checks require a separate schema validator. The included
checks do not evaluate all geometry or WHERE rules.

`ifcdiff2` intentionally ignores pure STEP renumbering and rounds selected
geometry coordinates to the new file's declared precision. A version saved as
a delta therefore reconstructs the IFC that `ifcpatch2` materializes. It may
not reproduce the exporter's original bytes. `save` checks that the materialized
result compares equal to the imported source under the current diff rules.
An initial import or checkpoint preserves the exact bytes of that checkpoint.
The current workflow requires the same IFC schema on both sides of a save or
merge, and does not resolve every possible IFC semantic conflict.

Run `make test` for the C tools and local Git/LFS integration test. It generates
small fixtures and does not require the downloaded models.

The C parser, diff, patch, and merge utilities have also been exercised on the
synthetic 1.57 GB `stadium_1M.ifc` (20.4 million STEP records); the parser was
tested on the 4.99 GB `stadium_3M.ifc` (64.8 million records). The GB-scale
diff, patch, and merge checks used identical inputs or an empty delta, so they
do not establish performance for large changed models. Stadium benchmark files
are not distributed with this source repository; keep any generated or supplied
GB-scale IFCs in the ignored `generated/` directory.

## Server hardware and RAM

These measurements ran on a server with an AMD Ryzen Threadripper PRO 3995WX
(64 cores, 128 logical CPUs), plenty of RAM, and NVMe storage.

By default, the C tools choose at most one thread per 4 MiB of input and never
exceed OpenMP's available thread count. Diff is capped at 64 threads and merge
at 16.
Small IFCs therefore use fewer threads, and a server with fewer CPUs uses its
smaller OpenMP limit. Set `OMP_NUM_THREADS` to impose a lower limit on the CLI;
the direct C tools also accept `--threads N` to override their defaults.
On compatible x86-64 CPUs, the parser uses AVX2 and PCLMUL for record-end
scanning. It selects the scalar scanner on other CPUs; `ifcparse --scalar`
forces that path for comparison. The build does not require AVX2.

Reconstructed IFC versions are held in Linux `memfd` files. The C engine also
loads the complete uncompressed IFC source and its indexes into RAM; it does
not stream or write intermediate IFC versions to disk. For a model of size
`S` with `R` STEP records, a single parser needs roughly `S + I` bytes, where
`I` includes 24 bytes per record, the dense or sparse STEP ID table, and
overhead. On the current build, parsing the 4.993 GB, 64.8-million-record
synthetic stadium reported a 1.813 GB index and 6.804 GB peak memory.

`save` may hold both the base and reconstructed model in memory while the diff
and patch processes load their own sources and indexes. `merge` holds the base,
both branches, and the result. For initial capacity planning, allow about
`4S + 2I` for `save` and `6S + 2I` for `merge`, plus delta text, LZ4 chunk
buffers, and safety margin. For the stadium model, those estimates are about
24 GB and 34 GB before extra buffers; 30 GB and 40 GB are starting budgets,
respectively. They are not measured workflow peaks or enforced limits, and
large deltas may require more.

On this server, a local import of the 79 MiB Office Concrete Permit IFC took
0.88 s. Saving the 80 MiB As-Built IFC took 5.28 s and produced a 24.3 MB
delta in 24 Git parts. Replay verification took 1.15 s. These timings include
local Git commits and LFS filtering, but no network transfer.
