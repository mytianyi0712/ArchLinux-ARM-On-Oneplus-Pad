#include <stdint.h>
#include <stddef.h>
#include <assert.h>
#include <string.h>
#include <sys/mman.h>
#include <stdio.h>
#include <stdlib.h>
#undef NULL
#undef TRUE
#undef FALSE
#include <Uefi.h>
#define STATIC static
#define CONST const
#define VOID void
#define DEBUG(x) ((void)0)
static unsigned regs[64],scenario,queries,scsi,delays;
static unsigned char baseline[65536];
static UINT64 perf_counter;
static void MemoryFence(void){}
static void MicroSecondDelay(unsigned n){delays+=n;}
static UINT64 GetPerformanceCounter(void){return ++perf_counter;}
static UINT64 GetTimeInNanoSecond(UINT64 n){return n;}
static void BootWatchdogFeed(void){}
static unsigned MmioRead32(unsigned a){if(a==0x112b0030)return 15;return regs[(a-0x112b0000)/4];}
static void MmioWrite32(unsigned a,unsigned v){
  if(a==0x1c00a008)return;
  unsigned o=a-0x112b0000;assert(o==0x20||o==0x50||o==0x54||o==0x60||o==0x58);
 if(o==0x20)regs[o/4]&=~v;else regs[o/4]=v;
  if(o==0x58 && v==1){
  unsigned *t=(void*)0x44470000;unsigned char *q=(void*)0x44471000,*r=q+128,*d=(void*)0x44472000;
   if(!(v==1&&t[4]==0x44471000&&t[6]==0x200010)){fprintf(stderr,"bad UTRD v=%x t4=%08x t6=%08x\n",v,t[4],t[6]);abort();}
  if(scenario==4)return;
  t[2]=0;regs[o/4]=0;regs[0x20/4]|=1;r[3]=q[3];
   unsigned lba=((unsigned)q[18]<<24)|((unsigned)q[19]<<16)|((unsigned)q[20]<<8)|q[21];
   unsigned blocks=((unsigned)q[23]<<8)|q[24];
   assert(q[0]==1&&q[2]==2&&q[16]==0x28&&blocks>0&&blocks<=14&&lba+blocks<=16);
   assert(t[0]==0x15000000&&t[7]==0x400001);unsigned *pr=(void*)0x44471100;
   assert(pr[0]==0x44472000&&pr[3]==blocks*4096-1);scsi++;r[0]=0x21;r[2]=2;
   memcpy(d,baseline+lba*4096,blocks*4096);
    if(scenario==1&&lba<=1&&lba+blocks>1)d[ (1-lba)*4096+16]^=1;
    if(scenario==3&&lba<=2&&lba+blocks>2)d[ (2-lba)*4096]^=1;
    if(scenario==5&&lba==0)d[0]^=1;
   if(scenario==2)r[3]^=1;
   if(scenario==6)r[15]=1;

 }
}
#define AllocatePool(n) malloc(n)
#define FreePool(p) free(p)
#define ZeroMem(p,n) memset(p,0,n)
#define CopyMem(p,q,n) memcpy(p,q,n)
#include "../../mu/Platforms/Xiaomi/degasPkg/Drivers/CheckpointDxe/UfsCapacity.h"
#include "../../mu/Platforms/Xiaomi/degasPkg/Drivers/CheckpointDxe/UfsCopy.h"
#include "../../mu/Platforms/Xiaomi/degasPkg/Drivers/CheckpointDxe/UfsReadProbe.h"
#include "../../mu/Platforms/Xiaomi/degasPkg/Drivers/CheckpointDxe/UfsSpeedCheck.h"
static void init(unsigned s){memset((void*)0x44470000,0,65536);memset(regs,0,sizeof regs);regs[0x50/4]=0x44470000;scenario=s;queries=scsi=delays=0;}
int main(void){assert(mmap((void*)0x44470000,65536,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0)==(void*)0x44470000);
 FILE *f=fopen("diagnostic/fixtures/opd-sdc-head.bin","rb");assert(f&&fread(baseline,1,65536,f)==65536);fclose(f);
 init(0);assert(UfsReadProbe());assert(scsi==16);assert(UfsSpeedCheck());
 init(1);assert(!UfsReadProbe());assert(scsi==16);
  init(2);assert(!UfsReadProbe());assert(scsi==1);
  init(6);assert(!UfsReadProbe());assert(scsi==1);
  for(unsigned i=0;i<16;i++)assert(UfsReadExpected[i]==0);
  init(3);assert(!UfsReadProbe());assert(scsi==16);
  for(unsigned i=0;i<16;i++)assert(UfsReadExpected[i]==0);
 init(0);assert(UfsReadProbe());scenario=5;assert(!UfsSpeedCheck());
 init(0);unsigned char q[32]={0};q[0]=1;q[1]=0x40;q[2]=2;q[14]=0x10;q[16]=0x28;q[24]=1;q[18]=3;q[19]=0xd9;q[20]=0x60;assert(!UfsProbePacket(q,4096));assert(scsi==0);
 q[18]=q[19]=q[20]=0;q[16]=0x2a;assert(!UfsProbePacket(q,4096));assert(scsi==0);
 puts("PASS: OPD fixture GPT header/entry CRC, runtime CRC baseline, response and bounds failures");
 return 0;}
