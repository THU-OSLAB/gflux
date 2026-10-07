/* SPDX-License-Identifier: GPL-2.0 */
/* Independent mms, each shared by two pinned mutators; synchronized start. */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#define MAX_GROUPS 7
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL pid=%d line=%d %s errno=%d\n",getpid(),__LINE__,#x,errno); _exit(2); } } while (0)
struct result { uint64_t begin,end,median,p95; unsigned int cpu; } __attribute__((aligned(64)));
struct control {
    atomic_uint ready,go,done;
    struct result result[MAX_GROUPS*2];
};
static struct control *control;
static unsigned int cpus[15],groups,rounds;
static uint64_t ticks(void) { unsigned int lo,hi; asm volatile("lfence; rdtsc; lfence":"=a"(lo),"=d"(hi)::"memory"); return (uint64_t)hi<<32|lo; }
static void expired(int sig) { (void)sig; _exit(124); }
static void pin(unsigned int cpu) { cpu_set_t set;CPU_ZERO(&set);CPU_SET(cpu,&set);CHECK(!sched_setaffinity(0,sizeof(set),&set)); }
static int compare(const void *a,const void *b) { uint64_t x=*(const uint64_t*)a,y=*(const uint64_t*)b;return (x>y)-(x<y); }
static void *mutator(void *argument)
{
    unsigned int id=(uintptr_t)argument;pin(cpus[id]);
    volatile unsigned char *page=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    CHECK(page!=MAP_FAILED);*page=0x42;
    uint64_t *samples=malloc(2*rounds*sizeof(*samples));CHECK(samples);memset(samples,0xff,2*rounds*sizeof(*samples));
    CHECK(!mprotect((void*)page,4096,PROT_READ));CHECK(!mprotect((void*)page,4096,PROT_READ|PROT_WRITE));
    atomic_fetch_add_explicit(&control->ready,1,memory_order_release);
    while (!atomic_load_explicit(&control->go,memory_order_acquire)) asm volatile("pause");
    struct result *r=&control->result[id];r->cpu=cpus[id];r->begin=ticks();
    for (unsigned int i=0;i<2*rounds;i++) {
        uint64_t begin=ticks();CHECK(!mprotect((void*)page,4096,(i&1)?PROT_READ|PROT_WRITE:PROT_READ));samples[i]=ticks()-begin;
    }
    r->end=ticks();CHECK(*page==0x42);
    atomic_fetch_add_explicit(&control->done,1,memory_order_release);
    while (atomic_load_explicit(&control->done,memory_order_acquire)<2*groups) asm volatile("pause");
    qsort(samples,2*rounds,sizeof(*samples),compare);r->median=samples[rounds];r->p95=samples[(2*rounds-1)*95/100];
    free(samples);CHECK(!munmap((void*)page,4096));return NULL;
}
int main(int argc,char **argv)
{
    CHECK(argc==3);groups=strtoul(argv[1],NULL,10);rounds=strtoul(argv[2],NULL,10);
    CHECK(groups>=1 && groups<=MAX_GROUPS && rounds>=1 && rounds<=8192);
    CHECK(signal(SIGALRM,expired)!=SIG_ERR);alarm(60);
    cpu_set_t allowed;CHECK(!sched_getaffinity(0,sizeof(allowed),&allowed));unsigned int found=0;
    for (unsigned int cpu=0;cpu<CPU_SETSIZE && found<15;cpu++)if(CPU_ISSET(cpu,&allowed))cpus[found++]=cpu;
    CHECK(found>=2*groups+1);
    control=mmap(NULL,sizeof(*control),PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0);CHECK(control!=MAP_FAILED);memset(control,0,sizeof(*control));
    /* Dedicated guest controller CPU is additional to the 2*groups mutators. */
    pin(cpus[2*groups]);pid_t children[MAX_GROUPS];
    for (unsigned int group=0;group<groups;group++) {
        children[group]=fork();CHECK(children[group]>=0);
        if (!children[group]) {
            pthread_t other;pin(cpus[2*group]);
            CHECK(!pthread_create(&other,NULL,mutator,(void*)(uintptr_t)(2*group+1)));
            mutator((void*)(uintptr_t)(2*group));CHECK(!pthread_join(other,NULL));_exit(0);
        }
    }
    while (atomic_load_explicit(&control->ready,memory_order_acquire)<2*groups) asm volatile("pause");
    atomic_store_explicit(&control->go,1,memory_order_release);
    for (unsigned int group=0;group<groups;group++) { int status;CHECK(waitpid(children[group],&status,0)==children[group]);CHECK(WIFEXITED(status)&&WEXITSTATUS(status)==0); }
    uint64_t begin=UINT64_MAX,end=0;
    for (unsigned int id=0;id<2*groups;id++) {
        struct result *r=&control->result[id];CHECK(r->end>r->begin && r->median>0 && r->cpu==cpus[id]);
        if (r->begin<begin) begin=r->begin;
        if (r->end>end) end=r->end;
        printf("GROUPWORKER id=%u group=%u cpu=%u median=%" PRIu64 " p95=%" PRIu64 "\n",id,id/2,r->cpu,r->median,r->p95);
    }
    printf("GROUPBENCH groups=%u mutators=%u controller_cpu=%u calls=%u elapsed_ticks=%" PRIu64 "\n",groups,2*groups,cpus[2*groups],4*groups*rounds,end-begin);
    return 0;
}
