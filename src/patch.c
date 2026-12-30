//
// Copyright (c) 2026 DVV
// Revision: 0.11
// SPDX-License-Identifier: MPL-2.0
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Apply compact ifcdiff2 deltas to a source-backed IFC model.
//

#include "ifcstore.h"
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct { uint32_t key, value; } Slot;
typedef struct { Slot *v; size_t cap, used; } Map;
typedef struct { size_t pos; char *old, *new; size_t no, nn; Map *refs; } Hunk;
enum { EDIT=1, REMOVE=2, KEEP=3 };
typedef struct { uint32_t id; int kind; Hunk *h; size_t nh; char *text; size_t len; } Action;
typedef struct { uint32_t id, out; char *payload, *text; size_t np, len; } Addition;
typedef struct { size_t lo, hi; Map *refs; } Span;
typedef struct { char *v; size_t n, cap; } Buf;
typedef struct {
    ifc_store *base; char *delta; size_t size, offset, line;
    char *header_new; size_t header_new_len;
    Map actions_by_id, additions_by_id, refs;
    Action *actions; size_t na, ca;
    Addition *additions; size_t nd, cd;
    uint64_t next_id;
} Patch;

static char *pending_output;
static const char *utility_name="ifcpatch2";
static void remove_pending_output(void) {
    if (pending_output) unlink(pending_output);
}
static void fail(const char *fmt, ...) {
    va_list ap; va_start(ap,fmt);
    fprintf(stderr,"%s: ",utility_name); vfprintf(stderr,fmt,ap); fputc('\n',stderr);
    va_end(ap); exit(1);
}
static void *mem(size_t n) { void *v=malloc(n?n:1); if (!v) fail("out of memory"); return v; }
static void *resize(void *v, size_t *cap, size_t need, size_t width) {
    if (need<=*cap) return v;
    size_t n=*cap?*cap:16;
    while (n<need) { if (n>SIZE_MAX/2) fail("allocation overflow"); n*=2; }
    if (n>SIZE_MAX/width) fail("allocation overflow");
    v=realloc(v,n*width); if (!v) fail("out of memory"); *cap=n; return v;
}
static size_t slot(Map *m, uint32_t key) {
    size_t p=(size_t)(key*2654435761u)&(m->cap-1);
    while (m->v[p].key && m->v[p].key!=key) p=(p+1)&(m->cap-1);
    return p;
}
static uint32_t get(Map *m, uint32_t key) {
    return m->cap && key ? m->v[slot(m,key)].value : 0;
}
static void put(Map *m, uint32_t key, uint32_t value) {
    if (!key || !value || get(m,key)) fail("duplicate/invalid mapping for #%" PRIu32,key);
    if (!m->cap || (m->used+1)*10>=m->cap*7) {
        Map prev=*m; m->cap=prev.cap?prev.cap*2:32;
        m->v=calloc(m->cap,sizeof(Slot)); if (!m->v) fail("out of memory");
        m->used=0;
        for (size_t i=0;i<prev.cap;i++) if (prev.v[i].key) {
            m->v[slot(m,prev.v[i].key)]=prev.v[i]; m->used++;
        }
        free(prev.v);
    }
    m->v[slot(m,key)]=(Slot){key,value}; m->used++;
}
static void add(Buf *b, const void *p, size_t n) {
    if (n>SIZE_MAX-b->n) fail("record too large");
    b->v=resize(b->v,&b->cap,b->n+n,1);
    memcpy(b->v+b->n,p,n); b->n+=n;
}
static void add_id(Buf *b, uint32_t id) {
    char s[16]; int n=snprintf(s,sizeof(s),"#%" PRIu32,id); add(b,s,(size_t)n);
}
static uint32_t number(char **p) {
    char *s=*p; uint64_t v=0;
    if (!isdigit((unsigned char)*s)) fail("expected STEP number");
    while (isdigit((unsigned char)*s)) {
        v=v*10+(unsigned)(*s++-'0'); if (v>UINT32_MAX) fail("STEP number out of range");
    }
    *p=s; if (!v) fail("STEP number zero"); return (uint32_t)v;
}
static size_t position(char **p) {
    char *s=*p; size_t v=0;
    if (!isdigit((unsigned char)*s)) fail("expected byte position");
    while (isdigit((unsigned char)*s)) {
        unsigned d=(unsigned)(*s++-'0');
        if (v>(SIZE_MAX-d)/10) fail("byte position overflow");
        v=v*10+d;
    }
    *p=s; return v;
}
static char *next_line(Patch *p) {
    if (p->offset>=p->size) fail("truncated delta at line %zu",p->line+1);
    size_t start=p->offset;
    while (p->offset<p->size && p->delta[p->offset]!='\n') p->offset++;
    if (p->offset==p->size) fail("delta line %zu lacks newline",p->line+1);
    p->delta[p->offset++]=0; p->line++;
    if (p->offset-start>=2 && p->delta[p->offset-2]=='\r') p->delta[p->offset-2]=0;
    return p->delta+start;
}
static int hex(char c) {
    if (c>='0' && c<='9') return c-'0';
    if (c>='A' && c<='F') return c-'A'+10;
    if (c>='a' && c<='f') return c-'a'+10;
    return -1;
}
static size_t unescape(char *s) {
    size_t r=0,w=0;
    while (s[r]) {
        if (s[r]!='\\') { s[w++]=s[r++]; continue; }
        char c=s[++r]; if (!c) fail("trailing escape"); r++;
        if (c=='n') s[w++]='\n';
        else if (c=='r') s[w++]='\r';
        else if (c=='t') s[w++]='\t';
        else if (c=='\\') s[w++]='\\';
        else if (c=='x' && s[r] && s[r+1] && hex(s[r])>=0 && hex(s[r+1])>=0) {
            s[w++]=(char)(hex(s[r])*16+hex(s[r+1])); r+=2;
        } else fail("invalid escape");
    }
    s[w]=0; return w;
}
static int header_schema_matches(const char *s, size_t n, const char *schema) {
    size_t schema_len=strlen(schema);
    if (n<5 || s[n-1]!=';') return 0;
    size_t end=n-1;
    while (end && isspace((unsigned char)s[end-1])) end--;
    if (end<4 || memcmp(s+end-4,"DATA",4)) return 0;
    for (size_t i=0;i<n;) {
        if (s[i]=='\'') {
            i++;
            while (i<n) if (s[i++]=='\'') {
                if (i<n && s[i]=='\'') i++;
                else break;
            }
            continue;
        }
        if (s[i]=='"') {
            i++; while (i<n && s[i]!='"') i++;
            if (i<n) i++;
            continue;
        }
        if (i+1<n && s[i]=='/' && s[i+1]=='*') {
            i+=2;
            while (i+1<n && !(s[i]=='*' && s[i+1]=='/')) i++;
            if (i+1>=n) return 0;
            i+=2; continue;
        }
        if (i+11<=n && !memcmp(s+i,"FILE_SCHEMA",11) &&
            (i==0 || !isalnum((unsigned char)s[i-1])) &&
            (i+11==n || !isalnum((unsigned char)s[i+11]))) {
            for (size_t j=i+11;j<n && s[j]!=';';j++) if (s[j]=='\'') {
                size_t start=++j;
                while (j<n && s[j]!='\'') j++;
                return j<n && j-start==schema_len && !memcmp(s+start,schema,schema_len);
            }
            return 0;
        }
        i++;
    }
    return 0;
}
static const ifc_record *base_record(Patch *p, uint32_t id) {
    const ifc_record *r=ifc_by_id(p->base,id);
    if (!r) fail("base record #%" PRIu32 " is absent",id);
    return r;
}
static Action *action(Patch *p, uint32_t id) {
    uint32_t n=get(&p->actions_by_id,id); return n?&p->actions[n-1]:NULL;
}
static Action *new_action(Patch *p, uint32_t id, int kind, Hunk *h, size_t nh) {
    if (action(p,id)) fail("multiple operations on base #%" PRIu32,id);
    base_record(p,id);
    if (p->na>=UINT32_MAX) fail("too many actions");
    p->actions=resize(p->actions,&p->ca,p->na+1,sizeof(Action));
    Action *a=&p->actions[p->na++]; *a=(Action){.id=id,.kind=kind,.h=h,.nh=nh};
    put(&p->actions_by_id,id,(uint32_t)p->na); return a;
}
static Addition *addition(Patch *p, uint32_t id) {
    uint32_t n=get(&p->additions_by_id,id); return n?&p->additions[n-1]:NULL;
}
static void new_addition(Patch *p, uint32_t id, char *payload, size_t np) {
    if (addition(p,id) || get(&p->refs,id)) fail("duplicate new-file #%" PRIu32,id);
    if (p->nd>=UINT32_MAX) fail("too many additions");
    p->additions=resize(p->additions,&p->cd,p->nd+1,sizeof(Addition));
    p->additions[p->nd++]=(Addition){.id=id,.payload=payload,.np=np};
    put(&p->additions_by_id,id,(uint32_t)p->nd);
}
static size_t body_offset(const char *s, size_t n, uint32_t id) {
    if (!n || s[0]!='#') fail("invalid full-record payload");
    char *q=(char *)s+1; uint32_t found=number(&q);
    if (found!=id || (size_t)(q-s)>=n || *q!='=') fail("full-record payload ID mismatch");
    if (s[n-1]!=';') fail("full-record payload lacks semicolon");
    return (size_t)(q-s+1);
}
static void validate_removal(Patch *p, Action *a, const char *payload, size_t np, uint32_t first) {
    const ifc_record *r=base_record(p,a->id);
    const char *old=(const char *)ifc_record_text(p->base,r);
    size_t ro=body_offset(old,r->length,a->id);
    size_t po=body_offset(payload,np,first?first:a->id);
    if (r->length-ro!=np-po || memcmp(old+ro,payload+po,np-po))
        fail("removal payload differs from base #%" PRIu32,a->id);
}
static void parse(Patch *p) {
    while (p->offset<p->size) {
        char *s=next_line(p),*q;
        if (!strcmp(s,"!HEADER")) {
            if (p->line!=1 || p->header_new) fail("header delta must appear once at the beginning");
            char *old=next_line(p),*new=next_line(p);
            if (old[0]!='-' || new[0]!='+') fail("expected header -/+ pair");
            size_t no=unescape(old+1), nn=unescape(new+1);
            if (no!=p->base->data_start || memcmp(old+1,p->base->src,no))
                fail("header delta does not match base IFC");
            if (!header_schema_matches(new+1,nn,p->base->schema))
                fail("header delta has a different or invalid schema/DATA section");
            p->header_new=new+1; p->header_new_len=nn;
            continue;
        }
        if (s[0]=='@' && s[1]=='=') {
            q=s+2; uint32_t new_id=number(&q);
            if (*q++!=',') fail("bad mapping at line %zu",p->line);
            uint32_t old_id=number(&q);
            if (*q || addition(p,new_id)) fail("bad mapping at line %zu",p->line);
            base_record(p,old_id); put(&p->refs,new_id,old_id); continue;
        }
        if (s[0]!='#' || s[1]!='=') fail("bad delta line %zu",p->line);
        q=s+2; uint32_t id=number(&q);
        if (*q++!=',') fail("bad operation at line %zu",p->line);
        if (*q=='@' && !q[1]) { new_action(p,id,KEEP,NULL,0); continue; }
        if (*q=='^') {
            q++; uint32_t first=number(&q);
            if (*q) fail("bad edit alias at line %zu",p->line);
            Action *original=action(p,first);
            if (!original || original->kind!=EDIT) fail("missing edit alias #%" PRIu32,first);
            new_action(p,id,EDIT,original->h,original->nh); continue;
        }
        Hunk *h=NULL; size_t nh=0,cap=0;
        for (;;) {
            h=resize(h,&cap,nh+1,sizeof(Hunk));
            h[nh++]=(Hunk){.pos=position(&q)};
            if (!*q) break;
            if (*q++!=',') fail("bad position list at line %zu",p->line);
        }
        for (size_t i=0;i<nh;i++) {
            char *old=next_line(p),*new=next_line(p);
            if (old[0]!='-' || new[0]!='+') fail("expected -/+ pair at line %zu",p->line);
            h[i].old=old+1; h[i].new=new+1;
            h[i].no=unescape(old+1); h[i].nn=unescape(new+1);
            h[i].refs=&p->refs;
        }
        if (nh==1 && h[0].pos==0 && h[0].no==0) {
            if (h[0].nn>1 && h[0].new[0]=='@') {
                q=h[0].new+1; uint32_t first=number(&q);
                if (*q) fail("bad addition alias");
                Addition *orig=addition(p,first);
                if (!orig) fail("missing addition alias #%" PRIu32,first);
                new_addition(p,id,orig->payload,orig->np);
            } else {
                body_offset(h[0].new,h[0].nn,id);
                new_addition(p,id,h[0].new,h[0].nn);
            }
            free(h); continue;
        }
        if (nh==1 && h[0].pos==0 && h[0].nn==0) {
            uint32_t first=0; char *payload=h[0].old; size_t np=h[0].no;
            if (np>1 && payload[0]=='@') {
                q=payload+1; first=number(&q); if (*q) fail("bad removal alias");
                Action *orig=action(p,first);
                if (!orig || orig->kind!=REMOVE) fail("missing removal alias #%" PRIu32,first);
                payload=orig->h[0].old; np=orig->h[0].no;
                if (payload[0]=='@') fail("chained removal alias");
            }
            Action *a=new_action(p,id,REMOVE,h,nh);
            validate_removal(p,a,payload,np,first); continue;
        }
        new_action(p,id,EDIT,h,nh);
    }
}
/* Only a # token beginning inside a new fragment needs new-file ID translation. */
static void translate(Patch *p, const char *src, size_t n, Span *sp, size_t ns, Buf *out) {
    size_t i=0,si=0;
    while (i<n) {
        size_t start=i;
        if (src[i]=='\'') {
            i++; int closed=0;
            while (i<n) if (src[i++]=='\'') { if (i<n && src[i]=='\'') i++; else { closed=1; break; } }
            if (!closed) fail("unterminated STEP string");
            add(out,src+start,i-start); continue;
        }
        if (src[i]=='"') {
            i++; while (i<n && src[i]!='"') i++;
            if (i==n) fail("unterminated binary string");
            i++; add(out,src+start,i-start); continue;
        }
        if (i+1<n && src[i]=='/' && src[i+1]=='*') {
            i+=2; while (i+1<n && !(src[i]=='*' && src[i+1]=='/')) i++;
            if (i+1>=n) fail("unterminated comment");
            i+=2; add(out,src+start,i-start); continue;
        }
        if (src[i]=='#' && i+1<n && isdigit((unsigned char)src[i+1])) {
            i++; uint64_t id=0;
            while (i<n && isdigit((unsigned char)src[i])) {
                id=id*10+(unsigned)(src[i++]-'0');
                if (id>UINT32_MAX) fail("reference number out of range");
            }
            while (si<ns && sp[si].hi<=start) si++;
            if (si<ns && sp[si].lo<=start && start<sp[si].hi) {
                uint32_t target=get(sp[si].refs ? sp[si].refs : &p->refs,(uint32_t)id);
                if (!target) fail("no mapping for new-file reference #%" PRIu64,id);
                add_id(out,target);
            } else add(out,src+start,i-start);
            continue;
        }
        add(out,src+i++,1);
    }
}
static void render_edit(Patch *p, Action *a) {
    const ifc_record *r=base_record(p,a->id);
    const char *old=(const char *)ifc_record_text(p->base,r);
    size_t cursor=0; Buf raw={0},out={0}; Span *sp=mem(a->nh*sizeof(Span));
    for (size_t k=0;k<a->nh;k++) {
        Hunk *h=&a->h[k];
        if (h->pos<cursor || h->pos>r->length || h->no>r->length-h->pos ||
            memcmp(old+h->pos,h->old,h->no))
            fail("stale/overlapping hunk for #%" PRIu32,a->id);
        add(&raw,old+cursor,h->pos-cursor);
        sp[k]=(Span){raw.n,raw.n+h->nn,h->refs}; add(&raw,h->new,h->nn);
        cursor=h->pos+h->no;
    }
    add(&raw,old+cursor,r->length-cursor);
    body_offset(raw.v,raw.n,a->id);
    translate(p,raw.v,raw.n,sp,a->nh,&out);
    body_offset(out.v,out.n,a->id);
    a->text=out.v; a->len=out.n;
    free(raw.v); free(sp);
}
static void render_addition(Patch *p, Addition *a) {
    char *q=a->payload+1; uint32_t first=number(&q);
    size_t off=body_offset(a->payload,a->np,first);
    Buf b={0}; add_id(&b,a->out); add(&b,"=",1);
    Span whole={0,a->np-off,&p->refs};
    translate(p,a->payload+off,a->np-off,&whole,1,&b);
    a->text=b.v; a->len=b.n;
}
static int exists(Patch *p, uint32_t id) {
    if (id>p->base->max_id) return id<p->next_id;
    if (!ifc_by_id(p->base,id)) return 0;
    Action *a=action(p,id); return !a || a->kind!=REMOVE;
}
static void validate_refs(Patch *p, const char *s, size_t n, uint32_t self) {
    size_t i=0;
    while (i<n) {
        if (s[i]=='\'') {
            i++; while (i<n) if (s[i++]=='\'') { if (i<n && s[i]=='\'') i++; else break; }
            continue;
        }
        if (s[i]=='"') { i++; while (i<n && s[i]!='"') i++; if (i<n) i++; continue; }
        if (i+1<n && s[i]=='/' && s[i+1]=='*') {
            i+=2; while (i+1<n && !(s[i]=='*' && s[i+1]=='/')) i++;
            if (i+1<n) i+=2;
            continue;
        }
        if (s[i]=='#' && i+1<n && isdigit((unsigned char)s[i+1])) {
            i++; uint64_t id=0;
            while (i<n && isdigit((unsigned char)s[i])) {
                id=id*10+(unsigned)(s[i++]-'0');
                if (id>UINT32_MAX) fail("reference out of range");
            }
            if ((uint32_t)id!=self && !exists(p,(uint32_t)id))
                fail("output #%" PRIu32 " refers to missing #%" PRIu64,self,id);
        } else i++;
    }
}
#ifndef IFCPATCH2_LIBRARY
static void prepare(Patch *p) {
    if (p->base->max_id+p->nd>UINT32_MAX) fail("no free STEP IDs");
    p->next_id=p->base->max_id+1;
    for (size_t i=0;i<p->nd;i++) {
        Addition *a=&p->additions[i]; a->out=(uint32_t)p->next_id++;
        put(&p->refs,a->id,a->out);
    }
    for (size_t i=0;i<p->refs.cap;i++) if (p->refs.v[i].key) {
        uint32_t target=p->refs.v[i].value;
        if (target<=p->base->max_id && !exists(p,target))
            fail("mapping targets removed base #%" PRIu32,target);
    }
    for (size_t i=0;i<p->na;i++) if (p->actions[i].kind==EDIT) render_edit(p,&p->actions[i]);
    for (size_t i=0;i<p->nd;i++) render_addition(p,&p->additions[i]);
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
#endif
static void write_bytes(FILE *f, const void *s, size_t n) {
    if (n && fwrite(s,1,n,f)!=n) fail("write failed: %s",strerror(errno));
}
static void write_body(Patch *p, FILE *f) {
    if (p->header_new) write_bytes(f,p->header_new,p->header_new_len);
    else write_bytes(f,p->base->src,p->base->data_start);
    size_t cursor=p->base->data_start;
    for (uint64_t i=0;i<p->base->n_records;i++) {
        const ifc_record *r=ifc_record_at(p->base,i);
        if (r->start<cursor || r->start+r->length>p->base->data_end)
            fail("invalid base record positions");
        write_bytes(f,p->base->src+cursor,r->start-cursor);
        Action *a=action(p,r->id);
        if (!a || a->kind==KEEP) write_bytes(f,ifc_record_text(p->base,r),r->length);
        else if (a->kind==EDIT) write_bytes(f,a->text,a->len);
        cursor=(size_t)(r->start+r->length);
    }
    write_bytes(f,p->base->src+cursor,p->base->data_end-cursor);
    for (size_t i=0;i<p->nd;i++) {
        Addition *a=&p->additions[i];
        write_bytes(f,"\n",1); write_bytes(f,a->text,a->len);
    }
    if (p->nd) write_bytes(f,"\n",1);
    write_bytes(f,p->base->src+p->base->data_end,p->base->src_len-p->base->data_end);
}
static void write_fd(Patch *p, int fd) {
    struct stat st;
    if (fstat(fd,&st) || !S_ISREG(st.st_mode) || ftruncate(fd,0) || lseek(fd,0,SEEK_SET)<0)
        fail("invalid output fd: %s",strerror(errno));
    int copy=dup(fd); if (copy<0) fail("cannot duplicate output fd: %s",strerror(errno));
    FILE *f=fdopen(copy,"wb"); if (!f) fail("fdopen failed: %s",strerror(errno));
    write_body(p,f);
    if (fflush(f) || fsync(copy)) fail("failed to finish output: %s",strerror(errno));
    if (fclose(f)) fail("failed to close output: %s",strerror(errno));
}
static void write_output(Patch *p, const char *path) {
    struct stat st; if (!lstat(path,&st)) fail("output already exists: %s",path);
    if (errno!=ENOENT) fail("cannot inspect output: %s",strerror(errno));
    size_t n=strlen(path); char *tmp=mem(n+16);
    memcpy(tmp,path,n); memcpy(tmp+n,".tmp.XXXXXX",12);
    int fd=mkstemp(tmp); if (fd<0) fail("cannot create output: %s",strerror(errno));
    pending_output=tmp; atexit(remove_pending_output);
    write_fd(p,fd);
    if (close(fd)) fail("failed to close output: %s",strerror(errno));
    if (link(tmp,path)) fail("cannot install output: %s",strerror(errno));
    unlink(tmp); pending_output=NULL; free(tmp);
}
#ifndef IFCPATCH2_LIBRARY
static char *read_delta(const char *path, size_t *n) {
    FILE *f=fopen(path,"rb"); if (!f) fail("cannot open delta %s: %s",path,strerror(errno));
    if (fseek(f,0,SEEK_END)) fail("cannot seek delta");
    long count=ftell(f); if (count<0) fail("cannot size delta");
    if (fseek(f,0,SEEK_SET)) fail("cannot seek delta");
    char *s=mem((size_t)count+1);
    if (fread(s,1,(size_t)count,f)!=(size_t)count) fail("cannot read delta");
    if (fclose(f)) fail("cannot close delta");
    s[count]=0; *n=(size_t)count; return s;
}
int main(int argc, char **argv) {
    const char *base=NULL,*delta=NULL,*out=NULL; int threads=0, output_fd=-1;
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
        else if (!delta) delta=argv[i];
        else fail("too many arguments");
    }
    if (!base || !delta || (!!out==(output_fd>=0)))
        fail("usage: ifcpatch2 BASE.ifc DELTA.ifcdiff2 (--output RESULT.ifc | --output-fd N) [--threads N]");
    struct stat st;
    if (stat(base,&st) || stat(delta,&st)) fail("cannot stat inputs: %s",strerror(errno));
    if (out) {
        if (!lstat(out,&st)) fail("output already exists: %s",out);
        if (errno!=ENOENT) fail("cannot inspect output: %s",strerror(errno));
    }
    Patch p={0}; ifc_options opt={.threads=threads};
    p.base=ifc_open(base,&opt); if (!p.base) fail("cannot parse base IFC");
    if (p.base->malformed || p.base->stray || p.base->dup_ids || p.base->out_of_range_ids)
        fail("base IFC has malformed/duplicate/out-of-range records");
    p.delta=read_delta(delta,&p.size); parse(&p); prepare(&p);
    if (out) write_output(&p,out); else write_fd(&p,output_fd);
    fprintf(stderr,"ifcpatch2: %" PRIu64 " base records, %zu actions, %zu additions; wrote %s\n",
            p.base->n_records,p.na,p.nd,out?out:"output fd");
    return 0;
}
#endif
