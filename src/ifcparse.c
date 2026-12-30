//
// Copyright (c) 2026 DVV
// Revision: 0.13
// SPDX-License-Identifier: MPL-2.0
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//

#define _GNU_SOURCE
#include "ifcstore.h"
#include "ifcroot_types.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <omp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define IFC_AVX2_SCAN 1
#endif

#define SLACK (1u << 20)
#define DEFAULT_CHUNK (4u << 20)

int ifc_default_threads(const char *path, int limit) {
    int threads = omp_get_max_threads();
    if (threads < 1) threads = 1;
    if (limit > 0 && threads > limit) threads = limit;
    struct stat st;
    if (!stat(path, &st) && st.st_size >= 0) {
        uint64_t chunks = st.st_size ? 1 + ((uint64_t)st.st_size - 1) / DEFAULT_CHUNK : 1;
        if (chunks < (uint64_t)threads) threads = (int)chunks;
    }
    return threads;
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
static void die(const char *msg) {
    fprintf(stderr, "ifcparse: %s: %s\n", msg, strerror(errno));
    exit(1);
}
static size_t page_round(size_t n) {
    size_t p = (size_t)sysconf(_SC_PAGESIZE);
    return n ? (n + p - 1) / p * p : p;
}
static void *reserve(size_t n, int hugepages) {
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) die("cannot reserve RAM");
    if (hugepages == 1) madvise(p, n, MADV_NOHUGEPAGE);
    if (hugepages == 2) madvise(p, n, MADV_HUGEPAGE);
    return p;
}
static uint8_t *load_file(const char *path, size_t *len, int threads) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) { fprintf(stderr, "ifcparse: %s: %s\n", path, strerror(errno)); return NULL; }
    struct stat st;
    if (fstat(fd, &st) || st.st_size < 0) die(path);
    size_t n = (size_t)st.st_size;
    uint8_t *buf = reserve(n + IFC_SRC_PAD, 0);
    int failed = 0;
    #pragma omp parallel for num_threads(threads) schedule(static, 1)
    for (int t = 0; t < threads; t++) {
        size_t a = n / (size_t)threads * (size_t)t;
        size_t b = t + 1 < threads ? n / (size_t)threads * (size_t)(t + 1) : n;
        while (a < b) {
            ssize_t got = pread(fd, buf + a, b - a, (off_t)a);
            if (got <= 0) { __atomic_store_n(&failed, 1, __ATOMIC_RELAXED); break; }
            a += (size_t)got;
        }
    }
    if (failed) { close(fd); munmap(buf, n + IFC_SRC_PAD); fprintf(stderr, "ifcparse: %s: read failed\n", path); return NULL; }
    close(fd);
    *len = n;
    return buf;
}
static inline int digit(uint8_t c) { return (unsigned)(c - '0') < 10; }
static inline int alpha(uint8_t c) { return (unsigned)((c | 32) - 'a') < 26 || c == '_'; }
static inline int name_char(uint8_t c) { return alpha(c) || digit(c); }
static const uint8_t *skip_space(const uint8_t *p, const uint8_t *lim) {
    while (p < lim) {
        if (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++;
        else if (*p == '/' && p + 1 < lim && p[1] == '*') {
            p += 2;
            while (p + 1 < lim && !(p[0] == '*' && p[1] == '/')) p++;
            if (p + 1 >= lim) return lim;
            p += 2;
        } else break;
    }
    return p;
}
static const uint8_t *statement_end_scalar(const uint8_t *p, const uint8_t *lim) {
    while (p < lim) {
        if (*p == ';') return p;
        if (*p == '\'') {
            p++;
            for (;;) {
                const uint8_t *q = memchr(p, '\'', (size_t)(lim - p));
                if (!q) return lim;
                p = q + 1;
                if (p >= lim || *p != '\'') break;
                p++;
            }
        } else if (*p == '/' && p + 1 < lim && p[1] == '*') {
            p += 2;
            while (p + 1 < lim && !(p[0] == '*' && p[1] == '/')) p++;
            if (p + 1 >= lim) return lim;
            p += 2;
        } else p++;
    }
    return lim;
}
#ifdef IFC_AVX2_SCAN
__attribute__((target("avx2,pclmul")))
static inline uint64_t mask_eq(__m256i lo, __m256i hi, char ch) {
    const __m256i value = _mm256_set1_epi8(ch);
    uint32_t a = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(lo, value));
    uint32_t b = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(hi, value));
    return (uint64_t)a | ((uint64_t)b << 32);
}

/* The AVX2 prototype scans 64 bytes at a time. Return the first semicolon
 * outside quoted strings and comments, without storing a separate ends list.
 * IFC_SRC_PAD makes tail loads safe; valid masks ignore bytes beyond lim. */
__attribute__((target("avx2,pclmul"), noinline))
static const uint8_t *statement_end_avx2(const uint8_t *p, const uint8_t *lim) {
    uint64_t in_string = 0;
    while (p < lim) {
        size_t remaining = (size_t)(lim - p);
        uint64_t valid = remaining >= 64 ? UINT64_MAX : (1ULL << remaining) - 1;
        __m256i lo = _mm256_loadu_si256((const __m256i *)p);
        __m256i hi = _mm256_loadu_si256((const __m256i *)(p + 32));
        uint64_t quotes = mask_eq(lo, hi, '\'') & valid;
        uint64_t semis = mask_eq(lo, hi, ';') & valid;
        uint64_t inside = in_string;
        if (quotes) {
            __m128i parity = _mm_clmulepi64_si128(_mm_cvtsi64_si128((long long)quotes),
                                                    _mm_set1_epi8((char)0xff), 0);
            inside ^= (uint64_t)_mm_cvtsi128_si64(parity);
        }
        uint64_t ends = semis & ~inside;
        uint64_t slashes = mask_eq(lo, hi, '/') & valid;
        if (slashes) {
            __m256i next_lo = _mm256_loadu_si256((const __m256i *)(p + 1));
            __m256i next_hi = _mm256_loadu_si256((const __m256i *)(p + 33));
            uint64_t open = slashes & mask_eq(next_lo, next_hi, '*') & ~inside;
            if (remaining <= 64) open &= valid >> 1;
            if (open) {
                unsigned at = (unsigned)__builtin_ctzll(open);
                uint64_t before = ends & ((1ULL << at) - 1);
                if (before) return p + __builtin_ctzll(before);
                p += at + 2;
                for (;;) {
                    const uint8_t *close = memchr(p, '*', (size_t)(lim - p));
                    if (!close || close + 1 >= lim) return lim;
                    if (close[1] == '/') { p = close + 2; break; }
                    p = close + 1;
                }
                in_string = 0;
                continue;
            }
        }
        if (ends) return p + __builtin_ctzll(ends);
        in_string = (uint64_t)((int64_t)inside >> 63);
        p += remaining >= 64 ? 64 : remaining;
    }
    return lim;
}

static int cpu_has_avx2_scan(void) {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("pclmul");
}
#endif

static inline const uint8_t *statement_end(const ifc_store *s, const uint8_t *p,
                                            const uint8_t *lim) {
#ifdef IFC_AVX2_SCAN
    if (s->fast_scan) return statement_end_avx2(p, lim);
#else
    (void)s;
#endif
    return statement_end_scalar(p, lim);
}
static int find_data(ifc_store *s) {
    const uint8_t *src = s->src, *lim = src + s->src_len, *p = src;
    while (p < lim) {
        p = skip_space(p, lim);
        const uint8_t *e = statement_end(s, p, lim);
        if (e >= lim) break;
        size_t n = (size_t)(e - p);
        while (n && (p[n - 1] == ' ' || p[n - 1] == '\n' || p[n - 1] == '\r' || p[n - 1] == '\t')) n--;
        if (n == 4 && memcmp(p, "DATA", 4) == 0) { s->data_start = (size_t)(e + 1 - src); break; }
        if (n > 11 && memcmp(p, "FILE_SCHEMA", 11) == 0) {
            const uint8_t *q = memchr(p, '\'', n);
            if (q) {
                const uint8_t *r = memchr(q + 1, '\'', (size_t)(p + n - q - 1));
                if (r && (size_t)(r - q - 1) < sizeof s->schema) {
                    memcpy(s->schema, q + 1, (size_t)(r - q - 1));
                    s->schema[r - q - 1] = 0;
                }
            }
        }
        p = e + 1;
    }
    if (!s->data_start) return 0;
    s->schema_bit = !strcmp(s->schema, "IFC2X3") ? 1 : !strcmp(s->schema, "IFC4") ? 2 :
                    (!strcmp(s->schema, "IFC4X3") || !strcmp(s->schema, "IFC4X3_ADD2")) ? 4 : 0;
    s->data_end = s->src_len;
    for (size_t i = s->src_len; i >= s->data_start + 6; i--)
        if (src[i - 6] == 'E' && memcmp(src + i - 6, "ENDSEC", 6) == 0) { s->data_end = i - 6; break; }
    return 1;
}
static size_t guess_boundary(const uint8_t *p, size_t from, size_t end) {
    while (from < end) {
        const uint8_t *s = memchr(p + from, ';', end - from);
        if (!s) return end;
        size_t k = (size_t)(s - p) + 1, start = k;
        while (k < end && (p[k] == ' ' || p[k] == '\t' || p[k] == '\r' || p[k] == '\n')) k++;
        if (k + 1 < end && p[k] == '#' && digit(p[k + 1])) {
            k++;
            while (k < end && digit(p[k])) k++;
            while (k < end && (p[k] == ' ' || p[k] == '\t')) k++;
            if (k < end && p[k] == '=') return start;
        }
        from = start;
    }
    return end;
}
int ifc_is_root_type(const uint8_t *name, size_t n, int schema_bit) {
    if (!schema_bit) return 0;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ (uint8_t)(name[i] >= 'a' && name[i] <= 'z' ? name[i] - 32 : name[i])) * 16777619u;
    size_t lo = 0, hi = sizeof(root_types) / sizeof(root_types[0]);
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (root_types[mid].hash < h) lo = mid + 1; else hi = mid;
    }
    if (lo >= sizeof(root_types) / sizeof(root_types[0]) || root_types[lo].hash != h ||
        !(root_types[lo].schemas & schema_bit) || strlen(root_types[lo].name) != n) return 0;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = name[i];
        if (c >= 'a' && c <= 'z') c -= 32;
        if (c != (uint8_t)root_types[lo].name[i]) return 0;
    }
    return 1;
}
static int guid_char(uint8_t c) {
    return digit(c) || (unsigned)(c - 'A') < 26 || (unsigned)(c - 'a') < 26 || c == '_' || c == '$';
}
static void parse_chunk(const ifc_store *s, ifc_chunk *c, int hugepages) {
    double t0 = now();
    size_t span = c->end - c->start + SLACK;
    c->capacity = page_round((span / 6 + 16) * sizeof(ifc_record));
    c->records = reserve(c->capacity, hugepages);
    const uint8_t *src = s->src, *lim = src + s->data_end;
    const uint8_t *hard = src + c->end + SLACK / 2;
    if (hard > lim) hard = lim;
    const uint8_t *p = src + c->start, *end = src + c->end, *after = p;
    while (p < end) {
        p = skip_space(p, lim);
        if (p >= end) break;
        if (*p == ';') { after = ++p; continue; }
        const uint8_t *e = statement_end(s, p, lim);
        if (e > hard) { c->overrun = 1; break; }
        const uint8_t *next = e < lim ? e + 1 : e;
        if (*p == '#') {
            if ((c->count + 1) * sizeof(ifc_record) > c->capacity) {
                size_t larger = c->capacity * 2;
                void *grown = mremap(c->records, c->capacity, larger, MREMAP_MAYMOVE);
                if (grown == MAP_FAILED) die("cannot grow record index");
                c->records = grown;
                c->capacity = larger;
            }
            ifc_record *r = &c->records[c->count++];
            r->start = (uint64_t)(p - src);
            if (next - p > UINT32_MAX) {
                fprintf(stderr, "ifcparse: record at byte %zu exceeds the 4 GB record-span limit\n", (size_t)(p - src));
                exit(1);
            }
            r->length = (uint32_t)(next - p);
            r->guid_delta = IFC_NO_GUID;
            r->flags = 0;
            uint64_t id = 0;
            const uint8_t *q = p + 1, *d0 = q;
            while (q < e && digit(*q)) {
                if (id <= UINT32_MAX) id = id * 10 + (*q - '0');
                q++;
            }
            if (q == d0 || id == 0 || q - d0 > 10 || id > UINT32_MAX) {
                if (q > d0 && (q - d0 > 10 || id > UINT32_MAX)) c->huge_ids++;
                id = 0;
                r->flags |= IFC_REC_MALFORMED;
            }
            r->id = (uint32_t)id;
            q = skip_space(q, e);
            if (q >= e || *q != '=') r->flags |= IFC_REC_MALFORMED;
            else {
                q = skip_space(q + 1, e);
                const uint8_t *name = q;
                if (q < e && alpha(*q)) {
                    while (q < e && name_char(*q)) q++;
                    int is_root = ifc_is_root_type(name, (size_t)(q - name), s->schema_bit);
                    q = skip_space(q, e);
                    if (q >= e || *q != '(') r->flags |= IFC_REC_MALFORMED;
                    else if (is_root) {
                        r->flags |= IFC_REC_ROOT;
                        c->roots++;
                        q = skip_space(q + 1, e);
                        if (q + 24 <= e && *q == '\'' && q[23] == '\'' && q[1] >= '0' && q[1] <= '3') {
                            int valid = 1;
                            for (int i = 1; i <= 22; i++) valid &= guid_char(q[i]);
                            if (valid) { r->guid_delta = (uint32_t)(q + 1 - p); c->guids++; }
                        }
                    }
                } else r->flags |= IFC_REC_MALFORMED;
            }
            if (e == lim) r->flags |= IFC_REC_MALFORMED;
            if (r->flags & IFC_REC_MALFORMED) {
                c->malformed++;
                if (!c->first_error) c->first_error = (size_t)(p - src);
            }
        } else {
            c->stray++;
            if (!c->first_error) c->first_error = (size_t)(p - src);
        }
        after = p = next;
    }
    c->exit_pos = (size_t)(after - src);
    c->seconds = now() - t0;
}
static void free_chunk(ifc_chunk *c) {
    if (c->records) munmap(c->records, c->capacity);
    c->records = NULL;
    c->count = c->capacity = 0;
    c->malformed = c->stray = c->huge_ids = c->roots = c->guids = 0;
    c->first_error = 0;
}
static void trim_chunk(ifc_chunk *c) {
    size_t used = page_round(c->count * sizeof(ifc_record));
    if (used < c->capacity) {
        void *p = mremap(c->records, c->capacity, used, 0);
        if (p == MAP_FAILED) die("cannot trim record index");
        c->records = p;
        c->capacity = used;
    }
}
ifc_store *ifc_open(const char *path, const ifc_options *opt) {
    int threads = opt->threads > 0 ? opt->threads : ifc_default_threads(path, 0);
    ifc_store *s = calloc(1, sizeof *s);
    if (!s) die("out of memory");
#ifdef IFC_AVX2_SCAN
    s->fast_scan = !opt->scalar_scan && cpu_has_avx2_scan();
#endif
    double t0 = now();
    s->src = load_file(path, &s->src_len, threads);
    if (!s->src) { free(s); return NULL; }
    s->t_load = now() - t0;
    t0 = now();
    if (!find_data(s)) { fprintf(stderr, "ifcparse: %s: no DATA section\n", path); ifc_close(s); return NULL; }
    if (!s->schema_bit) {
        fprintf(stderr, "ifcparse: %s: unsupported FILE_SCHEMA '%s' for GlobalId indexing\n", path, s->schema);
        ifc_close(s);
        return NULL;
    }
    size_t len = s->data_end - s->data_start;
    size_t min_chunk = opt->min_chunk ? opt->min_chunk : DEFAULT_CHUNK;
    long want = (long)threads * (opt->chunks_per_thread > 0 ? opt->chunks_per_thread : 1);
    long fit = (long)(len / min_chunk);
    int n = (int)(want < fit ? want : fit);
    if (n < 1) n = 1;
    if (n > IFC_MAX_CHUNKS) n = IFC_MAX_CHUNKS;
    s->n_chunks = n;
    if (posix_memalign((void **)&s->chunks, 128, (size_t)n * sizeof *s->chunks)) die("out of memory");
    memset(s->chunks, 0, (size_t)n * sizeof *s->chunks);
    s->chunks[0].start = s->data_start;
    #pragma omp parallel for num_threads(threads) schedule(static, 1)
    for (int i = 1; i < n; i++) s->chunks[i].start = guess_boundary(s->src, s->data_start + len / (size_t)n * (size_t)i, s->data_end);
    for (int i = 0; i < n; i++) s->chunks[i].end = i + 1 < n ? s->chunks[i + 1].start : s->data_end;
    s->t_split = now() - t0;
    t0 = now();
    #pragma omp parallel for num_threads(threads) schedule(dynamic, 1)
    for (int i = 0; i < n; i++) parse_chunk(s, &s->chunks[i], opt->no_hugepages);
    s->t_parse = now() - t0;
    t0 = now();
    for (int i = 0; i < n - 1;) {
        ifc_chunk *a = &s->chunks[i];
        int j = i + 1;
        while (j < n && s->chunks[j].merged) j++;
        if (j == n) break;
        ifc_chunk *b = &s->chunks[j];
        if (!a->overrun && a->exit_pos == b->start) { i = j; continue; }
        free_chunk(a);
        free_chunk(b);
        a->end = b->end;
        b->start = b->end;
        b->exit_pos = b->end;
        b->merged = 1;
        parse_chunk(s, a, opt->no_hugepages);
        s->merges++;
    }
    s->t_repair = now() - t0;
    t0 = now();
    for (int i = 0; i < n; i++) {
        ifc_chunk *c = &s->chunks[i];
        trim_chunk(c);
        c->first_record = s->n_records;
        s->n_records += c->count;
        s->malformed += c->malformed;
        s->stray += c->stray;
        s->huge_ids += c->huge_ids;
        s->roots += c->roots;
        s->guids += c->guids;
    }
    /* Dense IDs need one 4-byte slot per STEP number. Very sparse IDs (as
     * emitted by some normalizers) use a 50%-full 8-byte open-address table. */
    uint64_t max_seen = 0;
    for (int i = 0; i < n; i++) {
        const ifc_chunk *c = &s->chunks[i];
        for (size_t j = 0; j < c->count; j++)
            if (c->records[j].id > max_seen) max_seen = c->records[j].id;
    }
    s->sparse_ids = max_seen > s->n_records * 4;
    if (s->sparse_ids) {
        s->n_id_slots = 16;
        while (s->n_id_slots < s->n_records * 2) s->n_id_slots *= 2;
        s->sparse_slots = reserve(s->n_id_slots * sizeof *s->sparse_slots, 0);
    } else {
        s->n_id_slots = (size_t)max_seen + 1;
        s->id_slots = reserve(s->n_id_slots * sizeof *s->id_slots, 0);
    }
    uint64_t dup = 0, out = 0, max_id = 0;
    #pragma omp parallel for num_threads(threads) schedule(dynamic, 1) reduction(+ : dup, out) reduction(max : max_id)
    for (int i = 0; i < n; i++) {
        const ifc_chunk *c = &s->chunks[i];
        for (size_t j = 0; j < c->count; j++) {
            uint32_t id = c->records[j].id;
            if (!id) continue;
            if (id > max_id) max_id = id;
            if (c->first_record + j >= UINT32_MAX) { out++; continue; }
            uint32_t index = (uint32_t)(c->first_record + j + 1);
            if (s->sparse_ids) {
                size_t pos = (size_t)(id * 2654435761u) & (s->n_id_slots - 1);
                uint64_t value = ((uint64_t)id << 32) | index;
                for (;;) {
                    uint64_t current = __atomic_load_n(&s->sparse_slots[pos], __ATOMIC_RELAXED);
                    if (!current) {
                        uint64_t empty = 0;
                        if (__atomic_compare_exchange_n(&s->sparse_slots[pos], &empty, value, 0,
                                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) break;
                    } else if ((uint32_t)(current >> 32) == id) {
                        __atomic_store_n(&s->sparse_slots[pos], value, __ATOMIC_RELAXED);
                        dup++;
                        break;
                    } else pos = (pos + 1) & (s->n_id_slots - 1);
                }
            } else {
                uint32_t previous = __atomic_exchange_n(&s->id_slots[id], index, __ATOMIC_RELAXED);
                dup += previous != 0;
            }
        }
    }
    s->dup_ids = dup;
    s->out_of_range_ids = out + s->huge_ids;
    s->max_id = max_id;
    s->t_index = now() - t0;
    return s;
}
const ifc_record *ifc_record_at(const ifc_store *s, uint64_t n) {
    if (n >= s->n_records) return NULL;
    int lo = 0, hi = s->n_chunks;
    while (lo + 1 < hi) {
        int mid = lo + (hi - lo) / 2;
        if (s->chunks[mid].first_record <= n) lo = mid; else hi = mid;
    }
    return &s->chunks[lo].records[n - s->chunks[lo].first_record];
}
const ifc_record *ifc_by_id(const ifc_store *s, uint64_t id) {
    uint32_t index = ifc_index_for_id(s, id);
    return index ? ifc_record_at(s, index - 1) : NULL;
}
void ifc_close(ifc_store *s) {
    if (!s) return;
    if (s->src) munmap(s->src, s->src_len + IFC_SRC_PAD);
    for (int i = 0; i < s->n_chunks; i++) free_chunk(&s->chunks[i]);
    free(s->chunks);
    if (s->id_slots) munmap(s->id_slots, s->n_id_slots * sizeof *s->id_slots);
    if (s->sparse_slots) munmap(s->sparse_slots, s->n_id_slots * sizeof *s->sparse_slots);
    free(s);
}
