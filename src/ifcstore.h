//
// Copyright (c) 2026 DVV
// Revision: 0.13
// SPDX-License-Identifier: MPL-2.0
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Source-backed IFC record index. All offsets are into the RAM-resident source.
//

#ifndef IFCSTORE_H
#define IFCSTORE_H

#include <stddef.h>
#include <stdint.h>

#define IFC_SRC_PAD 256
#define IFC_MAX_CHUNKS 4096
#define IFC_NO_GUID UINT32_MAX

enum { IFC_REC_MALFORMED = 1, IFC_REC_ROOT = 2 };

/* A record is exactly [start, start + length), including its final semicolon.
 * guid_delta points at the first character inside a valid 22-byte GlobalId.
 * Source must stay live while any record or GlobalId is accessed. */
typedef struct {
    uint64_t start;
    uint32_t length;
    uint32_t id;
    uint32_t guid_delta;
    uint32_t flags;
} ifc_record;
_Static_assert(sizeof(ifc_record) == 24, "record index size");

typedef struct {
    size_t start, end, exit_pos;
    ifc_record *records;
    size_t count, capacity;
    uint64_t first_record;
    uint64_t malformed, stray, huge_ids, roots, guids;
    size_t first_error;
    int overrun, merged;
    double seconds;
} __attribute__((aligned(128))) ifc_chunk;

typedef struct {
    uint8_t *src;
    size_t src_len, data_start, data_end;
    char schema[64];
    int schema_bit, fast_scan;
    ifc_chunk *chunks;
    int n_chunks, merges;
    uint64_t n_records, malformed, stray, huge_ids, roots, guids;
    uint32_t *id_slots; /* dense: record number + 1; zero means absent */
    uint64_t *sparse_slots; /* sparse: high 32 bits STEP ID, low 32 bits record number + 1 */
    size_t n_id_slots;
    int sparse_ids;
    uint64_t dup_ids, out_of_range_ids, max_id;
    double t_load, t_split, t_parse, t_repair, t_index;
} ifc_store;

typedef struct {
    int threads, chunks_per_thread;
    size_t min_chunk;
    int no_hugepages, scalar_scan;
} ifc_options;

int ifc_default_threads(const char *path, int limit);
ifc_store *ifc_open(const char *path, const ifc_options *opt);
void ifc_close(ifc_store *s);
const ifc_record *ifc_by_id(const ifc_store *s, uint64_t id);
const ifc_record *ifc_record_at(const ifc_store *s, uint64_t n);
int ifc_is_root_type(const uint8_t *name, size_t n, int schema_bit);

/* ID lookup returns an ordinal plus one so zero can mean absent. */
static inline uint32_t ifc_index_for_id(const ifc_store *s, uint64_t id)
{
    if (!id || id > UINT32_MAX) return 0;
    if (s->sparse_ids) {
        size_t pos = (size_t)((uint32_t)id * 2654435761u) & (s->n_id_slots - 1);
        for (;;) {
            uint64_t entry = s->sparse_slots[pos];
            if (!entry) return 0;
            if ((uint32_t)(entry >> 32) == id) return (uint32_t)entry;
            pos = (pos + 1) & (s->n_id_slots - 1);
        }
    }
    return id < s->n_id_slots ? s->id_slots[id] : 0;
}

static inline const uint8_t *ifc_record_text(const ifc_store *s, const ifc_record *r)
{ return s->src + r->start; }
static inline const uint8_t *ifc_record_guid(const ifc_store *s, const ifc_record *r)
{ return r->guid_delta == IFC_NO_GUID ? NULL : s->src + r->start + r->guid_delta; }

#endif
