/* SPDX-License-Identifier: GPL-2.0 */
/* Permission revocation and distinct-PFN replacement across busy/parked CPUs. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr,"FAIL line=%d %s errno=%d\n",__LINE__,#c,errno);_exit(2); } } while(0)
static volatile unsigned char *probe;
static atomic_uint ready,go,done,advance;
static pthread_mutex_t mutex=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t condition=PTHREAD_COND_INITIALIZER;
static unsigned int cpus[2],rounds;
static int parked;
static pid_t peer_tid;
static _Thread_local sigjmp_buf recovery;
static _Thread_local volatile sig_atomic_t expecting;
static unsigned int faults,replacements;
static void expire(int sig) { (void)sig;_exit(124); }
static void fault(int sig,siginfo_t *info,void *context)
{
    (void)context;
    if (sig!=SIGSEGV || !expecting || info->si_addr!=(void*)probe) _exit(91);
    expecting=0;siglongjmp(recovery,1);
}
static void pin(unsigned int cpu) { cpu_set_t set;CPU_ZERO(&set);CPU_SET(cpu,&set);CHECK(!sched_setaffinity(0,sizeof(set),&set)); }
static void wait_for(atomic_uint *flag,unsigned int n) { while(atomic_load_explicit(flag,memory_order_acquire)<n) asm volatile("pause"); }
static void *reader(void *argument)
{
    (void)argument;pin(cpus[1]);peer_tid=gettid();
    for (unsigned int i=0;i<2*rounds;i++) {
        CHECK(*probe==0x5a);
        if (parked) {
            CHECK(!pthread_mutex_lock(&mutex));atomic_store_explicit(&ready,i+1,memory_order_release);
            while(atomic_load_explicit(&go,memory_order_acquire)<i+1) CHECK(!pthread_cond_wait(&condition,&mutex));
            CHECK(!pthread_mutex_unlock(&mutex));
        } else { atomic_store_explicit(&ready,i+1,memory_order_release);wait_for(&go,i+1); }
        if (!(i&1)) {
            expecting=1;
            if (!sigsetjmp(recovery,1)) { *probe=0x42;_exit(92); }
            CHECK(!expecting);faults++;
        } else { CHECK(*probe==0x6b);replacements++; }
        atomic_store_explicit(&done,i+1,memory_order_release);wait_for(&advance,i+1);
    }
    return NULL;
}
static int sleeping(void)
{
    char path[128],text[1024];snprintf(path,sizeof(path),"/proc/self/task/%d/stat",peer_tid);
    FILE *f=fopen(path,"r");CHECK(f);CHECK(fgets(text,sizeof(text),f));CHECK(!fclose(f));
    char *p=strrchr(text,')');CHECK(p);return p[2]=='S' || p[2]=='D';
}
int main(int argc,char **argv)
{
    CHECK(argc==3 && (!strcmp(argv[1],"busy") || !strcmp(argv[1],"parked")));
    parked=!strcmp(argv[1],"parked");rounds=strtoul(argv[2],NULL,10);CHECK(rounds>=1 && rounds<=4096);
    CHECK(signal(SIGALRM,expire)!=SIG_ERR);alarm(60);
    cpu_set_t allowed;CHECK(!sched_getaffinity(0,sizeof(allowed),&allowed));unsigned int count=0;
    for(unsigned int cpu=0;cpu<CPU_SETSIZE && count<2;cpu++)if(CPU_ISSET(cpu,&allowed))cpus[count++]=cpu;
    CHECK(count==2);pin(cpus[0]);
    struct sigaction sa={.sa_sigaction=fault,.sa_flags=SA_SIGINFO};CHECK(!sigemptyset(&sa.sa_mask));CHECK(!sigaction(SIGSEGV,&sa,NULL));
    int a=memfd_create("tlb-a",MFD_CLOEXEC),b=memfd_create("tlb-b",MFD_CLOEXEC);CHECK(a>=0 && b>=0);
    CHECK(!ftruncate(a,4096) && !ftruncate(b,4096));unsigned char first=0x5a,second=0x6b;
    CHECK(pwrite(a,&first,1,0)==1 && pwrite(b,&second,1,0)==1);
    probe=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_SHARED,a,0);CHECK(probe!=MAP_FAILED);
    pthread_t thread;CHECK(!pthread_create(&thread,NULL,reader,NULL));
    for(unsigned int i=0;i<2*rounds;i++) {
        wait_for(&ready,i+1);
        if(parked) { while(!sleeping())usleep(100);usleep(100); }
        if(!(i&1)) CHECK(!mprotect((void*)probe,4096,PROT_READ));
        else CHECK(mmap((void*)probe,4096,PROT_READ,MAP_SHARED|MAP_FIXED,b,0)==(void*)probe);
        CHECK(!pthread_mutex_lock(&mutex));atomic_store_explicit(&go,i+1,memory_order_release);
        CHECK(!pthread_cond_broadcast(&condition));CHECK(!pthread_mutex_unlock(&mutex));
        wait_for(&done,i+1);
        CHECK(mmap((void*)probe,4096,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_FIXED,a,0)==(void*)probe);
        atomic_store_explicit(&advance,i+1,memory_order_release);
    }
    CHECK(!pthread_join(thread,NULL));CHECK(faults==rounds && replacements==rounds);
    printf("REVOKE mode=%s rounds=%u permission_faults=%u pfn_replacements=%u passed=1\n",argv[1],rounds,faults,replacements);
    CHECK(!munmap((void*)probe,4096));CHECK(!close(a) && !close(b));return 0;
}
