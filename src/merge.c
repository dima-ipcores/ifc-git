//
// Copyright (c) 2026 DVV
// Revision: 0.12
// SPDX-License-Identifier: MPL-2.0
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Three-way IFC merge using in-RAM ifcdiff2 deltas and the patch engine.
//

#define IFCPATCH2_LIBRARY
#include "patch.c"
#include <sys/wait.h>

static size_t conflicts;
static void merge_conflict(const char *fmt, ...) {
    if (conflicts < 20) {
        va_list ap; va_start(ap,fmt);
        fputs("ifcmerge2: conflict: ",stderr);
        vfprintf(stderr,fmt,ap); fputc('\n',stderr);
        va_end(ap);
    }
    conflicts++;
}
static char *diff_program(void) {
    char path[PATH_MAX];
    ssize_t n=readlink("/proc/self/exe",path,sizeof(path)-1);
    if (n<0 || (size_t)n>=sizeof(path)-16) fail("cannot find executable directory");
    path[n]=0;
    char *slash=strrchr(path,'/');
    if (!slash) fail("cannot find executable directory");
    strcpy(slash+1,"ifcdiff2");
    if (access(path,X_OK)) fail("build/ifcdiff2 is required beside ifcmerge2");
    char *result=strdup(path);
    if (!result) fail("out of memory");
    return result;
}
static char *diff_in_ram(const char *bin, const char *base, const char *side,
                         int threads, size_t *length) {
    int fds[2]; if (pipe(fds)) fail("pipe failed: %s",strerror(errno));
    pid_t pid=fork(); if (pid<0) fail("fork failed: %s",strerror(errno));
    if (!pid) {
        close(fds[0]);
        if (dup2(fds[1],STDOUT_FILENO)<0) _exit(127);
        close(fds[1]);
        char count[16]; snprintf(count,sizeof(count),"%d",threads);
        char *args[]={(char *)bin,(char *)base,(char *)side,"--threads",count,NULL};
        execv(bin,args); _exit(127);
    }
    close(fds[1]);
    Buf data={0}; char chunk[65536]; ssize_t got;
    while ((got=read(fds[0],chunk,sizeof(chunk)))>0) add(&data,chunk,(size_t)got);
    if (got<0) fail("reading diff failed: %s",strerror(errno));
    close(fds[0]);
    int status;
    if (waitpid(pid,&status,0)<0 || !WIFEXITED(status) || WEXITSTATUS(status))
        fail("comparison with %s failed",side);
    data.v=resize(data.v,&data.cap,data.n+1,1);
    data.v[data.n]=0; *length=data.n; return data.v;
}
static void prepare_side(Patch *p, uint64_t first_id) {
    p->next_id=first_id;
    for (size_t i=0;i<p->nd;i++) {
        Addition *a=&p->additions[i]; a->out=(uint32_t)p->next_id++;
        put(&p->refs,a->id,a->out);
    }
    for (size_t i=0;i<p->na;i++) if (p->actions[i].kind==EDIT) render_edit(p,&p->actions[i]);
    for (size_t i=0;i<p->nd;i++) render_addition(p,&p->additions[i]);
}
static void copy_action(Patch *merged, const Action *src) {
    Action *dst=new_action(merged,src->id,src->kind,src->h,src->nh);
    dst->text=src->text; dst->len=src->len;
}
static int compare_hunks(const void *a, const void *b) {
    const Hunk *x=a,*y=b;
    return x->pos<y->pos?-1:x->pos>y->pos?1:0;
}
static void merge_actions(Patch *merged, const Action *ours, const Action *theirs) {
    uint32_t id=ours?ours->id:theirs->id;
    if (!ours || ours->kind==KEEP) {
        if (theirs && theirs->kind!=KEEP) copy_action(merged,theirs);
        return;
    }
    if (!theirs || theirs->kind==KEEP) { copy_action(merged,ours); return; }
    if (ours->kind==REMOVE && theirs->kind==REMOVE) {
        copy_action(merged,ours); return;
    }
    if (ours->kind!=EDIT || theirs->kind!=EDIT) {
        merge_conflict("base record #%" PRIu32 " is deleted on one side and edited on the other",id);
        return;
    }
    if (ours->len==theirs->len && !memcmp(ours->text,theirs->text,ours->len)) {
        copy_action(merged,ours); return;
    }
    size_t count=ours->nh+theirs->nh;
    Hunk *h=mem(count*sizeof(Hunk));
    memcpy(h,ours->h,ours->nh*sizeof(Hunk));
    memcpy(h+ours->nh,theirs->h,theirs->nh*sizeof(Hunk));
    qsort(h,count,sizeof(Hunk),compare_hunks);
    for (size_t i=1;i<count;i++) {
        if (h[i].pos==h[i-1].pos || h[i].pos<h[i-1].pos+h[i-1].no) {
            merge_conflict("overlapping edits to base record #%" PRIu32,id);
            free(h); return;
        }
    }
    Action *dst=new_action(merged,id,EDIT,h,count);
    render_edit(merged,dst);
}
static void validate_merged_refs(Patch *p) {
    for (uint64_t i=0;i<p->base->n_records;i++) {
        const ifc_record *r=ifc_record_at(p->base,i);
        Action *a=action(p,r->id); if (a && a->kind==REMOVE) continue;
        const char *s=a && a->kind==EDIT?a->text:(char *)ifc_record_text(p->base,r);
        size_t n=a && a->kind==EDIT?a->len:r->length;
        validate_refs(p,s,n,r->id);
    }
    for (size_t i=0;i<p->nd;i++) {
        Addition *a=&p->additions[i]; validate_refs(p,a->text,a->len,a->out);
    }
}
static const char *skip_blank(const char *p, const char *end) {
    for (;;) {
        while (p<end && isspace((unsigned char)*p)) p++;
        if (p+1<end && p[0]=='/' && p[1]=='*') {
            p+=2; while (p+1<end && !(p[0]=='*' && p[1]=='/')) p++;
            if (p+1>=end) return end;
            p+=2;
        } else return p;
    }
}
/* 0: nonroot, 1: valid root GUID, -1: root with invalid/missing GUID. */
static int rendered_guid(Patch *p, const char *s, size_t n, char guid[22]) {
    const char *q=s,*end=s+n;
    if (q>=end || *q++!='#') return -1;
    while (q<end && isdigit((unsigned char)*q)) q++;
    q=skip_blank(q,end); if (q>=end || *q++!='=') return -1;
    q=skip_blank(q,end); const char *name=q;
    while (q<end && (isalnum((unsigned char)*q) || *q=='_')) q++;
    if (!ifc_is_root_type((const uint8_t *)name,(size_t)(q-name),p->base->schema_bit)) return 0;
    q=skip_blank(q,end); if (q>=end || *q++!='(') return -1;
    q=skip_blank(q,end);
    if (q>=end || *q++!='\'' || end-q<23 || q[22]!='\'') return -1;
    if (q[0]<'0' || q[0]>'3') return -1;
    for (int i=1;i<22;i++)
        if (!isalnum((unsigned char)q[i]) && q[i]!='_' && q[i]!='$') return -1;
    memcpy(guid,q,22); return 1;
}
typedef struct { char guid[22]; uint32_t id; } GuidSlot;
static void guid_insert(GuidSlot *slots, size_t cap, const char guid[22], uint32_t id) {
    uint64_t h=1469598103934665603ULL;
    for (int i=0;i<22;i++) h=(h^(uint8_t)guid[i])*1099511628211ULL;
    size_t k=(size_t)h&(cap-1);
    while (slots[k].id) {
        if (!memcmp(slots[k].guid,guid,22)) {
            merge_conflict("duplicate GlobalId in output records #%" PRIu32 " and #%" PRIu32,
                           slots[k].id,id);
            return;
        }
        k=(k+1)&(cap-1);
    }
    memcpy(slots[k].guid,guid,22); slots[k].id=id;
}
static void validate_guids(Patch *p) {
    uint64_t need=p->base->roots+p->na+p->nd+16;
    if (need>SIZE_MAX/4) fail("too many root records");
    size_t cap=32; while (cap<need*2) cap*=2;
    GuidSlot *slots=calloc(cap,sizeof(GuidSlot));
    if (!slots) fail("out of memory for GlobalId validation");
    char guid[22];
    for (uint64_t i=0;i<p->base->n_records;i++) {
        const ifc_record *r=ifc_record_at(p->base,i);
        Action *a=action(p,r->id); if (a && a->kind==REMOVE) continue;
        int kind=0;
        if (a && a->kind==EDIT) kind=rendered_guid(p,a->text,a->len,guid);
        else if (r->flags&IFC_REC_ROOT) {
            const uint8_t *g=ifc_record_guid(p->base,r);
            if (!g) kind=-1;
            else { memcpy(guid,g,22); kind=1; }
        }
        if (kind<0) merge_conflict("invalid GlobalId in output record #%" PRIu32,r->id);
        else if (kind>0) guid_insert(slots,cap,guid,r->id);
    }
    for (size_t i=0;i<p->nd;i++) {
        Addition *a=&p->additions[i];
        int kind=rendered_guid(p,a->text,a->len,guid);
        if (kind<0) merge_conflict("invalid GlobalId in added output record #%" PRIu32,a->out);
        else if (kind>0) guid_insert(slots,cap,guid,a->out);
    }
    free(slots);
}
int main(int argc, char **argv) {
    utility_name="ifcmerge2";
    const char *base=NULL,*ours=NULL,*theirs=NULL,*out=NULL;
    int threads=0, output_fd=-1;
    for (int i=1;i<argc;i++) {
        if (!strcmp(argv[i],"--output") && i+1<argc) out=argv[++i];
        else if (!strcmp(argv[i],"--output-fd") && i+1<argc) {
            char *end; long n=strtol(argv[++i],&end,10);
            if (*end || n<0 || n>INT_MAX) fail("invalid output fd");
            output_fd=(int)n;
        }
        else if (!strcmp(argv[i],"--threads") && i+1<argc) {
            char *end; long n=strtol(argv[++i],&end,10);
            if (*end || n<1 || n>4096) fail("invalid thread count");
            threads=(int)n;
        } else if (argv[i][0]=='-') fail("unknown option: %s",argv[i]);
        else if (!base) base=argv[i];
        else if (!ours) ours=argv[i];
        else if (!theirs) theirs=argv[i];
        else fail("too many arguments");
    }
    if (!base || !ours || !theirs || (!!out==(output_fd>=0)))
        fail("usage: ifcmerge2 BASE.ifc OURS.ifc THEIRS.ifc (--output MERGED.ifc | --output-fd N) [--threads N]");
    struct stat st;
    if (out) {
        if (!lstat(out,&st)) fail("output already exists: %s",out);
        if (errno!=ENOENT) fail("cannot inspect output: %s",strerror(errno));
    }
    if (!threads) {
        threads=ifc_default_threads(base,16);
        int other=ifc_default_threads(ours,16);
        if (other>threads) threads=other;
        other=ifc_default_threads(theirs,16);
        if (other>threads) threads=other;
    }
    char *bin=diff_program();
    Patch left={0},right={0},merged={0};
    left.delta=diff_in_ram(bin,base,ours,threads,&left.size);
    right.delta=diff_in_ram(bin,base,theirs,threads,&right.size);
    ifc_options opt={.threads=threads};
    merged.base=ifc_open(base,&opt);
    if (!merged.base || merged.base->malformed || merged.base->stray ||
        merged.base->dup_ids || merged.base->out_of_range_ids)
        fail("cannot index valid base IFC");
    left.base=right.base=merged.base;
    parse(&left); parse(&right);
    if (merged.base->max_id+left.nd+right.nd>UINT32_MAX) fail("no free STEP IDs");
    prepare_side(&left,merged.base->max_id+1);
    prepare_side(&right,merged.base->max_id+left.nd+1);
    merged.next_id=merged.base->max_id+left.nd+right.nd+1;
    if (left.header_new && right.header_new) {
        if (left.header_new_len==right.header_new_len &&
            !memcmp(left.header_new,right.header_new,left.header_new_len)) {
            merged.header_new=left.header_new; merged.header_new_len=left.header_new_len;
        } else merge_conflict("IFC header changed differently on both sides");
    } else if (left.header_new || right.header_new) {
        Patch *src=left.header_new?&left:&right;
        merged.header_new=src->header_new; merged.header_new_len=src->header_new_len;
    }
    for (size_t i=0;i<left.na;i++) merge_actions(&merged,&left.actions[i],action(&right,left.actions[i].id));
    for (size_t i=0;i<right.na;i++) if (!action(&left,right.actions[i].id))
        merge_actions(&merged,NULL,&right.actions[i]);
    merged.nd=left.nd+right.nd;
    merged.additions=mem(merged.nd*sizeof(Addition));
    if (left.nd) memcpy(merged.additions,left.additions,left.nd*sizeof(Addition));
    if (right.nd) memcpy(merged.additions+left.nd,right.additions,right.nd*sizeof(Addition));
    if (!conflicts) validate_guids(&merged);
    if (conflicts) fail("%zu conflict(s); no output written",conflicts);
    validate_merged_refs(&merged);
    if (out) write_output(&merged,out); else write_fd(&merged,output_fd);
    fprintf(stderr,"ifcmerge2: merged %zu base actions and %zu additions into %s\n",
            merged.na,merged.nd,out?out:"output fd");
    free(bin); return 0;
}
