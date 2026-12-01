#include "GceFramePacket.h"
#include "GceFrameGuard.h"
STATIC UINT32 GceFrameTest(volatile UINT32 *Fb,volatile UINT64 *Packet){
 UINT64 Words[DEGAS_GCE_FRAME_WORDS];UINT32 Result;UINTN X,Y;
 CONST UINTN Y0=DEGAS_DISPLAY_HEIGHT-120;
 if((UINTN)Fb!=(UINTN)DEGAS_DISPLAY_VRAM_BASE || (UINTN)Packet!=DEGAS_GCE_PACKET_PA || !GceFrameGuard())return 50;
 if(!GceBuildFrame(Words,ARRAY_SIZE(Words)))return 51;
 // Deliberate raw framebuffer modification: no GOP/Flush call may follow
 // before reset. The user's visible rectangle must come from GCE submission.
 // The band sits at the bottom of whatever geometry is published.
 DEBUG((DEBUG_ERROR,"DEGAS GCEFRAME raw rectangle x=360 y=%u w=500 h=120 color=CYAN FRESH FRAME DONE NO CPU FLUSH\n",Y0));
 for(Y=Y0;Y<Y0+120;Y++)for(X=360;X<860;X++)Fb[Y*DEGAS_DISPLAY_PPSL+X]=0xff00ffffU;
 WriteBackDataCacheRange((VOID *)(UINTN)Fb,DEGAS_DISPLAY_FRAME_BYTES);ArmDataSynchronizationBarrier();
 Result=GceRunProgram(Words,ARRAY_SIZE(Words),DEGAS_GCE_FRAME_SENTINEL,Packet,GceFrameGuard,FALSE,NULL,FALSE);
 DEBUG((DEBUG_ERROR,"DEGAS GCEFRAME end result=%u dsi=%08x NO GOP AFTER TEST\n",Result,MmioRead32(0x1400d00c)));
 if(!Result && (MmioRead32(0x1400d00c)&0x80000010U)!=0x10U)return 52;
 return Result;
}
