#ifndef DEGAS_GCE_FRAME_GUARD_H
#define DEGAS_GCE_FRAME_GUARD_H
#include "../../Include/DegasDisplay.h"
//
// GCE/Windows diagnostics write into the Android DRM window, so their guard
// must describe that window - not the whole Display Reserved span and not a
// literal. See Include/DegasDisplay.h for the two-window layout.
//
// The previous version demanded OVL base == 0xfcc2f000 AND pitch == 11264,
// which no register state can satisfy together (0xfcc2f000 is scanned at
// 4992, the 11264 stride belongs to the 2800x2000 surface at the span start),
// so GceWindowsStart's BeforeEnable always failed with Result=49 and the
// autonomous refresh after EBS never started.
//
STATIC BOOLEAN GceFrameGuard(VOID){
 // Static MMIO field expectations; the framebuffer base and both pitch
 // registers are checked separately below because they are phase-dependent.
 STATIC CONST UINTN A[]={0x14402038,0x14602038,
  0x1400d014,0x14001030,0x14201030,0x14401030,0x14601030,
  0x14402030,0x14602030};
 STATIC CONST UINT32 V[]={0x0a98026d,0x0a98026d,
  0,0xbc7423ff,0x9c6083ff,0x8007,0x8007,0x21ff,0x21ff};
 UINTN I;UINT32 Read;
 for(I=0;I<ARRAY_SIZE(A);I++){
  Read=MmioRead32(A[I]);
  if(Read!=V[I]){DEBUG((DEBUG_ERROR,"DEGAS GCEFRAME guard address=%08x got=%08x expected=%08x\n",(UINT32)A[I],Read,V[I]));return FALSE;}
 }
 // The GCE packet targets DEGAS_DISPLAY_VRAM_BASE explicitly (GceWindowsStart
 // flushes that address), so the OVL0 base must be that window or an address
 // inside it, and the pitch must be a supported handoff stride.
 if(!DegasDisplayInReserved(MmioRead32(DEGAS_OVL0_BASE_REG),DEGAS_DISPLAY_VRAM_SIZE) ||
    !DegasDisplayPitchSupported(MmioRead32(DEGAS_OVL0_PITCH_REG)&DEGAS_OVL_PITCH_MASK)){
  DEBUG((DEBUG_ERROR,"DEGAS GCEFRAME guard base=%08x pitch=%08x unsupported\n",
    MmioRead32(DEGAS_OVL0_BASE_REG),MmioRead32(DEGAS_OVL0_PITCH_REG)));
  return FALSE;
 }
 // OVL1 must describe the same buffer geometry (dual-pipe panel).
 if(!DegasDisplayPitchSupported(MmioRead32(DEGAS_OVL1_PITCH_REG)&DEGAS_OVL_PITCH_MASK)){
  DEBUG((DEBUG_ERROR,"DEGAS GCEFRAME guard ovl1 pitch=%08x unsupported\n",MmioRead32(DEGAS_OVL1_PITCH_REG)));
  return FALSE;
 }
 return (MmioRead32(0x1400d00c)&0x80000000U)==0;
}
#endif
