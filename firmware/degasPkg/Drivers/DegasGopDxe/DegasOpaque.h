#ifndef DEGAS_OPAQUE_H_
#define DEGAS_OPAQUE_H_

#include "../../Include/DegasDisplay.h"

// MT6897 OVL layer0: pinned mtk_disp_ovl.c:115-147,2400-2415,2529-2539;
// installed mediatek-drm.ko mtk_ovl_layer_config confirms PITCH bit28.
// DRM XRGB8888 is little-endian B,G,R,X and maps to CON CFMT=2, no swaps.
// Reject PREMULTI/MAN (0x803000): its opaque behavior is not established.
#define DEGAS_OVL_ALPHA_MASK  0x000001ffU
#define DEGAS_OVL_BGRX_FORMAT 0x00002000U
// Pitch is not a single constant: the OVL pitch register holds whichever
// geometry LK programmed, so the readiness checks accept any supported one and
// never rewrite it to a literal (see Include/DegasDisplay.h).
#define DEGAS_OVL_PITCH       DEGAS_DISPLAY_PITCH

STATIC BOOLEAN mDegasOpaqueVerified;
STATIC BOOLEAN mDegasOpaqueRollbackFailed;

STATIC CONST UINTN mDegasOvlControls[4]={
  0x14402030,0x14602030,0x14402044,0x14602044
};

STATIC VOID DegasOvlReadControls(UINT32 Values[4]){
  for(UINTN I=0;I<4;I++)Values[I]=MmioRead32(mDegasOvlControls[I]);
}

// The pitch register is compared against every geometry this platform can
// hand off, masked to the pitch field. Hard-coding one value here is what made
// an OVL programmed with the other window's stride look "not ready".
STATIC BOOLEAN DegasOvlPitchReady(UINT32 PitchReg){
  return DegasDisplayPitchSupported(PitchReg & DEGAS_OVL_PITCH_MASK);
}

STATIC BOOLEAN DegasOvlOpaqueReady(VOID){
  UINT32 V[4];
  if(!mDegasOpaqueVerified || mDegasOpaqueRollbackFailed)return FALSE;
  DegasOvlReadControls(V);
  return V[0]==(DEGAS_OVL_BGRX_FORMAT|DEGAS_OVL_ALPHA_MASK) &&
         V[1]==(DEGAS_OVL_BGRX_FORMAT|DEGAS_OVL_ALPHA_MASK) &&
         DegasOvlPitchReady(V[2]) &&
         DegasOvlPitchReady(V[3]) &&
         (V[2]&DEGAS_OVL_CONST_BLEND) && (V[3]&DEGAS_OVL_CONST_BLEND);
}

STATIC BOOLEAN DegasOvlLegacyReady(VOID){
  return !mDegasOpaqueVerified && !mDegasOpaqueRollbackFailed &&
         DegasOvlPitchReady(MmioRead32(mDegasOvlControls[2])) &&
         DegasOvlPitchReady(MmioRead32(mDegasOvlControls[3]));
}

// Caller first verifies retained addresses/geometry/mutexes and DSI idle, at
// TPL_NOTIFY. No framebuffer access. Partial failures restore attempted writes.
STATIC EFI_STATUS DegasOvlSetupOpaque(VOID){
  UINT32 Original[4],Target[4],Readback[4];BOOLEAN Touched[4]={FALSE,FALSE,FALSE,FALSE};
  UINTN I;
  if(mDegasOpaqueRollbackFailed)return EFI_DEVICE_ERROR;
  if(mDegasOpaqueVerified)return DegasOvlOpaqueReady()?EFI_SUCCESS:EFI_DEVICE_ERROR;
  DegasOvlReadControls(Original);
  DEBUG((DEBUG_ERROR,"DEGAS OVL ALPHA before con0=%08x con1=%08x pitch0=%08x pitch1=%08x\n",
    Original[0],Original[1],Original[2],Original[3]));
  for(I=0;I<2;I++){
    // Accept any supported pitch, and refuse any pitch-register bit outside
    // the known pitch field and const-blend flag: an unknown field means this
    // is not the OVL control layout the opaque setup was validated against.
    if((Original[I]&~DEGAS_OVL_ALPHA_MASK)!=DEGAS_OVL_BGRX_FORMAT ||
       !DegasOvlPitchReady(Original[I+2]) ||
       (Original[I+2]&~DEGAS_OVL_PITCH_MASK&~DEGAS_OVL_CONST_BLEND)!=0)
      return EFI_UNSUPPORTED;
    // Preserve every field except the two explicitly selected alpha controls.
    Target[I]=Original[I]|DEGAS_OVL_ALPHA_MASK;
    Target[I+2]=Original[I+2]|DEGAS_OVL_CONST_BLEND;
  }
  for(I=0;I<4;I++){
    if(Original[I]==Target[I])continue;
    Touched[I]=TRUE;
    MmioWrite32(mDegasOvlControls[I],Target[I]);
    if(MmioRead32(mDegasOvlControls[I])!=Target[I])goto Rollback;
  }
  DegasOvlReadControls(Readback);
  for(I=0;I<4;I++)if(Readback[I]!=Target[I])goto Rollback;
  mDegasOpaqueVerified=TRUE;
  DEBUG((DEBUG_ERROR,"DEGAS OVL ALPHA opaque register readback verified con=%08x pitch=%08x\n",Target[0],Target[2]));
  return EFI_SUCCESS;

Rollback:
  DEBUG((DEBUG_ERROR,"DEGAS OVL ALPHA readback failed; restoring original controls\n"));
  for(I=4;I>0;I--)if(Touched[I-1])MmioWrite32(mDegasOvlControls[I-1],Original[I-1]);
  DegasOvlReadControls(Readback);
  for(I=0;I<4;I++)if(Readback[I]!=Original[I])mDegasOpaqueRollbackFailed=TRUE;
  DEBUG((DEBUG_ERROR,"DEGAS OVL ALPHA rollback_verified=%u con0=%08x con1=%08x pitch0=%08x pitch1=%08x\n",
    (UINT32)!mDegasOpaqueRollbackFailed,Readback[0],Readback[1],Readback[2],Readback[3]));
  return EFI_DEVICE_ERROR;
}

#endif
