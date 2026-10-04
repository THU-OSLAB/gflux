#!/usr/bin/env python3
"""Compile production cache/gateway helpers and exercise changed bytes and edges."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument('--cc',default='cc')
args=parser.parse_args()
root=Path(__file__).resolve().parents[1]
source=(root/'gflux-r3/arch/gflux/kernel/rewrite.c').read_text()
cache=source[source.index('struct rewrite_patch {'):source.index('\nstruct rewrite_site {')]
predicate=source[source.index('static bool sensitive_bytes('):source.index('\nstatic bool mov_imm32(')]
scanner=source[source.index('static bool scan_byte('):source.index('\nstatic int analyze_mpk_if_needed(')]
scan=source[source.index('static int scan_plan('):source.index('\n/* Read the Linux page',source.index('static int scan_plan('))]
native=source[source.index('static bool has_flux_sigreturn_gate('):source.index('\nstatic int analyze_local_execution(')]
gateway=source[source.index('static int analyze_execution('):source.index('\n/* Caller owns state exclusively',source.index('static int analyze_execution('))]
prelude=r'''
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
#define PAGE_SIZE 4096UL
#define PAGE_SHIFT 12
#define PAGE_ALIGNED(x) (!((x) & (PAGE_SIZE-1)))
#define MAX_INSN_SIZE 15
#define SENSITIVE_BYTES 3
#define EXEC_EDGE_BYTES 2
#define GFP_KERNEL 0
#define CONFIG_GFLUX_MPK 1
#define CONFIG_GFLUX_SELFTEST 0
#define IS_ENABLED(x) (x)
#define BUILD_BUG_ON(x) _Static_assert(!(x), "invariant")
#define min(a,b) ((a)<(b)?(a):(b))
#define check_add_overflow(a,b,p) __builtin_add_overflow((a),(b),(p))
#define check_mul_overflow(a,b,p) __builtin_mul_overflow((a),(b),(p))
#define pr_info_ratelimited(...) ((void)0)
struct list_head { struct list_head *next,*prev; };
#define LIST_HEAD(name) struct list_head name={&name,&name}
#define container_of(p,t,m) ((t *)((char *)(p)-offsetof(t,m)))
#define list_entry(p,t,m) container_of(p,t,m)
#define list_last_entry(h,t,m) list_entry((h)->prev,t,m)
#define list_for_each_entry(p,h,m) \
 for ((p)=list_entry((h)->next,__typeof__(*(p)),m); &(p)->m!=(h); \
      (p)=list_entry((p)->m.next,__typeof__(*(p)),m))
static void list_del(struct list_head *p) { p->prev->next=p->next;p->next->prev=p->prev; }
static void list_add(struct list_head *p,struct list_head *h) {
 p->next=h->next;p->prev=h;h->next->prev=p;h->next=p;
}
static void list_move(struct list_head *p,struct list_head *h) { list_del(p);list_add(p,h); }
#define DEFINE_MUTEX(name) int name
static int locks;
static void mutex_lock(int *m) { assert(!*m);*m=1;locks++; }
static void mutex_unlock(int *m) { assert(*m);*m=0;locks--; }
static size_t allocations;
static bool fail_allocation;
static void *allocate(size_t n,bool zero) {
 if (fail_allocation) { fail_allocation=false;return NULL; }
 void *p=zero?calloc(1,n):malloc(n);
 if(p) allocations++;
 return p;
}
#define kvmalloc(n,f) allocate((n),false)
#define kzalloc(n,f) allocate((n),true)
#define kvmalloc_array(n,s,f) allocate((n)*(s),false)
static void release(void *p) { if(p) { assert(allocations);allocations--;free(p); } }
#define kvfree release
#define kfree release
static void sort(void *p,size_t n,size_t s,int (*cmp)(const void *,const void *),void *unused) {
 (void)unused;if(n)qsort(p,n,s,cmp);
}
struct gflux_exec_policy { unsigned long start,end; unsigned long *xol; };
#define bitmap_zalloc(n,f) calloc(((n)+63)/64,sizeof(unsigned long))
#define bitmap_free free
#define __set_bit(n,p) ((p)[(n)/64] |= 1UL<<((n)%64))
static bool bitmap_empty(unsigned long *p,size_t n) {
 for(size_t i=0;i<(n+63)/64;i++)if(p[i])return false;
 return true;
}
'''
mock=r'''
static int patch_order(const void *a,const void *b) {
 const struct rewrite_patch *x=a,*y=b;
 return (x->offset>y->offset)-(x->offset<y->offset);
}
static unsigned long active_start,active_length;
static u8 edge_before[2],edge_after[2];
static int executable_edge(unsigned long address,u8 *out,size_t *length) {
 assert(address==active_start-2 || address==active_start+active_length);
 memcpy(out,address==active_start-2?edge_before:edge_after,2);*length=2;return 0;
}
static int local_calls,local_error;
static int analyze_local_execution(const u8 *code,unsigned long address,
                                   unsigned long length,struct rewrite_plan *plan) {
 (void)code;(void)address;(void)length;(void)plan;
 local_calls++;return local_error;
}
'''
harness=r'''
static void clear_cache(void) {
 while(analysis_cache.next!=&analysis_cache) {
  struct analysis_cache_entry *entry=list_entry(analysis_cache.next,struct analysis_cache_entry,link);
  list_del(&entry->link);free_analysis_entry(entry);
 }
 analysis_cache_bytes=analysis_cache_entries=0;
 assert(!locks && !allocations);
}
static int run_gateway(u8 *code,unsigned long address,bool image,bool bad_edge,
                       struct gflux_exec_policy *policy) {
 active_start=address;active_length=PAGE_SIZE;
 memset(edge_before,0,2);memset(edge_after,0,2);
 if(bad_edge) { edge_before[0]=0x0f;edge_before[1]=0x01; }
 *policy=(struct gflux_exec_policy){.start=address,.end=address+PAGE_SIZE};
 struct rewrite_plan plan={0};
 int error=analyze_execution(code,address,PAGE_SIZE,&plan,policy,image);
 kvfree(plan.patches);
 return error;
}
int main(void) {
 u8 code[PAGE_SIZE];memset(code,0x90,sizeof(code));
 struct rewrite_patch patches[2]={{.offset=8,.length=1,.bytes={0x90}},
                                 {.offset=97,.length=1,.bytes={0xcc}}};
 struct rewrite_plan original={patches,2,2},copy={0};int error=123;
 cache_analysis(code,sizeof(code),&original,0);
 assert(copy_cached_analysis(code,sizeof(code),&copy,&error) && !error && copy.count==2);
 copy.patches[1].bytes[0]=0x11;kvfree(copy.patches);copy=(struct rewrite_plan){0};
 for(size_t i=0;i<sizeof(code);i++) {
  code[i]^=1;
  assert(!copy_cached_analysis(code,sizeof(code),&copy,&error) && !copy.patches);
  code[i]^=1;
 }
 assert(copy_cached_analysis(code,sizeof(code),&copy,&error) && copy.patches[1].bytes[0]==0xcc);
 kvfree(copy.patches);copy=(struct rewrite_plan){0};
 fail_allocation=true;
 assert(!copy_cached_analysis(code,sizeof(code),&copy,&error) && !copy.patches);
 size_t count=analysis_cache_entries,bytes=analysis_cache_bytes;
 cache_analysis(code,sizeof(code),&original,0);
 assert(analysis_cache_entries==count && analysis_cache_bytes==bytes);
 clear_cache();
 cache_analysis(code,sizeof(code),&original,-ENOMEM);
 assert(!copy_cached_analysis(code,sizeof(code),&copy,&error));
 fail_allocation=true;cache_analysis(code,sizeof(code),&original,0);
 assert(!copy_cached_analysis(code,sizeof(code),&copy,&error));
 cache_analysis(code,sizeof(code),&original,-ENOEXEC);
 assert(copy_cached_analysis(code,sizeof(code),&copy,&error) && error==-ENOEXEC && !copy.count);
 clear_cache();
 for(unsigned int i=1;i<=65;i++) { code[0]=i;cache_analysis(code,sizeof(code),&original,0); }
 assert(analysis_cache_entries==64 && analysis_cache_bytes<=ANALYSIS_CACHE_BYTES);
 code[0]=1;assert(!copy_cached_analysis(code,sizeof(code),&copy,&error));
 code[0]=2;assert(copy_cached_analysis(code,sizeof(code),&copy,&error));kvfree(copy.patches);copy=(struct rewrite_plan){0};
 code[0]=66;cache_analysis(code,sizeof(code),&original,0);
 code[0]=3;assert(!copy_cached_analysis(code,sizeof(code),&copy,&error));
 clear_cache();
 size_t large_length=16UL*1024*1024;u8 *large=malloc(large_length);assert(large);
 struct rewrite_plan empty={0};memset(large,1,large_length);
 cache_analysis(large,large_length,&empty,0);large[0]=2;
 cache_analysis(large,large_length,&empty,0);
 assert(analysis_cache_entries==1 && analysis_cache_bytes<=ANALYSIS_CACHE_BYTES);
 free(large);clear_cache();
 /* A page-aligned relocation reuses decoding but checks new edge bytes. */
 memset(code,0x90,sizeof(code));code[0]=0xef;
 struct gflux_exec_policy policy;
 local_error=0;local_calls=0;
 assert(!run_gateway(code,0x20000,true,false,&policy) && local_calls==1);
 assert(run_gateway(code,0x40000,true,true,&policy)==-ENOEXEC && local_calls==1);
 assert(!run_gateway(code,0x60000,true,false,&policy) && local_calls==1);
 assert(!run_gateway(code,0x60001,true,false,&policy) && local_calls==2);
 assert(!run_gateway(code,0x80000,false,false,&policy) && local_calls==3);
 clear_cache();
 /* Native fallback bitmaps must also be rebuilt for every mapping's edges. */
 local_error=-ENOEXEC;local_calls=0;
 assert(!run_gateway(code,0x20000,true,false,&policy) && !policy.xol);
 assert(!run_gateway(code,0x40000,true,true,&policy) && local_calls==1 && policy.xol && (policy.xol[0]&1));
 bitmap_free(policy.xol);
 assert(!run_gateway(code,0x60000,true,false,&policy) && local_calls==1 && !policy.xol);
 clear_cache();
 puts("execution analysis cache passed: exact-byte mutations=4096 plan-copy ownership=1 allocation-fallback=1 bounded-LRU=1 ASLR-edges=1 native-fallback-edges=1");
}
'''
with tempfile.TemporaryDirectory(prefix='gflux-exec-cache.') as directory:
    path=Path(directory)
    (path/'test.c').write_text(prelude+cache+predicate+scanner+mock+scan+native+gateway+harness)
    subprocess.run([args.cc,'-std=gnu11','-O2','-Wall','-Wextra','-Werror',str(path/'test.c'),'-o',str(path/'test')],check=True)
    subprocess.run([str(path/'test')],check=True)
