/*
 * MediaTek VCP firmware container parser (shared by DXE and host tests).
 *
 * The vcp_a/vcp_b partition holds a sequence of 0x200-byte headers, each
 * followed by its payload and padded to 0x10:
 *
 *   struct { UINT32 Magic; UINT32 Size; CHAR8 Name[32]; ... }
 *
 * Only the two parts the VCP needs are of interest here; the certificates
 * between them are deliberately skipped.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef DEGAS_VCP_IMAGE_H_
#define DEGAS_VCP_IMAGE_H_

#ifndef VCP_INLINE
#define VCP_INLINE static inline
#endif

/* EDK2 annotates parameters with IN/OUT/CONST; keep the parser compilable in
 * a plain host test without pulling in Uefi.h. */
#ifndef IN
#define IN
#endif
#ifndef OUT
#define OUT
#endif
#ifndef CONST
#define CONST const
#endif

#define VCP_IMAGE_MAGIC     0x58881688u
#define VCP_PART_HEADER     0x200u
#define VCP_PART_ALIGN      0x10u
#define VCP_PART_NAME_MAX   32u

#define VCP_FW_SIZE         0x30a00u
#define VCP_DRAM_SIZE       0x1aa58du

/* FNV-1a over the payloads of the known-good vcp_a image (a slot).  This is
 * an integrity check for truncation/corruption, not a signature check: the
 * container's own certificates are not verified here. */
#define VCP_FW_FNV1A        0x3c9c128e4ae8d91aull
#define VCP_DRAM_FNV1A      0xe24228eb028c1fdfull

typedef struct {
  UINT32    FwOffset;
  UINT32    FwSize;
  UINT32    DramOffset;
  UINT32    DramSize;
  UINT64    FwSum;
  UINT64    DramSum;
} VCP_IMAGE_INFO;

VCP_INLINE
UINT32
VcpLe32 (
  IN CONST UINT8  *P
  )
{
  return (UINT32)P[0] | ((UINT32)P[1] << 8) |
         ((UINT32)P[2] << 16) | ((UINT32)P[3] << 24);
}

VCP_INLINE
UINT64
VcpFnv1a64 (
  IN CONST UINT8  *P,
  IN UINTN         Len
  )
{
  UINT64  Hash = 0xcbf29ce484222325ull;
  UINTN   Index;

  for (Index = 0; Index < Len; Index++) {
    Hash ^= P[Index];
    Hash *= 0x100000001b3ull;
  }

  return Hash;
}

/* Compare a NUL-padded GPT/container name field with an ASCII string. */
VCP_INLINE
BOOLEAN
VcpNameEq (
  IN CONST UINT8  *Field,
  IN CONST CHAR8  *Want
  )
{
  UINTN  Index;

  for (Index = 0; Index < VCP_PART_NAME_MAX; Index++) {
    if (Want[Index] == 0) {
      return (BOOLEAN)(Field[Index] == 0);
    }

    if (Field[Index] != (UINT8)Want[Index]) {
      return FALSE;
    }
  }

  return FALSE;
}

/**
  Parse the VCP container and locate the firmware and DRAM payloads.

  @param[in]  Buffer  Container bytes starting at the first part header.
  @param[in]  Length  Number of valid bytes in Buffer.
  @param[out] Info    Offsets, sizes and FNV-1a sums of both payloads.

  @retval TRUE   Both expected parts were found with the known sizes.
  @retval FALSE  The container is malformed or an expected part is absent.
**/
VCP_INLINE
BOOLEAN
VcpParseImage (
  IN  CONST UINT8   *Buffer,
  IN  UINTN          Length,
  OUT VCP_IMAGE_INFO *Info
  )
{
  UINTN   Offset;
  UINT32  Size;
  UINT32  Guard;

  Info->FwOffset   = 0;
  Info->FwSize     = 0;
  Info->DramOffset = 0;
  Info->DramSize   = 0;
  Info->FwSum      = 0;
  Info->DramSum    = 0;

  Offset = 0;

  for (Guard = 0; Guard < 16; Guard++) {
    if (Offset + VCP_PART_HEADER > Length) {
      break;
    }

    if (VcpLe32 (Buffer + Offset) != VCP_IMAGE_MAGIC) {
      break;
    }

    Size = VcpLe32 (Buffer + Offset + 4);
    if (Size == 0) {
      break;
    }

    if ((UINTN)Size > Length - Offset - VCP_PART_HEADER) {
      return FALSE;
    }

    if (VcpNameEq (Buffer + Offset + 8, "tinysys-vcp-RV55_A")) {
      Info->FwOffset = (UINT32)(Offset + VCP_PART_HEADER);
      Info->FwSize   = Size;
    } else if (VcpNameEq (Buffer + Offset + 8, "tinysys-vcp-RV55_A_dram")) {
      Info->DramOffset = (UINT32)(Offset + VCP_PART_HEADER);
      Info->DramSize   = Size;
    }

    Offset += VCP_PART_HEADER + Size;
    Offset  = (Offset + (VCP_PART_ALIGN - 1)) & ~(UINTN)(VCP_PART_ALIGN - 1);
  }

  if ((Info->FwSize != VCP_FW_SIZE) || (Info->DramSize != VCP_DRAM_SIZE)) {
    return FALSE;
  }

  Info->FwSum   = VcpFnv1a64 (Buffer + Info->FwOffset, Info->FwSize);
  Info->DramSum = VcpFnv1a64 (Buffer + Info->DramOffset, Info->DramSize);

  return TRUE;
}

#endif /* DEGAS_VCP_IMAGE_H_ */
