/* SPDX-License-Identifier: GPL-2.0 */
/* Real active versus sleeping sharers; no fake ACK or simulated IPI delay. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <gflux/path_stats.h>

#define MAX_CPUS 15
#define CHECK(c) do { if (!(c)) { fprintf(stderr,"FAIL line=%d %s errno=%d\n",__LINE__,#c,errno); _exit(2); } } while (0)
struct peer {
    atomic_uint ready;
    pid_t tid;
    unsigned int cpu;
    struct gflux_path_snapshot before, after;
};
static struct peer peers[MAX_CPUS];
static unsigned int cpus[MAX_CPUS], workers, rounds, pages;
static volatile unsigned char *mapping;
static atomic_uint stop;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t condition = PTHREAD_COND_INITIALIZER;
static int parked, stats_fd = -1;

static uint64_t ticks(void)
{
    unsigned int low, high;
    asm volatile("lfence; rdtsc; lfence" : "=a"(low), "=d"(high) : : "memory");
    return (uint64_t)high << 32 | low;
}
static void expired(int sig) { (void)sig; _exit(124); }
static void pin(unsigned int cpu)
{
    cpu_set_t set; CPU_ZERO(&set); CPU_SET(cpu,&set);
    CHECK(!sched_setaffinity(0,sizeof(set),&set));
}
static void snapshot(struct gflux_path_snapshot *value, unsigned int cpu)
{
    memset(value,0,sizeof(*value));
    if (stats_fd < 0) return;
    CHECK(!ioctl(stats_fd,GFLUX_PATH_STATS_SNAPSHOT,value));
    CHECK(value->version==GFLUX_PATH_STATS_VERSION && value->cpu==cpu);
}
static void *peer_main(void *argument)
{
    struct peer *peer=argument;
    pin(peer->cpu); peer->tid=gettid();
    for (unsigned int i=0;i<pages;i++) CHECK(mapping[i*4096UL]==0x5a);
    snapshot(&peer->before,peer->cpu);
    if (parked) {
        CHECK(!pthread_mutex_lock(&mutex));
        atomic_store_explicit(&peer->ready,1,memory_order_release);
        while (!atomic_load_explicit(&stop,memory_order_acquire))
            CHECK(!pthread_cond_wait(&condition,&mutex));
        CHECK(!pthread_mutex_unlock(&mutex));
    } else {
        atomic_store_explicit(&peer->ready,1,memory_order_release);
        while (!atomic_load_explicit(&stop,memory_order_acquire)) {
            CHECK(mapping[0]==0x5a);
            asm volatile("pause");
        }
    }
    for (unsigned int i=0;i<pages;i++) CHECK(mapping[i*4096UL]==0x5a);
    snapshot(&peer->after,peer->cpu);
    return NULL;
}
static int sleeping(pid_t tid)
{
    char path[128],text[1024];
    snprintf(path,sizeof(path),"/proc/self/task/%d/stat",tid);
    FILE *stream=fopen(path,"r"); CHECK(stream);
    CHECK(fgets(text,sizeof(text),stream)); CHECK(!fclose(stream));
    char *end=strrchr(text,')'); CHECK(end && end[1]==' ');
    return end[2]=='S' || end[2]=='D';
}
static int compare(const void *a,const void *b)
{
    uint64_t x=*(const uint64_t *)a,y=*(const uint64_t *)b;
    return (x>y)-(x<y);
}
int main(int argc,char **argv)
{
    CHECK(argc==5 && (!strcmp(argv[1],"busy") || !strcmp(argv[1],"parked")));
    parked=!strcmp(argv[1],"parked"); workers=strtoul(argv[2],NULL,10);
    rounds=strtoul(argv[3],NULL,10);pages=strtoul(argv[4],NULL,10);
    CHECK(workers>=1 && workers<=MAX_CPUS && rounds>=1 && rounds<=8192 && pages>=1 && pages<=4096);
    CHECK(signal(SIGALRM,expired)!=SIG_ERR); alarm(60);
    cpu_set_t allowed; CHECK(!sched_getaffinity(0,sizeof(allowed),&allowed));
    unsigned int found=0;
    for (unsigned int cpu=0;cpu<CPU_SETSIZE && found<workers;cpu++)
        if (CPU_ISSET(cpu,&allowed)) cpus[found++]=cpu;
    CHECK(found==workers); pin(cpus[0]);
    mapping=mmap(NULL,pages*4096UL,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    CHECK(mapping!=MAP_FAILED); CHECK(!madvise((void *)mapping,pages*4096UL,MADV_NOHUGEPAGE));
    for (unsigned int i=0;i<pages;i++) mapping[i*4096UL]=0x5a;
    uint64_t *samples=calloc(2*rounds,sizeof(*samples)); CHECK(samples);
    memset(samples,0xff,2*rounds*sizeof(*samples));
    stats_fd=open("/proc/gflux_path_stats",O_RDONLY|O_CLOEXEC);
    pthread_t threads[MAX_CPUS];
    for (unsigned int i=1;i<workers;i++) {
        peers[i].cpu=cpus[i]; CHECK(!pthread_create(&threads[i],NULL,peer_main,&peers[i]));
    }
    for (unsigned int i=1;i<workers;i++)
        while (!atomic_load_explicit(&peers[i].ready,memory_order_acquire)) asm volatile("pause");
    if (parked) {
        for (unsigned int i=1;i<workers;i++) while (!sleeping(peers[i].tid)) usleep(1000);
        /* All receivers have actually blocked; do not infer this from a flag
         * published before the futex wait has entered the scheduler. */
        usleep(2000);
    }
    struct gflux_path_snapshot before,after;
    snapshot(&before,cpus[0]);
    uint64_t total_begin=ticks();
    for (unsigned int i=0;i<2*rounds;i++) {
        uint64_t begin=ticks();
        CHECK(!mprotect((void *)mapping,pages*4096UL,(i&1)?PROT_READ|PROT_WRITE:PROT_READ));
        samples[i]=ticks()-begin;
    }
    uint64_t total_end=ticks(); snapshot(&after,cpus[0]);
    CHECK(!pthread_mutex_lock(&mutex)); atomic_store_explicit(&stop,1,memory_order_release);
    CHECK(!pthread_cond_broadcast(&condition)); CHECK(!pthread_mutex_unlock(&mutex));
    for (unsigned int i=1;i<workers;i++) CHECK(!pthread_join(threads[i],NULL));
    uint64_t ipis=0,flushes=0,switches=0;
    if (stats_fd>=0) {
        for (unsigned int i=0;i<workers;i++) {
            struct gflux_path_snapshot *a=i?&peers[i].before:&before,*b=i?&peers[i].after:&after;
            CHECK(b->counters[GFLUX_PATH_TLB_IPIS]>=a->counters[GFLUX_PATH_TLB_IPIS]);
            ipis+=b->counters[GFLUX_PATH_TLB_IPIS]-a->counters[GFLUX_PATH_TLB_IPIS];
            flushes+=b->counters[GFLUX_PATH_TLB_ALL_FLUSHES]-a->counters[GFLUX_PATH_TLB_ALL_FLUSHES];
            switches+=b->counters[GFLUX_PATH_MM_SWITCHES]-a->counters[GFLUX_PATH_MM_SWITCHES];
        }
    }
    qsort(samples,2*rounds,sizeof(*samples),compare);
    printf("RESIDENCY mode=%s workers=%u pages=%u calls=%u counted=%u elapsed_ticks=%" PRIu64
           " median=%" PRIu64 " p95=%" PRIu64 " tlb_ipis=%" PRIu64 " all_flushes=%" PRIu64 " mm_switches=%" PRIu64 "\n",
           argv[1],workers,pages,2*rounds,stats_fd>=0,total_end-total_begin,samples[rounds],
           samples[(2*rounds-1)*95/100],ipis,flushes,switches);
    CHECK(!munmap((void *)mapping,pages*4096UL)); free(samples); return 0;
}
