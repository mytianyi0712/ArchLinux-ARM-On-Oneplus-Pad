#include <Library/IoLib.h>
#include <Library/BaseLib.h>
#include <Library/TimerLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/FrameBufferBltLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/MemoryMapHelperLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/PcdLib.h>

#include <Configuration/BootDevices.h>
#include "../../Include/DegasDisplay.h"
#include "../../Include/Protocol/DegasDisplayRefresh.h"
#include "DegasOpaque.h"

//
// Global Variables
//
STATIC FRAME_BUFFER_CONFIGURE *FrameBufferConfiguration;
STATIC EFI_STATUS EFIAPI DegasDisplayFlush(DEGAS_DISPLAY_REFRESH_PROTOCOL *This);
STATIC EFI_STATUS EFIAPI DegasDisplayLockCpu(DEGAS_DISPLAY_REFRESH_PROTOCOL *This);
STATIC BOOLEAN mDegasCpuRefreshLocked;
STATIC DEGAS_DISPLAY_REFRESH_PROTOCOL mDegasDisplayRefresh={DegasDisplayFlush,DegasDisplayLockCpu};
STATIC EFI_GUID mDegasDisplayRefreshGuid=DEGAS_DISPLAY_REFRESH_PROTOCOL_GUID;

// The protocol instance is used by the guards below, so it is declared before
// them; its member functions are defined further down.
STATIC EFI_STATUS FrameBufferQueryMode (
  IN  EFI_GRAPHICS_OUTPUT_PROTOCOL          *This,
  IN  UINT32                                 ModeNumber,
  OUT UINTN                                 *SizeOfInfo,
  OUT EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **Info
  );

STATIC EFI_STATUS FrameBufferSetMode (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This,
  IN UINT32                        ModeNumber
  );

STATIC EFI_STATUS FrameBufferGopBlt (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL      *This,
  IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL     *BltBuffer,
  IN EFI_GRAPHICS_OUTPUT_BLT_OPERATION  BltOperation OPTIONAL,
  IN UINTN                              SourceX,
  IN UINTN                              SourceY,
  IN UINTN                              DestinationX,
  IN UINTN                              DestinationY,
  IN UINTN                              Width,
  IN UINTN                              Height,
  IN UINTN                              Delta OPTIONAL
  );

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL mFrameBuffer = {
  FrameBufferQueryMode,
  FrameBufferSetMode,
  FrameBufferGopBlt,
  NULL
};

EFI_STATUS
FrameBufferQueryMode (
  IN  EFI_GRAPHICS_OUTPUT_PROTOCOL          *This,
  IN  UINT32                                 ModeNumber,
  OUT UINTN                                 *SizeOfInfo,
  OUT EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **Info)
{
  EFI_STATUS Status;

  if (This == NULL || SizeOfInfo == NULL || Info == NULL) return EFI_INVALID_PARAMETER;
  if(mDegasCpuRefreshLocked)return EFI_ACCESS_DENIED;
  if (ModeNumber != 0) return EFI_INVALID_PARAMETER;

  // Allocate Memory
  Status = gBS->AllocatePool (EfiBootServicesData, sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION), (VOID *)Info);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // Pass Info Size
  *SizeOfInfo = sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);

  // Pass Frame Buffer Infos
  CopyMem (*Info, This->Mode->Info, sizeof (**Info));

  return EFI_SUCCESS;
}

EFI_STATUS
FrameBufferSetMode (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This,
  IN UINT32                        ModeNumber)
{
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL Black = {0, 0, 0, 0};
  if (This == NULL || ModeNumber != 0) return EFI_UNSUPPORTED;
  // GOP SetMode must clear the visible display even when reselecting mode 0.
  return This->Blt (This, &Black, EfiBltVideoFill, 0, 0, 0, 0,
                   This->Mode->Info->HorizontalResolution,
                   This->Mode->Info->VerticalResolution, 0);
}


// Proven single-DSI/two-processing-pipe transfer from 2026-10-24 probes.
// Requires display MMIO mapped Device and framebuffer identity mapped.
STATIC BOOLEAN DegasDisplayIdle(VOID) {
  for (UINTN I=0; I<1000; ++I) {
    if ((MmioRead32(0x1400d00c) & BIT31)==0) return TRUE;
    MicroSecondDelay(100);
  }
  return FALSE;
}

//
// Two separate questions, kept separate because conflating them is what broke
// this driver:
//
//   1. Where may BltLib write, and what stride does it use?  That answer lives
//      in the published mode only (Mode->Info). BltLib built its configuration
//      from it, so the legacy alpha patch and the cache flush MUST use the same
//      Width/Height/PixelsPerScanLine. The old code patched rows at Y*11264
//      while BltLib wrote at Y*4992, so only row 0 ever matched.
//
//   2. Is the OVL still the LK handoff this firmware owns?  That answer comes
//      from the layer registers, which LK programmed and which may legitimately
//      describe either supported geometry (see Include/DegasDisplay.h). There
//      is no single "true" constant here, so the guard accepts any supported
//      pitch at a base inside the reserved span.
//
STATIC BOOLEAN DegasDisplaySurface(
  OUT UINT64 *Base,
  OUT UINT32 *Pitch,
  OUT UINT32 *Width,
  OUT UINT32 *Height)
{
  // Prefer the published mode: BltLib built its configuration from exactly
  // these fields, so any addressing derived from them matches what it wrote.
  if ((mFrameBuffer.Mode != NULL) && (mFrameBuffer.Mode->Info != NULL) &&
      DegasDisplayGeometryConsistent(
        mFrameBuffer.Mode->Info->HorizontalResolution,
        mFrameBuffer.Mode->Info->VerticalResolution,
        (mFrameBuffer.Mode->Info->PixelFormat == PixelBlueGreenRedReserved8BitPerColor) ? 32 : 0,
        mFrameBuffer.Mode->Info->PixelsPerScanLine)) {
    if (Base   != NULL) *Base   = mFrameBuffer.Mode->FrameBufferBase;
    if (Pitch  != NULL) *Pitch  = mFrameBuffer.Mode->Info->PixelsPerScanLine * sizeof(UINT32);
    if (Width  != NULL) *Width  = mFrameBuffer.Mode->Info->HorizontalResolution;
    if (Height != NULL) *Height = mFrameBuffer.Mode->Info->VerticalResolution;
    return TRUE;
  }

  // Fall back to the compile-time handoff geometry. This covers the window
  // between driver load and mode publication, and any consumer that narrowed
  // Mode->Info (the diagnostic inset): the surface the hardware scans and
  // BltLib was configured with is still the full published one.
  if (Base   != NULL) *Base   = DEGAS_DISPLAY_VRAM_BASE;
  if (Pitch  != NULL) *Pitch  = DEGAS_DISPLAY_PITCH;
  if (Width  != NULL) *Width  = DEGAS_DISPLAY_WIDTH;
  if (Height != NULL) *Height = DEGAS_DISPLAY_HEIGHT;

  // The fallback is only valid while the span is the one this build expects.
  return DegasDisplayInReserved(DEGAS_DISPLAY_VRAM_BASE,
                                (UINT64)DEGAS_DISPLAY_PITCH * DEGAS_DISPLAY_HEIGHT);
}

STATIC BOOLEAN DegasDisplayHardwareGuard(VOID) {
  UINT32 OvlPitch;
  UINT64 OvlBase;
  UINT32 OvlHeight;

  // DSI CON_CTRL (0x1400d014) is intentionally not checked: LK leaves it
  // non-zero, and it is not a display-ownership precondition. DSI busy is a
  // separate precondition verified by DegasDisplayIdle.
  if (!DegasDisplaySurface(NULL,NULL,NULL,NULL)) return FALSE;

  OvlPitch = MmioRead32(DEGAS_OVL0_PITCH_REG) & DEGAS_OVL_PITCH_MASK;
  if (!DegasDisplayPitchSupported(OvlPitch)) {
    DEBUG((DEBUG_ERROR,"DEGAS OVL guard: unsupported pitch %u in %08x\n",
      OvlPitch,(UINT32)MmioRead32(DEGAS_OVL0_PITCH_REG)));
    return FALSE;
  }

  OvlHeight = DegasDisplayHeightForPitch(OvlPitch);
  // The register holds only the low 32 bits; the whole span is below 4 GiB, so
  // zero-extension is exact. LK only ever programs a page-aligned layer start,
  // so an unaligned value means the register is not describing our surface
  // (or is being written while we read it) - refuse rather than draw on it.
  OvlBase = MmioRead32(DEGAS_OVL0_BASE_REG);
  if ((OvlBase & (SIZE_4KB - 1)) != 0) {
    DEBUG((DEBUG_ERROR,"DEGAS OVL guard: unaligned base %lx\n",OvlBase));
    return FALSE;
  }

  if (!DegasDisplayInReserved(OvlBase,(UINT64)OvlPitch * OvlHeight)) {
    DEBUG((DEBUG_ERROR,"DEGAS OVL guard: base %lx + %u*%u outside Display Reserved\n",
      OvlBase,OvlPitch,OvlHeight));
    return FALSE;
  }

  return TRUE;
}
STATIC EFI_STATUS DegasDisplayPrepareOpaque(VOID){
  if(!DegasDisplayHardwareGuard())return EFI_UNSUPPORTED;
  if(!DegasDisplayIdle())return EFI_TIMEOUT;
  return DegasOvlSetupOpaque();
}
STATIC EFI_STATUS DegasDisplayRefresh(VOID) {
  UINT64 Base;
  UINT32 Pitch, Width, Height;

  if(mDegasCpuRefreshLocked)return EFI_ACCESS_DENIED;
  if(!DegasDisplaySurface(&Base,&Pitch,&Width,&Height))return EFI_UNSUPPORTED;
  if(mDegasOpaqueVerified){
    if(!DegasOvlOpaqueReady())return EFI_DEVICE_ERROR;
  }else if(!DegasOvlLegacyReady())return EFI_UNSUPPORTED;
  // OPD bring-up: LK already started DSI/panel. Only latch the OVL shadow
  // registers and the four mutex modules; do not touch DSI timing/start.
  // Flush exactly the surface BltLib drew into: base and Pitch*Height both
  // come from Mode->Info, never from a register or a literal.
  WriteBackDataCacheRange((VOID *)(UINTN)Base,(UINTN)Pitch*Height);
  MmioOr32(0x14401020,1);
  MmioOr32(0x14601020,1);
  MmioOr32(0x14001020,1);
  MmioOr32(0x14201020,1);
  DEBUG((DEBUG_ERROR,"DEGAS OVL OPD commit-only base=%lx pitch=%u h=%u w=%u\n",
    Base,Pitch,Height,Width));
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI DegasDisplayFlush(DEGAS_DISPLAY_REFRESH_PROTOCOL *This){
  EFI_STATUS Status;
  if(This!=&mDegasDisplayRefresh)return EFI_INVALID_PARAMETER;
  if(mDegasCpuRefreshLocked)return EFI_ACCESS_DENIED;
  if(!mDegasOpaqueVerified){
    DEBUG((DEBUG_ERROR,"DEGAS DISPLAY direct flush unsupported: opaque setup not verified\n"));
    return EFI_UNSUPPORTED;
  }
  Status=DegasDisplayRefresh();
  DEBUG((DEBUG_ERROR,"DEGAS DISPLAY commit-only flush=%r\n",Status));
  return Status;
}
STATIC EFI_STATUS EFIAPI DegasDisplayLockCpu(DEGAS_DISPLAY_REFRESH_PROTOCOL *This){
  if(This!=&mDegasDisplayRefresh)return EFI_INVALID_PARAMETER;
  mDegasCpuRefreshLocked=TRUE;
  MemoryFence();
  return EFI_SUCCESS;
}

EFI_STATUS
FrameBufferGopBlt (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL      *This,
  IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL     *BltBuffer,
  IN EFI_GRAPHICS_OUTPUT_BLT_OPERATION  BltOperation OPTIONAL,
  IN UINTN                              SourceX,
  IN UINTN                              SourceY,
  IN UINTN                              DestinationX,
  IN UINTN                              DestinationY,
  IN UINTN                              Width,
  IN UINTN                              Height,
  IN UINTN                              Delta OPTIONAL)
{
  EFI_STATUS Status;
  EFI_TPL    Tpl;
  STATIC UINTN BltLogCount = 0;

  if (BltOperation == EfiBltBufferToVideo && BltLogCount < 60) {
    DEBUG ((DEBUG_ERROR, "OPDBLT B2V src=%u,%u dst=%u,%u wh=%u,%u delta=%u buf=%lx\n",
      SourceX, SourceY, DestinationX, DestinationY, Width, Height, Delta, (UINT64)(UINTN)BltBuffer));
    BltLogCount++;
  } else if (BltOperation == EfiBltVideoFill && BltLogCount < 30) {
    DEBUG ((DEBUG_ERROR, "OPDBLT FILL dst=%u,%u wh=%u,%u delta=%u buf=%lx\n",
      DestinationX, DestinationY, Width, Height, Delta, (UINT64)(UINTN)BltBuffer));
    BltLogCount++;
  }

  // Check before even calling Boot Services after display ownership transfer.
  if(mDegasCpuRefreshLocked)return EFI_ACCESS_DENIED;
  // Raise TPL Level
  Tpl = gBS->RaiseTPL (TPL_NOTIFY);

  if(BltOperation!=EfiBltVideoToBltBuffer){
    if(!DegasDisplayHardwareGuard()) {Status=EFI_UNSUPPORTED;goto Done;}
    if(mDegasOpaqueVerified){
      if(!DegasOvlOpaqueReady()){Status=EFI_DEVICE_ERROR;goto Done;}
    }else if(!DegasOvlLegacyReady()){Status=EFI_UNSUPPORTED;goto Done;}
  }

  // Draw to Frame Buffer
  Status = FrameBufferBlt (FrameBufferConfiguration, BltBuffer, BltOperation, SourceX, SourceY, DestinationX, DestinationY, Width, Height, Delta);

  if (!EFI_ERROR(Status) && BltOperation != EfiBltVideoToBltBuffer) {
    UINT64 Base;
    UINT32 Pitch, SurfaceWidth, SurfaceHeight;

    // Validate the rectangle against the surface the hardware is scanning, and
    // record the rectangle so the legacy alpha patch below can address it with
    // the same stride BltLib used. Previously this compared against 2800x2000
    // and walked rows at Y*11264 while BltLib had written them at Y*4992, so
    // only row 0 was ever patched.
    if (!DegasDisplaySurface(&Base,&Pitch,&SurfaceWidth,&SurfaceHeight)) {
      Status = EFI_UNSUPPORTED;
      goto Done;
    }

    if (DestinationX >= SurfaceWidth || DestinationY >= SurfaceHeight ||
        Width > SurfaceWidth - DestinationX ||
        Height > SurfaceHeight - DestinationY) {
      Status = EFI_INVALID_PARAMETER;
    } else {
      // Legacy CPU-alpha workaround. Apply it only when opaque hardware setup
      // was not verified; rows are addressed with Pitch (from Mode->Info, the
      // stride BltLib just used), never with the OVL register or a literal.
      if(!mDegasOpaqueVerified) {
        for (UINTN Y = DestinationY; Y < DestinationY + Height; ++Y) {
          volatile UINT32 *Row = (volatile UINT32 *)(UINTN)(Base + Y * Pitch);
          for (UINTN X = DestinationX; X < DestinationX + Width; ++X) Row[X] |= 0xff000000U;
        }
      }
      Status = DegasDisplayRefresh();
    }
  }

  // Restore TPL Level
Done:
  gBS->RestoreTPL (Tpl);

  return Status;
}


EFI_STATUS
GetFrameBufferInfos (
  OUT EFI_PHYSICAL_ADDRESS *BaseAddress,
  OUT UINT32               *Width,
  OUT UINT32               *Height,
  OUT UINT32               *ColorDepth,
  OUT UINT32               *PixelsPerScanLine,
  OUT UINTN                *FrameBufferSize)
{
  EFI_MEMORY_REGION_DESCRIPTOR FrameBufferRegion;
  UINT64                       BytesPerScanLine;
  UINT64                       SurfaceSize;

  // OPD2407: the published surface is the ATAG video window LK reserved for
  // layer 0 (0xfcc2f000, 0x33d0000 bytes) inside the larger "Display
  // Reserved" span. See Include/DegasDisplay.h for why both numbers exist.
  *BaseAddress = DEGAS_DISPLAY_VRAM_BASE;
  FrameBufferRegion.Address = *BaseAddress;
  FrameBufferRegion.Length  = DEGAS_DISPLAY_VRAM_SIZE;

  *Width      = FixedPcdGet32 (PcdFrameBufferWidth);
  *Height     = FixedPcdGet32 (PcdFrameBufferHeight);
  *ColorDepth = FixedPcdGet8 (PcdFrameBufferColorDepth);
  *PixelsPerScanLine = FixedPcdGet32 (PcdFrameBufferPixelsPerScanLine);
  if (*PixelsPerScanLine == 0) {
    *PixelsPerScanLine = *Width;
  }

  if (*Width < 640 || *Height < 475) {
    DEBUG ((EFI_D_ERROR, "Frame Buffer Resolution is too Small!\n"));
    return EFI_UNSUPPORTED;
  }
  if (*PixelsPerScanLine < *Width) {
    DEBUG ((EFI_D_ERROR, "Frame Buffer PixelsPerScanLine is smaller than the visible width!\n"));
    return EFI_UNSUPPORTED;
  }
  // degas.dsc and this driver's guard must describe the same surface. If they
  // disagree, the guards would validate one geometry while BltLib writes
  // another - which is exactly how the 2800/2000/11264 mode came to reject
  // every fill. Fail the load instead of publishing an unsupported mode.
  if (!DegasDisplayGeometryConsistent (*Width, *Height, *ColorDepth, *PixelsPerScanLine)) {
    DEBUG ((EFI_D_ERROR,
      "Frame Buffer mode %ux%u/%u bpp/ppsl %u is not the OPD2407 handoff geometry!\n",
      *Width, *Height, *ColorDepth, *PixelsPerScanLine));
    return EFI_UNSUPPORTED;
  }
  if ((*ColorDepth != 16) && (*ColorDepth != 24) && (*ColorDepth != 32)) {
    DEBUG ((EFI_D_ERROR, "Color Depth %u is not Supported!\n", *ColorDepth));
    return EFI_UNSUPPORTED;
  }

  BytesPerScanLine = (UINT64)*PixelsPerScanLine * (*ColorDepth / 8);
  if ((BytesPerScanLine > MAX_UINTN) ||
      ((*Height != 0) && (BytesPerScanLine > (MAX_UINT64 / *Height)))) {
    DEBUG ((EFI_D_ERROR, "Frame Buffer dimensions overflow the address space!\n"));
    return EFI_BAD_BUFFER_SIZE;
  }
  SurfaceSize = BytesPerScanLine * *Height;
  DEBUG((DEBUG_ERROR,"OPD FB base=%lx w=%u h=%u bpp=%u stride=%u size=%lx region=%lx\n",
    (UINT64)*BaseAddress,*Width,*Height,*ColorDepth,*PixelsPerScanLine,(UINT64)SurfaceSize,(UINT64)FrameBufferRegion.Length));
  if ((SurfaceSize > MAX_UINTN) || (SurfaceSize > FrameBufferRegion.Length)) {
    DEBUG ((EFI_D_ERROR, "Frame Buffer surface exceeds the Display Reserved region!\n"));
    return EFI_BAD_BUFFER_SIZE;
  }
  *FrameBufferSize = (UINTN)SurfaceSize;
  return EFI_SUCCESS;
}

EFI_STATUS
AllocateGopMemory ()
{
  EFI_STATUS Status;

  // Allocate Memory
  Status = gBS->AllocatePool (EfiBootServicesData, sizeof (EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE), (VOID *)&mFrameBuffer.Mode);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "Failed to Allocate Memory for GOP Mode! Status = %r\n", Status));
    return Status;
  }

  // Clear Memory
  ZeroMem (mFrameBuffer.Mode, sizeof (EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE));

  // Allocate Memory
  Status = gBS->AllocatePool (EfiBootServicesData, sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION), (VOID *)&mFrameBuffer.Mode->Info);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "Failed to Allocate Memory for GOP Info! Status = %r\n", Status));
    return Status;
  }

  // Clear Memory
  ZeroMem (mFrameBuffer.Mode->Info, sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION));

  return EFI_SUCCESS;
}

EFI_STATUS
SetFrameBufferModeDetails (
  IN EFI_PHYSICAL_ADDRESS BaseAddress,
  IN UINT32               Width,
  IN UINT32               Height,
  IN UINT32               ColorDepth,
  IN UINT32               PixelsPerScanLine,
  IN UINTN                FrameBufferSize)
{
  // Set Info Size
  mFrameBuffer.Mode->SizeOfInfo = sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);

  // Set Mode Infos
  mFrameBuffer.Mode->MaxMode = 1;
  mFrameBuffer.Mode->Mode    = 0;

  // Set Frame Buffer Range
  mFrameBuffer.Mode->FrameBufferBase = BaseAddress;
  mFrameBuffer.Mode->FrameBufferSize = FrameBufferSize;

  // Set Mode Info Version
  mFrameBuffer.Mode->Info->Version = 0;

  // Set Frame Buffer Infos
  mFrameBuffer.Mode->Info->HorizontalResolution = Width;
  mFrameBuffer.Mode->Info->VerticalResolution   = Height;
  mFrameBuffer.Mode->Info->PixelsPerScanLine    = PixelsPerScanLine;

  // Set Pixel Format
  switch (ColorDepth) {
    case 32:
      mFrameBuffer.Mode->Info->PixelFormat = PixelBlueGreenRedReserved8BitPerColor;
      break;

    case 24:
      mFrameBuffer.Mode->Info->PixelFormat                   = PixelBitMask;
      mFrameBuffer.Mode->Info->PixelInformation.RedMask      = 0x00FF0000;
      mFrameBuffer.Mode->Info->PixelInformation.GreenMask    = 0x0000FF00;
      mFrameBuffer.Mode->Info->PixelInformation.BlueMask     = 0x000000FF;
      mFrameBuffer.Mode->Info->PixelInformation.ReservedMask = 0x00000000;
      break;

    case 16:
      mFrameBuffer.Mode->Info->PixelFormat                   = PixelBitMask;
      mFrameBuffer.Mode->Info->PixelInformation.RedMask      = 0x0000F800;
      mFrameBuffer.Mode->Info->PixelInformation.GreenMask    = 0x000007E0;
      mFrameBuffer.Mode->Info->PixelInformation.BlueMask     = 0x0000001F;
      mFrameBuffer.Mode->Info->PixelInformation.ReservedMask = 0x00000000;
      break;

    default:
      DEBUG ((EFI_D_ERROR, "Color Depth %u is not Supported!\n", ColorDepth));
      return EFI_UNSUPPORTED;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
CreateFrameBufferConfig (IN EFI_PHYSICAL_ADDRESS BaseAddress)
{
  EFI_STATUS Status;

  // Set Configuration Size
  STATIC UINTN FrameBufferConfigurationSize = 0;

  // Get Frame Buffer Configuration Size
  FrameBufferBltConfigure ((VOID *)(UINTN)BaseAddress, mFrameBuffer.Mode->Info, FrameBufferConfiguration, &FrameBufferConfigurationSize);

  // Allocate Memory
  FrameBufferConfiguration = AllocatePool (FrameBufferConfigurationSize);
  if (FrameBufferConfiguration == NULL) {
    DEBUG ((EFI_D_ERROR, "Failed to Allocate Memory for the Frame Buffer Configuration!\n"));
    return EFI_OUT_OF_RESOURCES;
  }

  // Create FrameBufferBltLib Configuration
  Status = FrameBufferBltConfigure ((VOID *)(UINTN)BaseAddress, mFrameBuffer.Mode->Info, FrameBufferConfiguration, &FrameBufferConfigurationSize);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "Failed to Create the Frame Buffer Configuration! Status = %r\n", Status));
    return Status;
  }

  return EFI_SUCCESS;
}

VOID
FreeMemoryBuffers ()
{
  // Free Buffer
  if (mFrameBuffer.Mode->Info != NULL) {
    gBS->FreePool (mFrameBuffer.Mode->Info);
  }

  // Free Buffer
  if (mFrameBuffer.Mode != NULL) {
    gBS->FreePool (mFrameBuffer.Mode);
  }

  // Free Buffer
  if (FrameBufferConfiguration != NULL) {
    FreePool (FrameBufferConfiguration);
  }
}

EFI_STATUS
EFIAPI
RegisterFrameBuffer (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE *SystemTable)
{
  EFI_STATUS           Status;
  EFI_PHYSICAL_ADDRESS BaseAddress;
  UINT32               Width;
  UINT32               Height;
  UINT32               ColorDepth;
  UINT32               PixelsPerScanLine;
  UINTN                FrameBufferSize;
  EFI_STATUS           OpaqueStatus;
  EFI_TPL              OpaqueTpl;

  // Get Frame Buffer Infos
  Status = GetFrameBufferInfos (
             &BaseAddress,
             &Width,
             &Height,
             &ColorDepth,
             &PixelsPerScanLine,
             &FrameBufferSize
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // Allocate Memory
  Status = AllocateGopMemory ();
  if (EFI_ERROR (Status)) {
    goto cleanup;
  }

  // Set Frame Buffer Mode Details
  Status = SetFrameBufferModeDetails (
             BaseAddress,
             Width,
             Height,
             ColorDepth,
             PixelsPerScanLine,
             FrameBufferSize
             );
  if (EFI_ERROR (Status)) {
    goto cleanup;
  }

  // Create Frame Buffer Config
  Status = CreateFrameBufferConfig (BaseAddress);
  if (EFI_ERROR (Status)) {
    goto cleanup;
  }

  // Register GOP Protocol
  // Do not touch OVL alpha/pitch at load time: the LK-programmed controls are
  // already valid (con=21ff, pitch=2c00). Touching them before BDS has been
  // observed to abort DegasGopDxe load, leaving BDS without a GOP.
  OpaqueTpl=0;
  OpaqueStatus=EFI_SUCCESS;
  DEBUG((DEBUG_ERROR,"DEGAS GOP OPD passive setup=%r opaque=%u\n",
    OpaqueStatus,(UINT32)mDegasOpaqueVerified));
  Status = gBS->InstallMultipleProtocolInterfaces (&ImageHandle, &gEfiDevicePathProtocolGuid, &DisplayDevicePath, &gEfiGraphicsOutputProtocolGuid, &mFrameBuffer,
    &mDegasDisplayRefreshGuid,&mDegasDisplayRefresh,NULL);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "Failed to Register GOP Protocol!\n"));
    ASSERT_EFI_ERROR (Status);
  }

  return EFI_SUCCESS;

cleanup:
  // Free Memory Buffers
  FreeMemoryBuffers ();

  return Status;
}
