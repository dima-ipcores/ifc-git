//
// Copyright (c) 2026 DVV
// Revision: 0.13
// SPDX-License-Identifier: MPL-2.0
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Reference-aware record multiset comparison built on the RAM source index.
//

#define _GNU_SOURCE
#include "ifcstore.h"

#include <errno.h>
#include <math.h>
#include <omp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

typedef struct { uint64_t a, b; } signature;
typedef struct { signature key; uint32_t index; } entry;
typedef struct { char text[22]; uint32_t index; } guid_entry;
typedef struct { signature *current, *next; entry *sorted; uint8_t *matched; uint32_t *mate; const uint8_t **root_guid; guid_entry *guids; size_t n_guids; } side;
typedef struct { size_t pos, old_start, old_len, new_start, new_len; } hunk_span;
enum { HUNK_MAX_D = 128, HUNK_WIDTH = 2 * HUNK_MAX_D + 3, HUNK_OFFSET = HUNK_MAX_D + 1, HUNK_JOIN_GAP = 8 };
typedef struct { uint64_t *tokens; size_t *offsets, count, capacity; } token_view;
typedef struct { int v[HUNK_WIDTH]; int trace[(HUNK_MAX_D + 1) * HUNK_WIDTH]; char ops[32768]; token_view old_view, new_view; } hunk_work;
typedef struct { uint64_t hash; const uint8_t *text; uint8_t *owner; size_t length; uint32_t first_id; uint8_t kind, has_first; } duplicate_entry;
typedef struct { duplicate_entry *entries; size_t capacity, count; } duplicate_table;

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) { fprintf(stderr, "ifcdiff2: out of RAM\n"); exit(1); }
    return p;
}
static uint64_t duplicate_hash(uint8_t kind, const uint8_t *p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ULL ^ kind;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ULL;
    return h;
}
static void duplicate_grow(duplicate_table *table) {
    size_t capacity = table->capacity ? table->capacity * 2 : 1024;
    duplicate_entry *entries = calloc(capacity, sizeof *entries);
    if (!entries) { fprintf(stderr, "ifcdiff2: out of RAM\n"); exit(1); }
    for (size_t i = 0; i < table->capacity; i++) if (table->entries[i].kind) {
        duplicate_entry e = table->entries[i];
        size_t j = (size_t)e.hash & (capacity - 1);
        while (entries[j].kind) j = (j + 1) & (capacity - 1);
        entries[j] = e;
    }
    free(table->entries); table->entries = entries; table->capacity = capacity;
}
static duplicate_entry *duplicate_slot(duplicate_table *table, uint8_t kind,
                                       const uint8_t *p, size_t n) {
    if (!table->capacity || (table->count + 1) * 10 > table->capacity * 7) duplicate_grow(table);
    uint64_t hash = duplicate_hash(kind, p, n);
    size_t i = (size_t)hash & (table->capacity - 1);
    while (table->entries[i].kind) {
        duplicate_entry *e = &table->entries[i];
        if (e->hash == hash && e->kind == kind && e->length == n && !memcmp(e->text, p, n)) return e;
        i = (i + 1) & (table->capacity - 1);
    }
    duplicate_entry *e = &table->entries[i];
    e->hash = hash; e->kind = kind; e->text = p; e->length = n;
    table->count++;
    return e;
}
static void free_duplicates(duplicate_table *table) {
    for (size_t i = 0; i < table->capacity; i++) free(table->entries[i].owner);
    free(table->entries);
}
static inline void add_byte(signature *h, uint8_t c) {
    h->a = (h->a ^ c) * 0x100000001b3ULL;
    h->b = (h->b ^ (c + 0x9d)) * 0x9e3779b185ebca87ULL;
}
static void add_bytes(signature *h, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) add_byte(h, p[i]);
}
static void add_u64(signature *h, uint64_t value) {
    for (int i = 0; i < 8; i++) { add_byte(h, (uint8_t)value); value >>= 8; }
}
static inline int is_digit(uint8_t c) { return (unsigned)(c - '0') < 10; }
static inline int is_space(uint8_t c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

static const uint8_t *body_start(const uint8_t *p, const uint8_t *end) {
    const uint8_t *start = p;
    if (p < end && *p == '#') p++;
    while (p < end && is_digit(*p)) p++;
    for (;;) {
        while (p < end && is_space(*p)) p++;
        if (p + 1 < end && p[0] == '/' && p[1] == '*') {
            p += 2;
            while (p + 1 < end && !(p[0] == '*' && p[1] == '/')) p++;
            if (p + 1 >= end) return start;
            p += 2;
        } else break;
    }
    return p < end && *p == '=' ? p + 1 : start;
}
static const uint8_t *coordinate_start(const uint8_t *p, const uint8_t *end) {
    static const char *types[] = { "IFCCARTESIANPOINT(", "IFCCARTESIANPOINTLIST2D(", "IFCCARTESIANPOINTLIST3D(" };
    for (size_t i = 0; i < sizeof types / sizeof *types; i++) {
        size_t n = strlen(types[i]);
        if ((size_t)(end - p) >= n && !memcmp(p, types[i], n)) return p + n;
    }
    return NULL;
}
static const uint8_t *first_attribute_end(const uint8_t *p, const uint8_t *end) {
    int depth = 0;
    for (; p < end; p++) {
        if (*p == '(') depth++;
        else if (*p == ')') {
            if (!depth) return p;
            depth--;
        } else if (*p == ',' && !depth) return p;
    }
    return end;
}
static const uint8_t *real_end(const uint8_t *p, const uint8_t *end) {
    const uint8_t *q = p;
    if (q < end && (*q == '+' || *q == '-')) q++;
    int digits = 0;
    while (q < end && is_digit(*q)) { q++; digits++; }
    if (q < end && *q == '.') {
        q++;
        while (q < end && is_digit(*q)) { q++; digits++; }
    }
    if (!digits) return p;
    if (q < end && (*q == 'E' || *q == 'e')) {
        const uint8_t *e = q++;
        if (q < end && (*q == '+' || *q == '-')) q++;
        const uint8_t *start = q;
        while (q < end && is_digit(*q)) q++;
        if (q == start) q = e;
    }
    return q;
}
static int quantized_coordinate(const uint8_t *p, size_t n, double precision, int64_t *bin) {
    if (!precision || n >= 96) return 0;
    char buffer[96], *tail;
    memcpy(buffer, p, n); buffer[n] = 0;
    errno = 0;
    long double value = strtold(buffer, &tail);
    long double scaled = value / (long double)precision;
    if (errno || tail != buffer + n || !isfinite(value) || !isfinite(scaled) ||
        scaled <= (long double)INT64_MIN || scaled >= (long double)INT64_MAX) return 0;
    *bin = (int64_t)roundl(scaled);
    return 1;
}
static double geometric_precision(const ifc_store *s) {
    const char name[] = "IFCGEOMETRICREPRESENTATIONCONTEXT(";
    double best = 0;
    for (int ci = 0; ci < s->n_chunks; ci++) {
        const ifc_chunk *chunk = &s->chunks[ci];
        for (size_t i = 0; i < chunk->count; i++) {
            const ifc_record *r = &chunk->records[i];
            const uint8_t *end = ifc_record_text(s, r) + r->length;
            const uint8_t *p = body_start(ifc_record_text(s, r), end);
            if ((size_t)(end - p) < sizeof name - 1 || memcmp(p, name, sizeof name - 1)) continue;
            p += sizeof name - 1;
            int attr = 1, depth = 0, quoted = 0;
            while (p < end && attr < 4) {
                if (*p == '\'') {
                    if (quoted && p + 1 < end && p[1] == '\'') { p += 2; continue; }
                    quoted = !quoted;
                } else if (!quoted) {
                    if (*p == '(') depth++;
                    else if (*p == ')') { if (!depth) break; depth--; }
                    else if (*p == ',' && !depth) attr++;
                }
                p++;
            }
            if (attr != 4) continue;
            while (p < end && is_space(*p)) p++;
            const uint8_t *q = real_end(p, end);
            if (q == p) continue;
            char number[96], *tail;
            if ((size_t)(q - p) >= sizeof number) continue;
            memcpy(number, p, (size_t)(q - p)); number[q - p] = 0;
            double value = strtod(number, &tail);
            if (tail == number + (q - p) && isfinite(value) && value > 0 && (!best || value < best)) best = value;
        }
    }
    return best;
}
static signature fingerprint(const ifc_store *s, const ifc_record *r, const signature *previous,
                             const uint8_t *const *root_guid, double precision, uint64_t *dangling) {
    signature h = { 0xcbf29ce484222325ULL, 0x84222325cbf29ce4ULL };
    const uint8_t *p = s->src + r->start, *end = p + r->length;
    p = body_start(p, end);
    const uint8_t *coordinates = coordinate_start(p, end);
    const uint8_t *coordinate_end = coordinates ? first_attribute_end(coordinates, end) : NULL;
    while (p < end) {
        const uint8_t *q;
        if (coordinates && p >= coordinates && p < coordinate_end &&
            (is_digit(*p) || *p == '+' || *p == '-' || *p == '.')) {
            q = real_end(p, coordinate_end);
            int64_t bin;
            if (q > p && quantized_coordinate(p, (size_t)(q - p), precision, &bin)) {
                add_byte(&h, 3); add_u64(&h, (uint64_t)bin); p = q; continue;
            }
        }
        if (*p == '\'') {
            q = p + 1;
            while (q < end) {
                if (*q++ == '\'') {
                    if (q < end && *q == '\'') q++;
                    else break;
                }
            }
            add_bytes(&h, p, (size_t)(q - p)); p = q;
        } else if (*p == '"') {
            q = memchr(p + 1, '"', (size_t)(end - p - 1));
            q = q ? q + 1 : end;
            add_bytes(&h, p, (size_t)(q - p)); p = q;
        } else if (*p == '/' && p + 1 < end && p[1] == '*') {
            q = p + 2;
            while (q + 1 < end && !(q[0] == '*' && q[1] == '/')) q++;
            q = q + 1 < end ? q + 2 : end;
            add_bytes(&h, p, (size_t)(q - p)); p = q;
        } else if (*p == '#' && p + 1 < end && is_digit(p[1])) {
            q = p + 1;
            uint64_t id = 0;
            while (q < end && is_digit(*q)) {
                if (id <= UINT32_MAX) id = id * 10 + (*q - '0');
                q++;
            }
            uint32_t index = ifc_index_for_id(s, id);
            if (index) {
                if (root_guid[index - 1]) {
                    add_byte(&h, 2);
                    add_bytes(&h, root_guid[index - 1], 22);
                } else {
                    add_byte(&h, 1);
                    add_u64(&h, previous[index - 1].a);
                    add_u64(&h, previous[index - 1].b);
                }
            } else {
                (*dangling)++;
                add_bytes(&h, p, (size_t)(q - p));
            }
            p = q;
        } else add_byte(&h, *p++);
    }
    return h;
}
static void init_side(const ifc_store *s, side *v) {
    size_t n = (size_t)s->n_records;
    v->current = calloc(n ? n : 1, sizeof(signature));
    if (!v->current) { fprintf(stderr, "ifcdiff2: out of RAM\n"); exit(1); }
    v->next = xmalloc((n ? n : 1) * sizeof(signature));
    v->sorted = xmalloc((n ? n : 1) * sizeof(entry));
    v->matched = calloc(n ? n : 1, 1);
    v->mate = xmalloc((n ? n : 1) * sizeof(uint32_t));
    for (size_t i = 0; i < n; i++) v->mate[i] = UINT32_MAX;
    v->root_guid = calloc(n ? n : 1, sizeof *v->root_guid);
    v->guids = xmalloc((s->guids ? (size_t)s->guids : 1) * sizeof(guid_entry));
    if (!v->matched || !v->root_guid) { fprintf(stderr, "ifcdiff2: out of RAM\n"); exit(1); }
    v->n_guids = 0;
    for (int ci = 0; ci < s->n_chunks; ci++) {
        const ifc_chunk *c = &s->chunks[ci];
        for (size_t i = 0; i < c->count; i++)
            v->root_guid[c->first_record + i] = ifc_record_guid(s, &c->records[i]);
    }
}
static void free_side(side *v) {
    free(v->current); free(v->next); free(v->sorted); free(v->matched); free(v->mate); free(v->root_guid); free(v->guids);
}
static uint64_t fingerprint_round(const ifc_store *s, side *v, int threads, double precision) {
    uint64_t dangling = 0;
    #pragma omp parallel for num_threads(threads) schedule(dynamic, 1) reduction(+ : dangling)
    for (int ci = 0; ci < s->n_chunks; ci++) {
        const ifc_chunk *c = &s->chunks[ci];
        for (size_t i = 0; i < c->count; i++) {
            uint64_t local = 0;
            v->next[c->first_record + i] = fingerprint(s, &c->records[i], v->current, v->root_guid, precision, &local);
            dangling += local;
        }
    }
    signature *tmp = v->current; v->current = v->next; v->next = tmp;
    return dangling;
}
static int compare_entry(const void *a, const void *b) {
    const entry *x = a, *y = b;
    if (x->key.a != y->key.a) return x->key.a < y->key.a ? -1 : 1;
    if (x->key.b != y->key.b) return x->key.b < y->key.b ? -1 : 1;
    return 0;
}
static int compare_guid(const void *a, const void *b) {
    return memcmp(((const guid_entry *)a)->text, ((const guid_entry *)b)->text, 22);
}
static void prepare_side(const ifc_store *s, side *v) {
    for (int ci = 0; ci < s->n_chunks; ci++) {
        const ifc_chunk *c = &s->chunks[ci];
        for (size_t i = 0; i < c->count; i++) {
            uint32_t index = (uint32_t)(c->first_record + i);
            v->sorted[index] = (entry){ v->current[index], index };
            const uint8_t *g = ifc_record_guid(s, &c->records[i]);
            if (g) {
                guid_entry *ge = &v->guids[v->n_guids++];
                memcpy(ge->text, g, 22); ge->index = index;
            }
        }
    }
    qsort(v->sorted, (size_t)s->n_records, sizeof(entry), compare_entry);
    qsort(v->guids, v->n_guids, sizeof(guid_entry), compare_guid);
}
static int duplicate_guids(const side *v) {
    for (size_t i = 1; i < v->n_guids; i++)
        if (!memcmp(v->guids[i-1].text, v->guids[i].text, 22)) return 1;
    return 0;
}
static uint64_t match_equal(const ifc_store *a, side *av, const ifc_store *b, side *bv) {
    size_t i = 0, j = 0;
    uint64_t total = 0;
    while (i < a->n_records && j < b->n_records) {
        int d = compare_entry(&av->sorted[i], &bv->sorted[j]);
        if (d < 0) { i++; continue; }
        if (d > 0) { j++; continue; }
        size_t ie = i + 1, je = j + 1;
        while (ie < a->n_records && !compare_entry(&av->sorted[i], &av->sorted[ie])) ie++;
        while (je < b->n_records && !compare_entry(&bv->sorted[j], &bv->sorted[je])) je++;
        if (ie - i == 1 && je - j == 1) {
            uint32_t ai = av->sorted[i].index, bi = bv->sorted[j].index;
            av->matched[ai] = bv->matched[bi] = 1;
            av->mate[ai] = bi; bv->mate[bi] = ai;
            total++;
        }
        i = ie; j = je;
    }
    return total;
}
static uint64_t match_remaining_equal(const ifc_store *a, side *av, const ifc_store *b, side *bv) {
    size_t i = 0, j = 0;
    uint64_t total = 0;
    while (i < a->n_records && j < b->n_records) {
        int d = compare_entry(&av->sorted[i], &bv->sorted[j]);
        if (d < 0) { i++; continue; }
        if (d > 0) { j++; continue; }
        size_t ie = i + 1, je = j + 1;
        while (ie < a->n_records && !compare_entry(&av->sorted[i], &av->sorted[ie])) ie++;
        while (je < b->n_records && !compare_entry(&bv->sorted[j], &bv->sorted[je])) je++;
        size_t oi = i, nj = j;
        while (oi < ie && nj < je) {
            while (oi < ie && av->mate[av->sorted[oi].index] != UINT32_MAX) oi++;
            while (nj < je && bv->mate[bv->sorted[nj].index] != UINT32_MAX) nj++;
            if (oi < ie && nj < je) {
                uint32_t ai = av->sorted[oi++].index, bi = bv->sorted[nj++].index;
                av->mate[ai] = bi; bv->mate[bi] = ai;
                av->matched[ai] = bv->matched[bi] = 1;
                total++;
            }
        }
        i = ie; j = je;
    }
    return total;
}
static int all_fingerprints_equal(const ifc_store *a, const side *av, const ifc_store *b, const side *bv) {
    if (a->n_records != b->n_records) return 0;
    for (uint64_t i = 0; i < a->n_records; i++)
        if (compare_entry(&av->sorted[i], &bv->sorted[i])) return 0;
    return 1;
}
static uint32_t next_reference(const ifc_store *s, const uint8_t **cursor, const uint8_t *end);
/* A fingerprint bucket can contain duplicate records. Retaining an old record is safe only if
   each of its old references resolves to the same paired target as the new record's reference. */
static uint64_t unmatch_inconsistent_references(const ifc_store *a, side *av,
                                                const ifc_store *b, side *bv) {
    uint64_t changed = 0;
    for (uint64_t i = 0; i < a->n_records; i++) {
        uint32_t mate = av->mate[i];
        if (mate == UINT32_MAX || !av->matched[i]) continue;
        const ifc_record *ar = ifc_record_at(a, i), *br = ifc_record_at(b, mate);
        const uint8_t *ap = body_start(ifc_record_text(a, ar), ifc_record_text(a, ar) + ar->length);
        const uint8_t *bp = body_start(ifc_record_text(b, br), ifc_record_text(b, br) + br->length);
        const uint8_t *ae = ifc_record_text(a, ar) + ar->length, *be = ifc_record_text(b, br) + br->length;
        for (;;) {
            uint32_t old_ref = next_reference(a, &ap, ae), new_ref = next_reference(b, &bp, be);
            if (!old_ref && !new_ref) break;
            if (!old_ref || !new_ref || av->mate[old_ref - 1] != new_ref - 1) {
                av->matched[i] = bv->matched[mate] = 0;
                changed++;
                break;
            }
        }
    }
    return changed;
}
static uint32_t next_reference(const ifc_store *s, const uint8_t **cursor, const uint8_t *end) {
    const uint8_t *p = *cursor;
    while (p < end) {
        if (*p == '\'') {
            p++;
            while (p < end) {
                if (*p++ == '\'') { if (p < end && *p == '\'') p++; else break; }
            }
        } else if (*p == '"') {
            const uint8_t *q = memchr(p + 1, '"', (size_t)(end - p - 1)); p = q ? q + 1 : end;
        } else if (*p == '/' && p + 1 < end && p[1] == '*') {
            p += 2;
            while (p + 1 < end && !(p[0] == '*' && p[1] == '/')) p++;
            p = p + 1 < end ? p + 2 : end;
        } else if (*p == '#' && p + 1 < end && is_digit(p[1])) {
            const uint8_t *q = p + 1;
            uint64_t id = 0;
            while (q < end && is_digit(*q)) { id = id <= UINT32_MAX ? id * 10 + (*q - '0') : id; q++; }
            *cursor = q;
            return ifc_index_for_id(s, id);
        } else p++;
    }
    *cursor = end;
    return 0;
}
static uint32_t *incoming_counts(const ifc_store *s) {
    uint32_t *counts = calloc((size_t)s->n_records ? (size_t)s->n_records : 1, sizeof *counts);
    if (!counts) { fprintf(stderr, "ifcdiff2: out of RAM\n"); exit(1); }
    for (uint64_t i = 0; i < s->n_records; i++) {
        const ifc_record *r = ifc_record_at(s, i);
        const uint8_t *end = ifc_record_text(s, r) + r->length;
        const uint8_t *p = body_start(ifc_record_text(s, r), end);
        uint32_t ref;
        while ((ref = next_reference(s, &p, end))) {
            if (counts[ref - 1] == UINT32_MAX) { fprintf(stderr, "ifcdiff2: reference count overflow\n"); exit(1); }
            counts[ref - 1]++;
        }
    }
    return counts;
}
static int same_entity_type(const ifc_store *a, const ifc_record *ar, const ifc_store *b, const ifc_record *br) {
    const uint8_t *ap = body_start(ifc_record_text(a, ar), ifc_record_text(a, ar) + ar->length);
    const uint8_t *bp = body_start(ifc_record_text(b, br), ifc_record_text(b, br) + br->length);
    const uint8_t *ae = memchr(ap, '(', (size_t)(ifc_record_text(a, ar) + ar->length - ap));
    const uint8_t *be = memchr(bp, '(', (size_t)(ifc_record_text(b, br) + br->length - bp));
    if (!ae || !be || ae - ap != be - bp || memcmp(ap, bp, (size_t)(ae - ap))) return 0;
    return 1;
}
/* Pair non-root records reached through the same reference position of already paired parents.
   Every incoming reference must agree, so shared nodes are never paired from a single parent alone. */
static uint64_t pair_referenced(const ifc_store *a, side *av, const ifc_store *b, side *bv) {
    if (a->n_records == b->n_records) {
        uint64_t paired = 0;
        for (uint64_t i = 0; i < a->n_records; i++) paired += av->mate[i] != UINT32_MAX;
        if (paired == a->n_records) return 0;
    }
    uint32_t *ain = incoming_counts(a), *bin = incoming_counts(b);
    uint32_t *candidate = xmalloc((size_t)a->n_records * sizeof *candidate);
    uint32_t *reverse = xmalloc((size_t)b->n_records * sizeof *reverse);
    uint32_t *avotes = calloc((size_t)a->n_records ? (size_t)a->n_records : 1, sizeof *avotes);
    uint32_t *bvotes = calloc((size_t)b->n_records ? (size_t)b->n_records : 1, sizeof *bvotes);
    uint8_t *processed = calloc((size_t)a->n_records ? (size_t)a->n_records : 1, 1);
    if (!avotes || !bvotes || !processed) { fprintf(stderr, "ifcdiff2: out of RAM\n"); exit(1); }
    for (uint64_t i = 0; i < a->n_records; i++) candidate[i] = UINT32_MAX;
    for (uint64_t i = 0; i < b->n_records; i++) reverse[i] = UINT32_MAX;
    uint64_t unchanged = 0;
    for (;;) {
        for (uint64_t i = 0; i < a->n_records; i++) {
            uint32_t mate = av->mate[i];
            if (mate == UINT32_MAX || processed[i]) continue;
            processed[i] = 1;
            const ifc_record *ar = ifc_record_at(a, i), *br = ifc_record_at(b, mate);
            const uint8_t *ap = body_start(ifc_record_text(a, ar), ifc_record_text(a, ar) + ar->length);
            const uint8_t *bp = body_start(ifc_record_text(b, br), ifc_record_text(b, br) + br->length);
            const uint8_t *ae = ifc_record_text(a, ar) + ar->length, *be = ifc_record_text(b, br) + br->length;
            const uint8_t *ac = ap, *bc = bp;
            size_t an = 0, bn = 0;
            while (next_reference(a, &ac, ae)) an++;
            while (next_reference(b, &bc, be)) bn++;
            if (an != bn) continue;
            while (ap < ae && bp < be) {
                uint32_t arid = next_reference(a, &ap, ae), brid = next_reference(b, &bp, be);
                if (!arid || !brid) break;
                uint32_t ai = arid - 1, bi = brid - 1;
                if (av->mate[ai] != UINT32_MAX || bv->mate[bi] != UINT32_MAX ||
                    !same_entity_type(a, ifc_record_at(a, ai), b, ifc_record_at(b, bi))) continue;
                const uint8_t *ag = av->root_guid[ai], *bg = bv->root_guid[bi];
                if ((ag || bg) && (!ag || !bg || memcmp(ag, bg, 22))) continue;
                if (candidate[ai] == UINT32_MAX) candidate[ai] = bi;
                else if (candidate[ai] != bi) candidate[ai] = UINT32_MAX - 1;
                if (reverse[bi] == UINT32_MAX) reverse[bi] = ai;
                else if (reverse[bi] != ai) reverse[bi] = UINT32_MAX - 1;
                if (avotes[ai] < UINT32_MAX) avotes[ai]++;
                if (bvotes[bi] < UINT32_MAX) bvotes[bi]++;
            }
        }
        uint64_t new_pairs = 0;
        for (uint64_t i = 0; i < a->n_records; i++) {
            uint32_t bi = candidate[i];
            if (bi >= b->n_records || av->mate[i] != UINT32_MAX || bv->mate[bi] != UINT32_MAX) continue;
            if (reverse[bi] != i) continue;
            int same_fingerprint = av->current[i].a == bv->current[bi].a && av->current[i].b == bv->current[bi].b;
            int same_step_id = ifc_record_at(a, i)->id == ifc_record_at(b, bi)->id;
            if (!same_fingerprint && !same_step_id && (avotes[i] != ain[i] || bvotes[bi] != bin[bi])) continue;
            av->mate[i] = bi; bv->mate[bi] = (uint32_t)i; new_pairs++;
            if (same_fingerprint) {
                av->matched[i] = bv->matched[bi] = 1;
                unchanged++;
            }
        }
        if (!new_pairs) break;
    }
    free(ain); free(bin); free(candidate); free(reverse); free(avotes); free(bvotes); free(processed);
    return unchanged;
}
static uint64_t emit_record(FILE *out, char kind, const ifc_store *s, const ifc_record *r) {
    int h = fprintf(out, "%c %u %u\n", kind, r->id, r->length);
    if (h < 0 || fwrite(ifc_record_text(s, r), 1, r->length, out) != r->length || fputc('\n', out) == EOF)
        return UINT64_MAX;
    return (uint64_t)h + r->length + 1;
}
static uint64_t emit_pair(FILE *out, const ifc_store *a, const ifc_record *ar, const ifc_store *b, const ifc_record *br) {
    int h = fprintf(out, "~ %u %u %u %u\n", ar->id, ar->length, br->id, br->length);
    if (h < 0 || fwrite(ifc_record_text(a, ar), 1, ar->length, out) != ar->length || fputc('\n', out) == EOF ||
        fwrite(ifc_record_text(b, br), 1, br->length, out) != br->length || fputc('\n', out) == EOF)
        return UINT64_MAX;
    return (uint64_t)h + ar->length + br->length + 2;
}
/* Keep each -/+ payload on one line while preserving all source bytes. */
static uint64_t escaped(FILE *out, const uint8_t *p, size_t n) {
    uint64_t written = 0;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = p[i];
        if (c == '\\' || c == '\n' || c == '\r' || c == '\t' || c < 32 || c == 127) {
            if (c == '\\') { if (fputs("\\\\", out) == EOF) return UINT64_MAX; written += 2; }
            else if (c == '\n') { if (fputs("\\n", out) == EOF) return UINT64_MAX; written += 2; }
            else if (c == '\r') { if (fputs("\\r", out) == EOF) return UINT64_MAX; written += 2; }
            else if (c == '\t') { if (fputs("\\t", out) == EOF) return UINT64_MAX; written += 2; }
            else { if (fprintf(out, "\\x%02X", c) < 0) return UINT64_MAX; written += 4; }
        } else { if (fputc(c, out) == EOF) return UINT64_MAX; written++; }
    }
    return written;
}
/* Store the full source prefix through DATA; when header metadata changes. */
static uint64_t emit_header(FILE *out, const ifc_store *a, const ifc_store *b) {
    if (a->data_start == b->data_start &&
        !memcmp(a->src, b->src, a->data_start)) return 0;
    if (fputs("!HEADER\n-", out) == EOF) return UINT64_MAX;
    uint64_t old = escaped(out, a->src, a->data_start);
    if (old == UINT64_MAX || fputs("\n+", out) == EOF) return UINT64_MAX;
    uint64_t new = escaped(out, b->src, b->data_start);
    if (new == UINT64_MAX || fputc('\n', out) == EOF) return UINT64_MAX;
    return old + new + 12;
}
static uint64_t emit_hunks(FILE *out, uint32_t id, const uint8_t *old, const uint8_t *new_text,
                           const hunk_span *spans, size_t count) {
    int h = fprintf(out, "#=%u", id);
    if (h < 0) return UINT64_MAX;
    uint64_t total = (uint64_t)h;
    for (size_t i = 0; i < count; i++) {
        h = fprintf(out, ",%zu", spans[i].pos);
        if (h < 0) return UINT64_MAX;
        total += (uint64_t)h;
    }
    if (fputc('\n', out) == EOF) return UINT64_MAX;
    total++;
    for (size_t i = 0; i < count; i++) {
        const hunk_span *v = &spans[i];
        if (fputc('-', out) == EOF) return UINT64_MAX;
        uint64_t n = escaped(out, old + v->old_start, v->old_len);
        if (n == UINT64_MAX || fputs("\n+", out) == EOF) return UINT64_MAX;
        uint64_t m = escaped(out, new_text + v->new_start, v->new_len);
        if (m == UINT64_MAX || fputc('\n', out) == EOF) return UINT64_MAX;
        total += n + m + 4;
    }
    return total;
}
static uint64_t emit_record_changes(FILE *out, char kind, const ifc_store *s, const ifc_record *r) {
    const uint8_t *p = ifc_record_text(s, r);
    hunk_span span = { 0, 0, kind == '-' ? r->length : 0, 0, kind == '+' ? r->length : 0 };
    return emit_hunks(out, r->id, p, p, &span, 1);
}
static uint64_t emit_record_dedup(FILE *out, char kind, const ifc_store *s,
                                  const ifc_record *r, duplicate_table *table) {
    const uint8_t *raw = ifc_record_text(s, r), *p = raw;
    if (p < raw + r->length && *p == '#') p++;
    while (p < raw + r->length && is_digit(*p)) p++;
    duplicate_entry *e = duplicate_slot(table, (uint8_t)kind, p, r->length - (size_t)(p - raw));
    if (e->has_first) {
        int h = kind == '+' ? fprintf(out, "#=%u,0\n-\n+@%u\n", r->id, e->first_id)
                            : fprintf(out, "#=%u,0\n-@%u\n+\n", r->id, e->first_id);
        return h < 0 ? UINT64_MAX : (uint64_t)h;
    }
    e->first_id = r->id; e->has_first = 1;
    return emit_record_changes(out, kind, s, r);
}
static void append_token(token_view *v, uint64_t token, size_t end) {
    if (v->count == v->capacity) {
        size_t capacity = v->capacity ? 2 * v->capacity : 256;
        uint64_t *tokens = realloc(v->tokens, capacity * sizeof *tokens);
        size_t *offsets = realloc(v->offsets, (capacity + 1) * sizeof *offsets);
        if (!tokens || !offsets) { fprintf(stderr, "ifcdiff2: out of RAM\n"); exit(1); }
        v->tokens = tokens; v->offsets = offsets; v->capacity = capacity;
    }
    v->tokens[v->count++] = token;
    v->offsets[v->count] = end;
}
static void append_literal(token_view *v, const uint8_t *start, const uint8_t *end, const uint8_t *base) {
    for (const uint8_t *p = start; p < end; p++) append_token(v, *p, (size_t)(p + 1 - base));
}
/* A reference is one token. Paired targets get the same token even when their STEP IDs differ. */
static void tokenize_record(const ifc_store *s, const side *v, const ifc_record *r,
                            int is_new, token_view *view) {
    const uint8_t *record = ifc_record_text(s, r), *end = record + r->length;
    const uint8_t *base = body_start(record, end), *p = base;
    view->count = 0;
    if (!view->capacity) {
        view->capacity = 256;
        view->tokens = xmalloc(view->capacity * sizeof *view->tokens);
        view->offsets = xmalloc((view->capacity + 1) * sizeof *view->offsets);
    }
    view->offsets[0] = 0;
    while (p < end) {
        const uint8_t *q;
        if (*p == '\'') {
            q = p + 1;
            while (q < end) {
                if (*q++ == '\'') {
                    if (q < end && *q == '\'') q++;
                    else break;
                }
            }
            append_literal(view, p, q, base); p = q;
        } else if (*p == '"') {
            q = memchr(p + 1, '"', (size_t)(end - p - 1));
            q = q ? q + 1 : end;
            append_literal(view, p, q, base); p = q;
        } else if (*p == '/' && p + 1 < end && p[1] == '*') {
            q = p + 2;
            while (q + 1 < end && !(q[0] == '*' && q[1] == '/')) q++;
            q = q + 1 < end ? q + 2 : end;
            append_literal(view, p, q, base); p = q;
        } else if (*p == '#' && p + 1 < end && is_digit(p[1])) {
            q = p + 1;
            uint64_t id = 0;
            while (q < end && is_digit(*q)) { id = id <= UINT32_MAX ? id * 10 + (*q - '0') : id; q++; }
            uint32_t index = ifc_index_for_id(s, id);
            uint64_t token = is_new ? (2ULL << 60) : (3ULL << 60);
            if (index) {
                uint32_t mate = v->mate[index - 1];
                token = mate != UINT32_MAX ? (1ULL << 60) | (is_new ? index - 1 : mate)
                                            : token | (index - 1);
            }
            append_token(view, token, (size_t)(q - base)); p = q;
        } else {
            append_token(view, *p, (size_t)(p + 1 - base)); p++;
        }
    }
}
static void free_hunk_work(hunk_work *w) {
    if (!w) return;
    free(w->old_view.tokens); free(w->old_view.offsets);
    free(w->new_view.tokens); free(w->new_view.offsets);
    free(w);
}
static void mark_hunk_references(const token_view *view, const hunk_span *spans,
                                  size_t count, uint8_t *needed) {
    for (size_t i = 0; i < view->count; i++) {
        if ((view->tokens[i] >> 60) != 1) continue;
        size_t start = view->offsets[i], end = view->offsets[i + 1];
        for (size_t j = 0; j < count; j++) {
            if (start < spans[j].new_start + spans[j].new_len && end > spans[j].new_start) {
                needed[(uint32_t)view->tokens[i]] = 1;
                break;
            }
        }
    }
}
/* Myers token diff for ordinary records; a bounded interval fallback for very long records. */
static uint64_t emit_pair_changes(FILE *out, const ifc_store *a, const ifc_record *ar,
                                  const ifc_store *b, const ifc_record *br,
                                  const side *av, const side *bv, hunk_work *w, int *remap_only,
                                  uint8_t *needed) {
    const uint8_t *old_record = ifc_record_text(a, ar), *new_record = ifc_record_text(b, br);
    const uint8_t *old = body_start(old_record, old_record + ar->length);
    const uint8_t *new_text = body_start(new_record, new_record + br->length);
    tokenize_record(a, av, ar, 0, &w->old_view);
    tokenize_record(b, bv, br, 1, &w->new_view);
    const uint64_t *left = w->old_view.tokens, *right = w->new_view.tokens;
    const size_t *left_pos = w->old_view.offsets, *right_pos = w->new_view.offsets;
    size_t n = w->old_view.count, m = w->new_view.count;
    size_t base = (size_t)(old - old_record);
    *remap_only = 0;
    if (n == m && !memcmp(left, right, n * sizeof *left)) {
        size_t old_len = ar->length - base, new_len = br->length - (size_t)(new_text - new_record);
        if (old_len == new_len && !memcmp(old, new_text, old_len)) return 0;
        *remap_only = 1;
        int h = fprintf(out, "#=%u,@\n", ar->id);
        return h < 0 ? UINT64_MAX : (uint64_t)h;
    }
    int found = -1;
    if (n + m <= sizeof w->ops) {
        memset(w->v, 0, sizeof w->v);
        for (int d = 0; d <= HUNK_MAX_D; d++) {
            for (int k = -d; k <= d; k += 2) {
                int x;
                if (k == -d || (k != d && w->v[HUNK_OFFSET + k - 1] < w->v[HUNK_OFFSET + k + 1]))
                    x = w->v[HUNK_OFFSET + k + 1];
                else x = w->v[HUNK_OFFSET + k - 1] + 1;
                int y = x - k;
                while ((size_t)x < n && (size_t)y < m && left[x] == right[y]) { x++; y++; }
                w->v[HUNK_OFFSET + k] = x;
                if ((size_t)x == n && (size_t)y == m) { found = d; break; }
            }
            memcpy(w->trace + (size_t)d * HUNK_WIDTH, w->v, sizeof w->v);
            if (found >= 0) break;
        }
    }
    if (found < 0) {
        size_t start = 0, suffix = 0;
        while (start < n && start < m && left[start] == right[start]) start++;
        while (suffix < n - start && suffix < m - start && left[n - suffix - 1] == right[m - suffix - 1]) suffix++;
        hunk_span span = { base + left_pos[start], left_pos[start], left_pos[n-suffix] - left_pos[start],
                           right_pos[start], right_pos[m-suffix] - right_pos[start] };
        mark_hunk_references(&w->new_view, &span, 1, needed);
        return emit_hunks(out, ar->id, old, new_text, &span, 1);
    }
    size_t count = 0;
    int x = (int)n, y = (int)m;
    for (int d = found; d > 0; d--) {
        const int *prev = w->trace + (size_t)(d - 1) * HUNK_WIDTH;
        int k = x - y;
        int pk = k == -d || (k != d && prev[HUNK_OFFSET + k - 1] < prev[HUNK_OFFSET + k + 1]) ? k + 1 : k - 1;
        int px = prev[HUNK_OFFSET + pk], py = px - pk;
        while (x > px && y > py) { w->ops[count++] = '='; x--; y--; }
        if (x == px) { w->ops[count++] = '+'; y--; }
        else { w->ops[count++] = '-'; x--; }
    }
    while (x > 0 && y > 0) { w->ops[count++] = '='; x--; y--; }
    while (x-- > 0) w->ops[count++] = '-';
    while (y-- > 0) w->ops[count++] = '+';
    size_t op = 0, np = 0, start_old = 0, start_new = 0, end_old = 0, end_new = 0, gap = 0;
    hunk_span spans[HUNK_MAX_D + 1];
    size_t span_count = 0;
    int active = 0;
    for (size_t t = count; t > 0; t--) {
        char edit = w->ops[t - 1];
        if (edit == '=') {
            op++; np++;
            if (active && (left[op-1] >= (1ULL << 60) || ++gap > HUNK_JOIN_GAP)) {
                spans[span_count++] = (hunk_span){ base + left_pos[start_old], left_pos[start_old],
                                                    left_pos[end_old] - left_pos[start_old], right_pos[start_new],
                                                    right_pos[end_new] - right_pos[start_new] };
                active = 0; gap = 0;
            }
        } else {
            if (!active) { start_old = op; start_new = np; active = 1; }
            if (edit == '-') op++; else np++;
            end_old = op; end_new = np; gap = 0;
        }
    }
    if (active) {
        spans[span_count++] = (hunk_span){ base + left_pos[start_old], left_pos[start_old],
                                            left_pos[end_old] - left_pos[start_old], right_pos[start_new],
                                            right_pos[end_new] - right_pos[start_new] };
    }
    mark_hunk_references(&w->new_view, spans, span_count, needed);
    return emit_hunks(out, ar->id, old, new_text, spans, span_count);
}
static void mark_new_references(const ifc_store *s, const side *v, const ifc_record *r, uint8_t *needed) {
    const uint8_t *p = ifc_record_text(s, r), *end = p + r->length;
    p = body_start(p, end);
    while (p < end) {
        const uint8_t *q;
        if (*p == '\'') {
            q = p + 1;
            while (q < end) {
                if (*q++ == '\'') { if (q < end && *q == '\'') q++; else break; }
            }
            p = q;
        } else if (*p == '"') {
            q = memchr(p + 1, '"', (size_t)(end - p - 1)); p = q ? q + 1 : end;
        } else if (*p == '/' && p + 1 < end && p[1] == '*') {
            q = p + 2;
            while (q + 1 < end && !(q[0] == '*' && q[1] == '/')) q++;
            p = q + 1 < end ? q + 2 : end;
        } else if (*p == '#' && p + 1 < end && is_digit(p[1])) {
            q = p + 1;
            uint64_t id = 0;
            while (q < end && is_digit(*q)) { id = id <= UINT32_MAX ? id * 10 + (*q - '0') : id; q++; }
            uint32_t index = ifc_index_for_id(s, id);
            if (index && v->mate[index - 1] != UINT32_MAX) needed[index - 1] = 1;
            p = q;
        } else p++;
    }
}
static void usage(const char *prog) {
    fprintf(stderr, "usage: %s OLD.ifc NEW.ifc [--output FILE] [--format changes|records] [--threads N] [--rounds N]\n", prog);
}
int main(int argc, char **argv) {
    const char *oldpath = NULL, *newpath = NULL, *outpath = NULL;
    int threads = 0, threads_supplied = 0, rounds = 16, changes = 1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--output") && i + 1 < argc) outpath = argv[++i];
        else if (!strcmp(argv[i], "--format") && i + 1 < argc) {
            const char *format = argv[++i];
            if (!strcmp(format, "changes")) changes = 1;
            else if (!strcmp(format, "records")) changes = 0;
            else { usage(argv[0]); return 2; }
        }
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) { threads = atoi(argv[++i]); threads_supplied = 1; }
        else if (!strcmp(argv[i], "--rounds") && i + 1 < argc) rounds = atoi(argv[++i]);
        else if (argv[i][0] != '-' && !oldpath) oldpath = argv[i];
        else if (argv[i][0] != '-' && !newpath) newpath = argv[i];
        else { usage(argv[0]); return 2; }
    }
    if (!oldpath || !newpath || (threads_supplied && threads < 1) || rounds < 1 || rounds > 64) { usage(argv[0]); return 2; }
    if (!threads_supplied) {
        threads = ifc_default_threads(oldpath, 64);
        int other = ifc_default_threads(newpath, 64);
        if (other > threads) threads = other;
    }
    if (outpath) {
        struct stat output, oldstat, newstat;
        if (!stat(outpath, &output) &&
            ((!stat(oldpath, &oldstat) && output.st_dev == oldstat.st_dev && output.st_ino == oldstat.st_ino) ||
             (!stat(newpath, &newstat) && output.st_dev == newstat.st_dev && output.st_ino == newstat.st_ino))) {
            fprintf(stderr, "ifcdiff2: output path is an input IFC\n");
            return 2;
        }
    }
    ifc_options opt = { .threads = threads, .chunks_per_thread = 1 };
    double t0 = now();
    ifc_store *a = ifc_open(oldpath, &opt), *b = ifc_open(newpath, &opt);
    if (!a || !b) { ifc_close(a); ifc_close(b); return 2; }
    if (strcmp(a->schema, b->schema) || a->malformed || b->malformed || a->stray || b->stray ||
        a->roots != a->guids || b->roots != b->guids ||
        a->dup_ids || b->dup_ids || a->out_of_range_ids || b->out_of_range_ids) {
        fprintf(stderr, "ifcdiff2: incompatible schemas, missing GlobalIds, or invalid record indexes\n");
        ifc_close(a); ifc_close(b); return 2;
    }
    side av = {0}, bv = {0}; init_side(a, &av); init_side(b, &bv);
    double precision = geometric_precision(b);
    uint64_t adangling = 0, bdangling = 0;
    for (int r = 0; r < rounds; r++) {
        adangling = fingerprint_round(a, &av, threads, precision);
        bdangling = fingerprint_round(b, &bv, threads, precision);
    }
    if (adangling || bdangling) {
        fprintf(stderr, "ifcdiff2: unresolved references: old %llu, new %llu\n",
                (unsigned long long)adangling, (unsigned long long)bdangling);
        free_side(&av); free_side(&bv); ifc_close(a); ifc_close(b); return 2;
    }
    prepare_side(a, &av); prepare_side(b, &bv);
    if (duplicate_guids(&av) || duplicate_guids(&bv)) {
        fprintf(stderr, "ifcdiff2: duplicate GlobalIds; comparison is ambiguous\n");
        free_side(&av); free_side(&bv); ifc_close(a); ifc_close(b); return 2;
    }
    uint64_t unchanged = match_equal(a, &av, b, &bv);
    /* Pair surviving IfcRoot identities before comparing their references. */
    size_t i = 0, j = 0;
    while (i < av.n_guids && j < bv.n_guids) {
        int cmp = compare_guid(&av.guids[i], &bv.guids[j]);
        if (cmp < 0) { i++; continue; }
        if (cmp > 0) { j++; continue; }
        uint32_t ai = av.guids[i++].index, bi = bv.guids[j++].index;
        if (!av.matched[ai] && !bv.matched[bi]) {
            av.mate[ai] = bi; bv.mate[bi] = ai;
        }
    }
    int same_multiset = all_fingerprints_equal(a, &av, b, &bv);
    if (!same_multiset) unchanged += pair_referenced(a, &av, b, &bv);
    unchanged += match_remaining_equal(a, &av, b, &bv);
    if (!same_multiset) unchanged -= unmatch_inconsistent_references(a, &av, b, &bv);
    FILE *out = outpath ? fopen(outpath, "wb") : stdout;
    if (!out) { fprintf(stderr, "ifcdiff2: %s: %s\n", outpath, strerror(errno)); return 2; }
    setvbuf(out, NULL, _IOFBF, 1 << 20);
    uint64_t bytes = 0, modified = 0, removed = 0, added = 0;
    hunk_work *work = changes ? calloc(1, sizeof *work) : NULL;
    uint8_t *needed = changes ? calloc((size_t)b->n_records ? (size_t)b->n_records : 1, 1) : NULL;
    duplicate_table duplicates = {0};
    if (changes && (!work || !needed)) { fprintf(stderr, "ifcdiff2: out of RAM\n"); exit(1); }
    uint64_t header_bytes = emit_header(out, a, b);
    if (header_bytes == UINT64_MAX) goto write_error;
    bytes += header_bytes;
    for (uint64_t ai = 0; ai < a->n_records; ai++) {
        uint32_t bi = av.mate[ai];
        if (bi != UINT32_MAX && !av.matched[ai] && !bv.matched[bi]) {
            int remap_only = 0;
            uint64_t n;
            if (changes) {
                char *buffer = NULL;
                size_t length = 0;
                FILE *mem = open_memstream(&buffer, &length);
                if (!mem) goto write_error;
                n = emit_pair_changes(mem, a, ifc_record_at(a, ai), b, ifc_record_at(b, bi),
                                      &av, &bv, work, &remap_only, needed);
                int close_error = fclose(mem);
                if (n == UINT64_MAX || close_error) { free(buffer); goto write_error; }
                if (n && !remap_only) {
                    const uint8_t *suffix = (const uint8_t *)buffer + 2;
                    while (suffix < (const uint8_t *)buffer + length && is_digit(*suffix)) suffix++;
                    duplicate_entry *e = duplicate_slot(&duplicates, 'M', suffix,
                                                         length - (size_t)(suffix - (const uint8_t *)buffer));
                    if (e->has_first) {
                        int h = fprintf(out, "#=%u,^%u\n", ifc_record_at(a, ai)->id, e->first_id);
                        free(buffer);
                        if (h < 0) goto write_error;
                        n = (uint64_t)h;
                    } else {
                        e->first_id = ifc_record_at(a, ai)->id; e->has_first = 1;
                        e->owner = (uint8_t *)buffer;
                        if (fwrite(buffer, 1, length, out) != length) goto write_error;
                        n = length;
                    }
                } else {
                    if (n && fwrite(buffer, 1, length, out) != length) { free(buffer); goto write_error; }
                    free(buffer);
                    n = length;
                }
            } else n = emit_pair(out, a, ifc_record_at(a, ai), b, ifc_record_at(b, bi));
            if (n == UINT64_MAX) goto write_error;
            bytes += n; if (n) modified++; else unchanged++;
            av.matched[ai] = bv.matched[bi] = 1;
        }
    }
    for (uint64_t k = 0; k < a->n_records; k++) if (!av.matched[k]) {
        uint64_t n = changes ? emit_record_dedup(out, '-', a, ifc_record_at(a, k), &duplicates)
                             : emit_record(out, '-', a, ifc_record_at(a, k));
        if (n == UINT64_MAX) goto write_error;
        bytes += n; removed++;
    }
    for (uint64_t k = 0; k < b->n_records; k++) if (!bv.matched[k]) {
        uint64_t n = changes ? emit_record_dedup(out, '+', b, ifc_record_at(b, k), &duplicates)
                             : emit_record(out, '+', b, ifc_record_at(b, k));
        if (n == UINT64_MAX) goto write_error;
        bytes += n; added++;
        if (changes) mark_new_references(b, &bv, ifc_record_at(b, k), needed);
    }
    if (changes) for (uint64_t k = 0; k < b->n_records; k++) if (needed[k]) {
        uint32_t mate = bv.mate[k];
        int h = fprintf(out, "@=%u,%u\n", ifc_record_at(b, k)->id, ifc_record_at(a, mate)->id);
        if (h < 0) goto write_error;
        bytes += (uint64_t)h;
    }
    if (fflush(out)) goto write_error;
    if (outpath && fclose(out)) { out = NULL; goto write_error; }
    fprintf(stderr, "ifcdiff2: unchanged %llu, modified %llu, removed %llu, added %llu; output %llu bytes; %.3f s\n",
            (unsigned long long)unchanged, (unsigned long long)modified, (unsigned long long)removed,
            (unsigned long long)added, (unsigned long long)bytes, now() - t0);
    free_duplicates(&duplicates); free_hunk_work(work); free(needed); free_side(&av); free_side(&bv); ifc_close(a); ifc_close(b); return 0;
write_error:
    fprintf(stderr, "ifcdiff2: output write failed\n");
    if (outpath && out) fclose(out);
    free_duplicates(&duplicates); free_hunk_work(work); free(needed); free_side(&av); free_side(&bv); ifc_close(a); ifc_close(b); return 1;
}
