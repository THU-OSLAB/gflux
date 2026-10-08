/* SPDX-License-Identifier: GPL-2.0 */
/* Freestanding guest network smoke: configure native NIC, attach FastNet,
 * and echo arbitrary TCP bytes through ordinary Linux socket/read/write ABI.
 */
#include <linux/types.h>
#include <linux/if.h>
#include <linux/sockios.h>
#include <gflux/fnet.h>
#ifndef GFLUX_TEST_NETWORK_IPV4
#define GFLUX_TEST_NETWORK_IPV4 0xc0a83c47U
#endif
typedef unsigned long word;
static long sc(long n, word a, word b, word c, word d, word e, word f)
{
 register word r10 __asm__("r10")=d, r8 __asm__("r8")=e, r9 __asm__("r9")=f;
 __asm__ volatile(".balign 2\n\tsyscall" : "+a"(n) : "D"(a),"S"(b),"d"(c),"r"(r10),"r"(r8),"r"(r9) : "rcx","r11","memory","cc");
 return n;
}
#define s2(n,a,b) sc(n,(word)(a),(word)(b),0,0,0,0)
#define s3(n,a,b,c) sc(n,(word)(a),(word)(b),(word)(c),0,0,0)
static unsigned long length(const char *s) {unsigned long n=0;while(s[n])n++;return n;}
static void say(const char *s){s3(1,1,s,length(s));}
static void number(long value)
{
 char b[32];unsigned long v;int n=31;b[n--]='\n';
 v=value<0?(unsigned long)-value:(unsigned long)value;
 do{b[n--]='0'+v%10;v/=10;}while(v);
 if(value<0)b[n--]='-';
 s3(1,1,b+n+1,31-n);
}
static void fail(const char *stage,long value)
{say("GFLUX NET FAIL ");say(stage);say(" result=");number(value);for(;;)sc(34,0,0,0,0,0,0);}
static void require(const char *stage,long value){if(value<0)fail(stage,value);}
static void dump(const char *path)
{
 char b[4096];long n,fd=s3(2,path,0,0);if(fd<0)return;
 while((n=s3(0,fd,b,sizeof(b)))>0)s3(1,1,b,n);
 s2(3,fd,0);
}
struct ep_event { __u32 events; __u64 data; } __attribute__((packed));
struct sin {__u16 family,port; __u32 address;char zero[8];};
static void set_address(struct ifreq *r,__u32 ip)
{
 struct sin *a=(void*)&r->ifr_addr;
 a->family=2;a->port=0;a->address=__builtin_bswap32(ip);
}
void main(void)
{
 struct ifreq r={};long fd,ctl,server,peer,n,off,result;
 struct gflux_fnet_config config={.version=GFLUX_FNET_CONFIG_VERSION,.address=GFLUX_TEST_NETWORK_IPV4,.netmask=0xffffff00};
 struct sin addr={.family=2,.port=__builtin_bswap16(18080),.address=__builtin_bswap32(GFLUX_TEST_NETWORK_IPV4)};
 char data[8192],target[128];
 long udp;struct sin source;unsigned int source_len;
 long ep;struct ep_event event={.events=1,.data=1},ready;
 say("GFLUX NET INIT\n");
 s2(83,"/dev",0755);s2(83,"/proc",0755);s2(83,"/sys",0755);
 require("devtmpfs",sc(165,(word)"devtmpfs",(word)"/dev",(word)"devtmpfs",0,0,0));
 require("proc",sc(165,(word)"proc",(word)"/proc",(word)"proc",0,0,0));
 require("sysfs",sc(165,(word)"sysfs",(word)"/sys",(word)"sysfs",0,0,0));
 fd=s3(41,2,2,0);require("config socket",fd);
 r.ifr_name[0]='e';r.ifr_name[1]='t';r.ifr_name[2]='h';r.ifr_name[3]='0';
 require("ifindex",s3(16,fd,SIOCGIFINDEX,&r));config.ifindex=r.ifr_ifindex;
 set_address(&r,config.address);require("address",s3(16,fd,SIOCSIFADDR,&r));
 set_address(&r,config.netmask);require("netmask",s3(16,fd,SIOCSIFNETMASK,&r));
 r.ifr_flags=IFF_UP|IFF_BROADCAST|IFF_MULTICAST;require("interface up",s3(16,fd,SIOCSIFFLAGS,&r));
 ctl=s3(2,"/dev/fnet-control",2,0);require("fnet control",ctl);
 {
  config.version=0;result=s3(16,ctl,GFLUX_FNET_ATTACH,&config);
  if(result!=-22)fail("invalid config version",result);
  config.version=GFLUX_FNET_CONFIG_VERSION;config.reserved=1;
  result=s3(16,ctl,GFLUX_FNET_ATTACH,&config);if(result!=-22)fail("reserved config",result);
  config.reserved=0;
 }
 require("FastNet attach",s3(16,ctl,GFLUX_FNET_ATTACH,&config));
 /* Reattachment must fail without replacing queues retained by TCP. */
 result=s3(16,ctl,GFLUX_FNET_ATTACH,&config);if(result!=-16)fail("duplicate attach",result);
 s2(3,ctl,0);s2(3,fd,0);
 server=s3(41,2,1,0);require("fast socket",server);
 /* First socket is fd 3 after the config/control descriptors were closed. */
 if(server!=3)fail("listener descriptor",server);
 n=s3(89,"/proc/self/fd/3",target,sizeof(target)-1);require("socket identity",n);target[n]=0;
 say("GFLUX NET SOCKET ");say(target);say("\n");
 require("bind",s3(49,server,&addr,sizeof(addr)));require("listen",s2(50,server,128));
 udp=s3(41,2,2,0);require("Linux UDP socket",udp);
 if(udp!=4)fail("UDP descriptor",udp);
 n=s3(89,"/proc/self/fd/4",target,sizeof(target)-1);require("UDP identity",n);target[n]=0;
 if(n<8||target[0]!='s'||target[7]!='[')fail("Linux UDP identity",n);
 say("GFLUX NET UDP SOCKET ");say(target);say("\n");
 addr.port=__builtin_bswap16(18081);require("UDP bind",s3(49,udp,&addr,sizeof(addr)));
 ep=sc(291,0,0,0,0,0,0);require("epoll create",ep);
 require("epoll listener",sc(233,ep,1,server,(word)&event,0,0));
 event.data=2;require("epoll UDP",sc(233,ep,1,udp,(word)&event,0,0));
 say("GFLUX NET READY port=18080 udp=18081\n");
 for(;;){
  result=sc(232,ep,(word)&ready,1,(word)-1,0,0);if(result!=1)fail("epoll wait",result);
  if(ready.data==2){
   source_len=sizeof(source);
   n=sc(45,udp,(word)data,sizeof(data),0,(word)&source,(word)&source_len);require("UDP recvfrom",n);
   result=sc(44,udp,(word)data,n,0,(word)&source,source_len);if(result!=n)fail("UDP sendto",result);
   say("GFLUX NET UDP ECHO COMPLETE\n");continue;
  }
  peer=s3(43,server,0,0);require("accept",peer);
  while((n=s3(0,peer,data,sizeof(data)))>0){
   off=0;while(off<n){result=s3(1,peer,data+off,n-off);if(result<=0)fail("echo write",result);off+=result;}
  }
  require("echo read",n);s2(3,peer,0);
  say("GFLUX NET ECHO COMPLETE\n");
  dump("/proc/gflux_fnet");
 }
}
