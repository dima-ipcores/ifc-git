//
// Copyright (c) 2026 DVV
// Revision: 0.13
// SPDX-License-Identifier: MPL-2.0
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Command-line probe for the RAM-resident source-backed IFC record index.
//

#include "ifcstore.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

static double peak_gb(void) {
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return (double)ru.ru_maxrss * 1024.0 / 1e9;
}
static int dump_index(const ifc_store *s, const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return 0; }
    setvbuf(f, NULL, _IOFBF, 1 << 20);
    for (int i = 0; i < s->n_chunks; i++) {
        const ifc_chunk *c = &s->chunks[i];
        for (size_t j = 0; j < c->count; j++) {
            const ifc_record *r = &c->records[j];
            fprintf(f, "%u\t%llu\t%u\t", r->id, (unsigned long long)r->start, r->length);
            const uint8_t *g = ifc_record_guid(s, r);
            if (g) fwrite(g, 1, 22, f); else fputc('-', f);
            fprintf(f, "\t%u\n", r->flags);
        }
    }
    int ok = !ferror(f);
    if (fclose(f)) ok = 0;
    if (!ok) perror(path);
    return ok;
}
int main(int argc, char **argv) {
    const char *path = NULL, *dump_path = NULL;
    int repeat = 1, do_lookup = 0;
    uint64_t lookup = 0;
    ifc_options opt = { .chunks_per_thread = 1 };
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--threads") && i + 1 < argc) opt.threads = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--chunks-per-thread") && i + 1 < argc) opt.chunks_per_thread = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--min-chunk") && i + 1 < argc) opt.min_chunk = (size_t)atoll(argv[++i]);
        else if (!strcmp(argv[i], "--repeat") && i + 1 < argc) repeat = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--dump-index") && i + 1 < argc) dump_path = argv[++i];
        else if (!strcmp(argv[i], "--lookup") && i + 1 < argc) {
            char *tail;
            lookup = strtoull(argv[++i], &tail, 10);
            if (*tail) { fprintf(stderr, "ifcparse: invalid STEP id\n"); return 2; }
            do_lookup = 1;
        }
        else if (!strcmp(argv[i], "--no-hugepages")) opt.no_hugepages = 1;
        else if (!strcmp(argv[i], "--hugepages")) opt.no_hugepages = 2;
        else if (!strcmp(argv[i], "--scalar")) opt.scalar_scan = 1;
        else if (argv[i][0] != '-' && !path) path = argv[i];
        else { fprintf(stderr, "usage: %s FILE [--threads N] [--chunks-per-thread K] [--min-chunk BYTES] [--repeat N] [--dump-index OUT] [--lookup ID] [--scalar]\n", argv[0]); return 2; }
    }
    if (!path || repeat < 1) { fprintf(stderr, "ifcparse: input file required\n"); return 2; }
    if (opt.threads <= 0) opt.threads = ifc_default_threads(path, 0);
    ifc_store *s = NULL;
    double best = 1e300, stages[5] = {0};
    for (int run = 0; run < repeat; run++) {
        ifc_close(s);
        s = ifc_open(path, &opt);
        if (!s) return 1;
        double total = s->t_load + s->t_split + s->t_parse + s->t_repair + s->t_index;
        if (total < best) {
            best = total;
            stages[0] = s->t_load; stages[1] = s->t_split; stages[2] = s->t_parse;
            stages[3] = s->t_repair; stages[4] = s->t_index;
        }
    }
    printf("file         %s, %.3f GB, schema %s\n", path, s->src_len / 1e9, s->schema);
    printf("threads      %d, %d chunks, %d boundaries repaired\n", opt.threads, s->n_chunks, s->merges);
    printf("scanner      %s\n", s->fast_scan ? "AVX2" : "scalar");
    printf("records      %llu, roots %llu, GlobalIds %llu, largest id %llu\n",
           (unsigned long long)s->n_records, (unsigned long long)s->roots,
           (unsigned long long)s->guids, (unsigned long long)s->max_id);
    double record_bytes = s->n_records * (double)sizeof(ifc_record);
    double id_bytes = s->n_id_slots * (double)(s->sparse_ids ? sizeof(uint64_t) : sizeof(uint32_t));
    printf("store        %.3f GB = records %.3f + id slots %.3f (%s); source %.3f GB\n",
           (record_bytes + id_bytes) / 1e9, record_bytes / 1e9, id_bytes / 1e9,
           s->sparse_ids ? "sparse" : "dense", s->src_len / 1e9);
    printf("time         load %.1f ms, split %.1f ms, scan %.1f ms, repair %.1f ms, id index %.1f ms\n",
           stages[0] * 1e3, stages[1] * 1e3, stages[2] * 1e3, stages[3] * 1e3, stages[4] * 1e3);
    printf("total        %.1f ms with load, %.1f ms without\n", best * 1e3, (best - stages[0]) * 1e3);
    printf("memory       peak %.3f GB\n", peak_gb());
    printf("problems     %llu malformed records, %llu stray statements, %llu duplicate ids, %llu unindexable ids\n",
           (unsigned long long)s->malformed, (unsigned long long)s->stray,
           (unsigned long long)s->dup_ids, (unsigned long long)s->out_of_range_ids);
    int bad = s->out_of_range_ids != 0;
    if (do_lookup) {
        const ifc_record *r = ifc_by_id(s, lookup);
        if (!r) { fprintf(stderr, "ifcparse: record #%llu not found\n", (unsigned long long)lookup); bad = 1; }
        else { fwrite(ifc_record_text(s, r), 1, r->length, stdout); fputc('\n', stdout); }
    }
    if (dump_path && !dump_index(s, dump_path)) bad = 1;
    ifc_close(s);
    return bad ? 2 : 0;
}
