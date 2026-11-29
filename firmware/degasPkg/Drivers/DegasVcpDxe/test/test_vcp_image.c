/*
 * Host test for the VCP container parser.  Build and run:
 *
 *   make -C firmware/degasPkg/Drivers/DegasVcpDxe/test \
 *        VCP_IMG=/path/to/vcp_a.img
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

typedef uint8_t  UINT8;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef uintptr_t UINTN;
typedef int      BOOLEAN;
typedef char     CHAR8;

#ifndef TRUE
#define TRUE  1
#define FALSE 0
#endif

#define VCP_INLINE static inline
#include "../VcpImage.h"

int
main (
  int   Argc,
  char  **Argv
  )
{
  FILE          *File;
  long           Size;
  UINT8         *Buffer;
  VCP_IMAGE_INFO Info;
  BOOLEAN        Parsed;
  int            Result;

  if (Argc != 2) {
    fprintf (stderr, "usage: %s <vcp_a.img>\n", Argv[0]);
    return 2;
  }

  File = fopen (Argv[1], "rb");
  if (File == NULL) {
    perror (Argv[1]);
    return 2;
  }

  if ((fseek (File, 0, SEEK_END) != 0) || ((Size = ftell (File)) <= 0) ||
      (fseek (File, 0, SEEK_SET) != 0))
  {
    fprintf (stderr, "%s: cannot size file\n", Argv[1]);
    fclose (File);
    return 2;
  }

  Buffer = malloc ((size_t)Size);
  if ((Buffer == NULL) || (fread (Buffer, 1, (size_t)Size, File) != (size_t)Size)) {
    fprintf (stderr, "%s: cannot read file\n", Argv[1]);
    free (Buffer);
    fclose (File);
    return 2;
  }

  fclose (File);

  Parsed = VcpParseImage (Buffer, (UINTN)Size, &Info);

  printf ("parsed=%d fw=%u@0x%x sum=%016llx dram=%u@0x%x sum=%016llx\n",
          Parsed,
          Info.FwSize, Info.FwOffset,
          (unsigned long long)Info.FwSum,
          Info.DramSize, Info.DramOffset,
          (unsigned long long)Info.DramSum);

  Result = 0;

  if (!Parsed) {
    fprintf (stderr, "FAIL: container not parsed\n");
    Result = 1;
  } else if ((Info.FwSum != VCP_FW_FNV1A) || (Info.DramSum != VCP_DRAM_FNV1A)) {
    fprintf (stderr, "FAIL: payload checksum mismatch\n");
    Result = 1;
  } else {
    printf ("PASS: sizes and checksums match the pinned vcp_a image\n");
  }

  free (Buffer);
  return Result;
}
