<!--
Copyright (c) 2026 DVV
Revision: 0.12
SPDX-License-Identifier: MPL-2.0
This Source Code Form is subject to the terms of the Mozilla Public
License, v. 2.0. If a copy of the MPL was not distributed with this
file, You can obtain one at https://mozilla.org/MPL/2.0/.
-->

# IFC Git

This source repository is `git@github.com:dima-ipcores/ifc-git.git`. Keep model
history in separate Git repositories; this public repository contains code,
build rules, tests, and documentation, not model data.
Files in this component are revision 0.12, copyright (c) 2026 DVV, and
licensed under MPL 2.0. Keep the file headers and `LICENSE`.

Build and test with `make test`. The tests create their own small fixtures.
Run `make prepare-models` to fetch the optional NordicLCA samples into ignored
`models/`. Never commit model files to this public source repository.

Keep IFC replay intermediates in RAM. Store independent LZ4 checkpoint chunks
through Git LFS and compact delta parts in ordinary Git. Verify hashes during
replay, preserve source IFC files, and reject unsupported schema changes or
unresolved references. The output of a delta save is the IFC materialized by
`ifcpatch2`; it need not reproduce the exporter's original STEP numbering.
