/** @file
  Locate and validate the VCP firmware image in the UFS vcp_a/vcp_b partition.

  This driver is deliberately read-only.  It does not touch the LK_RESV block
  at 0xbe300000: the VCP may still be running there, and an access from the
  non-secure world has historically reset the whole SoC.  It only proves that
  UEFI can find and read the exact bytes a later preload stage would write,
  and publishes the result for the running OS.

  The optional DEGAS_VCP_PROBE build flag adds a single 32-byte read of the
  reserved block.  It is off by default and must only be enabled for a
  supervised experiment: a read of that block can reset the device.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/MemoryAllocationHelperLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

#include <Protocol/BlockIo.h>
#include <Protocol/PartitionInfo.h>

#include "VcpImage.h"

/* Enough to cover both payloads: the DRAM part ends at 0x1dd110. */
#define VCP_COVER_BYTES     0x1e0000u

/* The reserved span reported by /proc/iomem: 0xbe300000-0xbfffffff.  The
 * VCP code window itself is the first 8 MiB; the coredump sits at +6 MiB. */
#define VCP_RESV_BASE       0xbe300000ull
#define VCP_RESV_SIZE       0x800000ull
#define VCP_LOADER_PA       0xbe500000ull
#define VCP_FIRMWARE_PA     0xbe502000ull
#define VCP_DRAM_PA         0xbe700000ull

/* VCP TCM as seen from the AP.  Linux reads this block directly, so a read
 * here does not reset the SoC; it is the safe half of the probe. */
#define VCP_TCM_BASE        0x1ea00000ull
#define VCP_TCM_SIZE        0x40000ull
#define VCP_TCM_LOADER_WORD 0x0001a891u

/* Android bootloader_control lives at offset 2048 of the misc partition. */
#define VCP_BCB_OFFSET      2048u
#define VCP_BCB_CRC_BYTES   28u
#define VCP_BCB_MAGIC       0x42414342u

STATIC EFI_GUID  mOpdVcpGuid = {
  0xea5ce692, 0xd667, 0x4b07,
  { 0xa2, 0xad, 0xdf, 0x82, 0x07, 0x8d, 0xd6, 0xdc }
};

/**
  Bounded comparison of a 36-character GPT name with a NUL-terminated string.
**/
STATIC
BOOLEAN
VcpGptNameEq (
  IN CONST CHAR16  *Field,
  IN CONST CHAR16  *Want
  )
{
  UINTN  Index;

  for (Index = 0; Index < 36; Index++) {
    if (Field[Index] != Want[Index]) {
      return FALSE;
    }

    if (Want[Index] == 0) {
      return TRUE;
    }
  }

  return FALSE;
}

STATIC
EFI_STATUS
VcpFindPartition (
  IN  CONST CHAR16          *Name,
  OUT EFI_BLOCK_IO_PROTOCOL **BlockIo
  )
{
  EFI_STATUS                   Status;
  EFI_HANDLE                   *Handles;
  UINTN                        Count;
  UINTN                        Index;
  EFI_PARTITION_INFO_PROTOCOL  *Info;

  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (
                   ByProtocol,
                   &gEfiPartitionInfoProtocolGuid,
                   NULL,
                   &Count,
                   &Handles
                   );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = EFI_NOT_FOUND;

  for (Index = 0; Index < Count; Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (
                     Handles[Index],
                     &gEfiPartitionInfoProtocolGuid,
                     (VOID **)&Info
                     )))
    {
      continue;
    }

    if ((Info->Type != PARTITION_TYPE_GPT) ||
        !VcpGptNameEq (Info->Info.Gpt.PartitionName, Name))
    {
      continue;
    }

    Status = gBS->HandleProtocol (
                    Handles[Index],
                    &gEfiBlockIoProtocolGuid,
                    (VOID **)BlockIo
                    );
    break;
  }

  FreePool (Handles);
  return Status;
}

/**
  Read the Android bootloader_control block from the misc partition and return
  the active slot letter.  CheckpointDxe uses the same source; keeping the
  lookup local avoids a dependency on its internal state.  Any malformed or
  missing block falls back to slot a, matching the bootloader.
**/
STATIC
CHAR16
VcpReadActiveSlot (
  VOID
  )
{
  EFI_STATUS            Status;
  EFI_BLOCK_IO_PROTOCOL *BlockIo;
  UINT8                 *Buffer;
  UINTN                 BlockSize;
  UINTN                 ReadBytes;
  CONST UINT8           *Bcb;
  CHAR16                Slot;

  Slot = L'a';

  if (EFI_ERROR (VcpFindPartition (L"misc", &BlockIo)) ||
      (BlockIo == NULL) || (BlockIo->Media == NULL))
  {
    return Slot;
  }

  BlockSize = BlockIo->Media->BlockSize;
  if (BlockSize == 0) {
    return Slot;
  }

  ReadBytes = ((2048 + 32 + BlockSize - 1) / BlockSize) * BlockSize;
  Buffer    = AllocatePages (EFI_SIZE_TO_PAGES (ReadBytes));
  if (Buffer == NULL) {
    return Slot;
  }

  Status = BlockIo->ReadBlocks (
                      BlockIo,
                      BlockIo->Media->MediaId,
                      0,
                      ReadBytes,
                      Buffer
                      );
  if (!EFI_ERROR (Status)) {
    Bcb = Buffer + VCP_BCB_OFFSET;
    if ((ReadUnaligned32 ((CONST VOID *)(Bcb + 4)) == VCP_BCB_MAGIC) &&
        (Bcb[8] <= 2) && (Bcb[9] <= 3) &&
        (ReadUnaligned32 ((CONST VOID *)(Bcb + 28)) ==
         CalculateCrc32 ((VOID *)Bcb, VCP_BCB_CRC_BYTES)) &&
        (Bcb[0] == '_') && (Bcb[2] == 0) &&
        ((Bcb[1] == 'a') || (Bcb[1] == 'b')))
    {
      Slot = (CHAR16)Bcb[1];
    }
  }

  FreePages (Buffer, EFI_SIZE_TO_PAGES (ReadBytes));
  return Slot;
}

/**
  Publish a compact status string as a runtime variable so the OS can read it
  from efivarfs without parsing the firmware console log.
**/
STATIC
VOID
VcpPublishVariable (
  IN CONST CHAR16  *Name,
  IN CONST CHAR8   *Text
  )
{
  UINTN   Size;
  VOID    *Old;
  UINTN   OldSize;
  EFI_STATUS  Status;

  Size = AsciiStrLen (Text) + 1;

  /* Rewriting an unchanged value only churns the (emulated) variable store. */
  OldSize = 0;
  Status  = gRT->GetVariable ((CHAR16 *)Name, &mOpdVcpGuid, NULL, &OldSize, NULL);
  if (Status == EFI_BUFFER_TOO_SMALL) {
    Old = AllocatePool (OldSize);
    if (Old != NULL) {
      if (!EFI_ERROR (gRT->GetVariable ((CHAR16 *)Name, &mOpdVcpGuid, NULL,
                                        &OldSize, Old)) &&
          (OldSize == Size) && (AsciiStrCmp (Old, Text) == 0))
      {
        FreePool (Old);
        return;
      }

      FreePool (Old);
    }
  }

  Status = gRT->SetVariable (
                  (CHAR16 *)Name,
                  &mOpdVcpGuid,
                  EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                  Size,
                  (VOID *)Text
                  );
  DEBUG ((DEBUG_INFO, "DEGAS VCP variable %s: %r\n", Name, Status));
}

STATIC
VOID
VcpPublishStatus (
  IN CONST CHAR8  *Text
  )
{
  VcpPublishVariable (L"OpdVcpImage", Text);
}

#if defined (DEGAS_VCP_PROBE) && (DEGAS_VCP_PROBE + 0)
/**
  Read the AP-visible VCP TCM.

  This is the safe half of the probe: Linux reads the same block through an
  ioremap.  TCM[0] is the loader's first instruction (c.j 0x54); the words at
  +4 are the vcp_region_info that LK patches at boot.  TCM[0x2000] is the
  first instruction of the firmware body and is zero until the loader's
  memcpy has completed.
**/
STATIC
VOID
VcpProbeTcm (
  VOID
  )
{
  EFI_STATUS  Status;
  volatile UINT32  *Tcm;
  CHAR8       ProbeText[192];

  Status = MapMemoryRegion (VCP_TCM_BASE, VCP_TCM_SIZE, EfiMemoryMappedIO);
  DEBUG ((DEBUG_ERROR, "DEGAS VCP tcm map %lx/%lx: %r\n",
          VCP_TCM_BASE, VCP_TCM_SIZE, Status));
  if (EFI_ERROR (Status)) {
    return;
  }

  Tcm = (volatile UINT32 *)(UINTN)VCP_TCM_BASE;
  DEBUG ((DEBUG_ERROR,
          "DEGAS VCP tcm word0=%08x expect=%08x info: loader=%08x/%08x fw=%08x/%08x dram=%08x/%08x struct=%08x pa=%08x body2000=%08x\n",
          Tcm[0], VCP_TCM_LOADER_WORD,
          Tcm[1], Tcm[2],
          Tcm[3], Tcm[4],
          Tcm[5], Tcm[6],
          Tcm[8], Tcm[18],
          Tcm[0x2000 / 4]));

  AsciiSPrint (
    ProbeText,
    sizeof (ProbeText),
    "tcm0=%08x loader=%08x/%08x fw=%08x/%08x dram=%08x/%08x struct=%08x pa=%08x body2000=%08x",
    Tcm[0],
    Tcm[1], Tcm[2],
    Tcm[3], Tcm[4],
    Tcm[5], Tcm[6],
    Tcm[8], Tcm[18],
    Tcm[0x2000 / 4]
    );
  VcpPublishVariable (L"OpdVcpProbe", ProbeText);
}
#endif

#if defined (DEGAS_VCP_PROBE_RESV) && (DEGAS_VCP_PROBE_RESV + 0)
/**
  Minimal read of the reserved block.  A reset here means the non-secure world
  cannot even observe the block; it says nothing about what the VCP sees.
  Every word is printed before the next access so a hard reset still leaves
  the last good value in the console log.
**/
STATIC
VOID
VcpProbeReserved (
  VOID
  )
{
  EFI_STATUS  Status;
  volatile UINT32  *Base;
  volatile UINT32  *Loader;
  volatile UINT32  *Firmware;
  volatile UINT32  *Dram;

  Status = MapMemoryRegion (VCP_RESV_BASE, VCP_RESV_SIZE, EfiMemoryMappedIO);
  DEBUG ((DEBUG_ERROR, "DEGAS VCP resv map %lx/%lx: %r\n",
          VCP_RESV_BASE, VCP_RESV_SIZE, Status));
  if (EFI_ERROR (Status)) {
    return;
  }

  /* The next accesses may reset the SoC; leave a marker first. */
  DEBUG ((DEBUG_ERROR, "DEGAS VCP resv probe begin base=%lx loader=%lx fw=%lx dram=%lx\n",
          VCP_RESV_BASE, VCP_LOADER_PA, VCP_FIRMWARE_PA, VCP_DRAM_PA));

  Base = (volatile UINT32 *)(UINTN)VCP_RESV_BASE;
  Loader = (volatile UINT32 *)(UINTN)VCP_LOADER_PA;
  Firmware = (volatile UINT32 *)(UINTN)VCP_FIRMWARE_PA;
  Dram = (volatile UINT32 *)(UINTN)VCP_DRAM_PA;

  MemoryFence ();
  DEBUG ((DEBUG_ERROR, "DEGAS VCP resv base0=%08x\n", Base[0]));

  MemoryFence ();
  DEBUG ((DEBUG_ERROR, "DEGAS VCP resv loader0=%08x expect=%08x\n",
          Loader[0], VCP_TCM_LOADER_WORD));

  MemoryFence ();
  DEBUG ((DEBUG_ERROR, "DEGAS VCP resv fw0=%08x expect=%08x\n",
          Firmware[0], VCP_TCM_LOADER_WORD));

  MemoryFence ();
  DEBUG ((DEBUG_ERROR, "DEGAS VCP resv fw2000=%08x dram0=%08x\n",
          Firmware[0x2000 / 4], Dram[0]));
}
#endif

//
// State for the deferred inspection. Declared before VcpInspectPartition so
// that function can report whether its failure was transient.
//
STATIC BOOLEAN   mDegasVcpInspected;
STATIC BOOLEAN   mDegasVcpDeferred;
// One notify per protocol: BlockIo is installed first by UfsBlockIoTest, and
// PartitionInfo only after PartitionDxe connects, so a BlockIo-only notify
// would fire while the partition list is still empty.
STATIC EFI_EVENT mDegasVcpBlockIoEvent;
STATIC EFI_EVENT mDegasVcpPartInfoEvent;
STATIC VOID      *mDegasVcpRegistration;
// Bound on retries: a partition that is readable but never parses must not
// keep a live callback and a re-read for the rest of the boot.
#define DEGAS_VCP_MAX_ATTEMPTS 3U
STATIC UINTN     mDegasVcpAttempts;
// PartitionInfo handles appear one per partition as PartitionDxe connects, so
// a "vcp_x not found" seen while this count is still growing is an enumeration
// race, not a final answer.
STATIC UINTN     mDegasVcpPartitionsSeen;

// Returns TRUE when the result is final, FALSE when the storage stack may
// still be settling and the notify should keep the retry armed.
STATIC
BOOLEAN
VcpInspectPartition (
  IN UINTN  PartitionCount
  )
{
  EFI_STATUS           Status;
  EFI_BLOCK_IO_PROTOCOL *BlockIo;
  UINT8                *Buffer;
  UINTN                 ReadBytes;
  UINTN                 Blocks;
  VCP_IMAGE_INFO        Info;
  BOOLEAN               Parsed;
  BOOLEAN               Match;
  BOOLEAN               Enumerating;
  CHAR8                 Text[192];
  CHAR16                ActiveSlot;
  CHAR16                SlotName[8];
  CHAR8                 PartName[8];

  // Did the partition list grow since the previous attempt? If it did, a
  // missing vcp partition may simply not be enumerated yet.
  Enumerating = (PartitionCount > mDegasVcpPartitionsSeen);
  if (Enumerating) {
    mDegasVcpPartitionsSeen = PartitionCount;
  }

  ActiveSlot = VcpReadActiveSlot ();
  SlotName[0] = L'v';
  SlotName[1] = L'c';
  SlotName[2] = L'p';
  SlotName[3] = L'_';
  SlotName[4] = ActiveSlot;
  SlotName[5] = 0;

  AsciiSPrint (PartName, sizeof (PartName), "vcp_%c", (CHAR8)ActiveSlot);
  BlockIo = NULL;
  Status  = VcpFindPartition (SlotName, &BlockIo);

  if (EFI_ERROR (Status)) {
    SlotName[4] = (ActiveSlot == L'a') ? L'b' : L'a';
    AsciiSPrint (PartName, sizeof (PartName), "vcp_%c", (CHAR8)SlotName[4]);
    Status = VcpFindPartition (SlotName, &BlockIo);
  }

  if (EFI_ERROR (Status) || (BlockIo == NULL) || (BlockIo->Media == NULL)) {
    DEBUG ((DEBUG_ERROR, "DEGAS VCP partition not found (slot=%c): %r\n",
            (CHAR8)ActiveSlot, Status));
    VcpPublishStatus ("part=none");
    // Retry while PartitionInfo handles are still being installed; otherwise
    // the partition really is absent and the answer is final.
    return !Enumerating;
  }

  if ((BlockIo->Media->BlockSize == 0) ||
      (BlockIo->Media->BlockSize > VCP_COVER_BYTES))
  {
    DEBUG ((DEBUG_ERROR, "DEGAS VCP unexpected block size %u\n",
            BlockIo->Media->BlockSize));
    VcpPublishStatus ("part=bad-blocksize");
    return TRUE;
  }

  Blocks    = VCP_COVER_BYTES / BlockIo->Media->BlockSize;
  ReadBytes = Blocks * BlockIo->Media->BlockSize;

  if ((BlockIo->Media->LastBlock + 1) < Blocks) {
    DEBUG ((DEBUG_ERROR,
            "DEGAS VCP %a too small: %lu blocks < %lu\n",
            PartName, (UINT64)(BlockIo->Media->LastBlock + 1),
            (UINT64)Blocks));
    VcpPublishStatus ("part=too-small");
    return TRUE;
  }

  Buffer = AllocatePages (EFI_SIZE_TO_PAGES (ReadBytes));
  if (Buffer == NULL) {
    DEBUG ((DEBUG_ERROR, "DEGAS VCP buffer allocation failed\n"));
    VcpPublishStatus ("part=no-memory");
    return TRUE;
  }

  Status = BlockIo->ReadBlocks (
                      BlockIo,
                      BlockIo->Media->MediaId,
                      0,
                      ReadBytes,
                      Buffer
                      );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "DEGAS VCP read %u bytes from %a failed: %r\n",
            (UINT32)ReadBytes, PartName, Status));
    AsciiSPrint (Text, sizeof (Text), "part=%a read=%r", PartName, Status);
    VcpPublishStatus (Text);
    FreePages (Buffer, EFI_SIZE_TO_PAGES (ReadBytes));
    return FALSE;
  }

  Parsed = VcpParseImage (Buffer, ReadBytes, &Info);
  Match  = Parsed &&
           (Info.FwSum == VCP_FW_FNV1A) &&
           (Info.DramSum == VCP_DRAM_FNV1A);

  DEBUG ((DEBUG_ERROR,
          "DEGAS VCP slot=%c part=%a parsed=%u fw=%u@%x sum=%08x%08x dram=%u@%x sum=%08x%08x match=%u\n",
          (CHAR8)ActiveSlot, PartName, Parsed,
          Info.FwSize, Info.FwOffset,
          (UINT32)(Info.FwSum >> 32), (UINT32)Info.FwSum,
          Info.DramSize, Info.DramOffset,
          (UINT32)(Info.DramSum >> 32), (UINT32)Info.DramSum,
          Match));

  DEBUG ((DEBUG_ERROR,
          "DEGAS VCP layout loader=%lx img=%x fw=%lx dram=%lx would-be-written=1\n",
          VCP_LOADER_PA, 0x32a00u, VCP_FIRMWARE_PA, VCP_DRAM_PA));

  AsciiSPrint (
    Text,
    sizeof (Text),
    "slot=%c part=%a parsed=%u fw=%u sum=%08x%08x dram=%u sum=%08x%08x match=%u",
    (CHAR8)ActiveSlot,
    PartName,
    Parsed,
    Info.FwSize,
    (UINT32)(Info.FwSum >> 32), (UINT32)Info.FwSum,
    Info.DramSize,
    (UINT32)(Info.DramSum >> 32), (UINT32)Info.DramSum,
    Match
    );
  // An unreadable image is not a final answer: it can be transient on a stack
  // that only just appeared, so let the notify retry once more.
  VcpPublishStatus (Text);
  FreePages (Buffer, EFI_SIZE_TO_PAGES (ReadBytes));
  return Parsed;
}

/**
  Count the handles that provide a protocol.

  The only BlockIo producer on this platform (UfsBlockIoTest) installs its
  protocol in BDS, after DXE dispatch, so the count at entry is normally zero.
  The driver therefore starts unconditionally (see the .inf depex comment) and
  arms a RegisterProtocolNotify to retry once the storage stack appears.
**/
STATIC
UINTN
VcpCountProtocol (
  IN EFI_GUID  *Guid
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *Handles;
  UINTN       Count;

  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (ByProtocol, Guid, NULL, &Count, &Handles);
  if (Handles != NULL) {
    FreePool (Handles);
  }

  return EFI_ERROR (Status) ? 0 : Count;
}

/**
  Publish the partition inspection result, once.

  BlockIo appears in BDS, long after DXE dispatch, so the entry point cannot
  conclude "no storage" from a single count. A RegisterProtocolNotify event
  retries the inspection when the storage stack (and with it PartitionInfo)
  arrives, then the event is closed so a later BlockIo churn cannot re-run a
  driver that is meant to be a one-shot read-only probe.
**/
STATIC
VOID
VcpRunInspection (
  IN CONST CHAR8  *Why
  )
{
  UINTN  BlockIoCount;
  UINTN  PartitionCount;
  CHAR8  Text[96];

  if (mDegasVcpInspected) {
    return;
  }

  BlockIoCount   = VcpCountProtocol (&gEfiBlockIoProtocolGuid);
  PartitionCount = VcpCountProtocol (&gEfiPartitionInfoProtocolGuid);

  DEBUG ((DEBUG_ERROR, "DEGAS VCP inspection blockio=%u part=%u trigger=%a\n",
          BlockIoCount, PartitionCount, Why));
  AsciiSPrint (Text, sizeof (Text), "dxe=1 blockio=%u part=%u",
               BlockIoCount, PartitionCount);
  VcpPublishVariable (L"OpdVcpBoot", Text);

  // BlockIo without PartitionInfo means the disk stack is only half up; wait
  // for the notify that follows PartitionDxe instead of reporting a false
  // negative and never looking again. The two states are kept distinct so a
  // serial/variable reader can tell "no storage driver" from "no partition
  // table yet".
  if ((BlockIoCount == 0) || (PartitionCount == 0)) {
    // The wait itself is not an attempt: a BlockIo that never appears must
    // keep the notify armed for as long as the boot allows.
    mDegasVcpDeferred = TRUE;
    VcpPublishStatus ((BlockIoCount == 0) ? "part=no-blockio" : "part=no-partinfo");
    return;
  }

  mDegasVcpAttempts++;
  mDegasVcpDeferred = FALSE;
  if (VcpInspectPartition (PartitionCount) || (mDegasVcpAttempts >= DEGAS_VCP_MAX_ATTEMPTS)) {
    mDegasVcpInspected = TRUE;
    return;
  }

  // The stack answered but the image was not readable yet: keep the notify
  // armed for another attempt instead of recording a false final state.
  mDegasVcpDeferred = (mDegasVcpBlockIoEvent != NULL) || (mDegasVcpPartInfoEvent != NULL);
}

// Close whichever notify is still armed. Called on every terminal outcome so
// no event keeps a live callback into this driver.
STATIC
VOID
VcpCloseNotifies (
  VOID
  )
{
  if (mDegasVcpBlockIoEvent != NULL) {
    if (!EFI_ERROR (gBS->CloseEvent (mDegasVcpBlockIoEvent))) {
      mDegasVcpBlockIoEvent = NULL;
    }
  }

  if (mDegasVcpPartInfoEvent != NULL) {
    if (!EFI_ERROR (gBS->CloseEvent (mDegasVcpPartInfoEvent))) {
      mDegasVcpPartInfoEvent = NULL;
    }
  }

  mDegasVcpDeferred = FALSE;
}

STATIC
VOID
EFIAPI
VcpBlockIoNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  (VOID)Context;

  if (!mDegasVcpDeferred || mDegasVcpInspected) {
    return;
  }

  if ((Event != mDegasVcpBlockIoEvent) && (Event != mDegasVcpPartInfoEvent)) {
    return;
  }

  // Either protocol arriving can be the last piece: rerun the full check and
  // let VcpRunInspection decide whether the result is final.
  VcpRunInspection ("notify");
  if (mDegasVcpInspected) {
    VcpCloseNotifies ();
  }
}

// Create + register one protocol notify. Failure is reported but never fatal:
// the driver still performs a direct inspection at entry.
STATIC
VOID
VcpArmNotify (
  IN  EFI_GUID   *Guid,
  OUT EFI_EVENT  *Event
  )
{
  EFI_STATUS  Status;

  *Event = NULL;
  Status = gBS->CreateEvent (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  VcpBlockIoNotify,
                  NULL,
                  Event
                  );
  if (EFI_ERROR (Status)) {
    *Event = NULL;
    DEBUG ((DEBUG_ERROR, "DEGAS VCP cannot create notify for %g: %r\n", Guid, Status));
    return;
  }

  Status = gBS->RegisterProtocolNotify (Guid, *Event, &mDegasVcpRegistration);
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (*Event);
    *Event = NULL;
    DEBUG ((DEBUG_ERROR, "DEGAS VCP cannot register notify for %g: %r\n", Guid, Status));
  }
}

EFI_STATUS
EFIAPI
DegasVcpEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  (VOID)ImageHandle;
  (VOID)SystemTable;

  // Arm the notifies before the first look so a protocol installed between the
  // count and the registration cannot be missed.
  VcpArmNotify (&gEfiBlockIoProtocolGuid, &mDegasVcpBlockIoEvent);
  VcpArmNotify (&gEfiPartitionInfoProtocolGuid, &mDegasVcpPartInfoEvent);
  mDegasVcpDeferred = TRUE;

  VcpRunInspection ("entry");

  // The stack was already up: the result is final, so no notify may keep a
  // live callback into this image.
  if (mDegasVcpInspected) {
    VcpCloseNotifies ();
  }

#if defined (DEGAS_VCP_PROBE) && (DEGAS_VCP_PROBE + 0)
  VcpProbeTcm ();
#endif

#if defined (DEGAS_VCP_PROBE_RESV) && (DEGAS_VCP_PROBE_RESV + 0)
  VcpProbeReserved ();
#endif

  return EFI_SUCCESS;
}
