#ifndef OPD_LINUX_BOOT_H_
#define OPD_LINUX_BOOT_H_

// The UEFI Android boot-v4 payload occupies only the first few MiB of the
// active boot slot (boot_suffix from misc); the tail lives in that same slot.
// Keep this table well clear of it; the packager validates all ranges.
#define OPD_LINUX_TAIL_OFFSET   0x00700000ULL
#define OPD_LINUX_TAIL_MAGIC    0x4C44504FU  // "OPDL" in little-endian bytes
#define OPD_LINUX_TAIL_VERSION  1U
#define OPD_LINUX_PAGE_SIZE     0x1000ULL

typedef struct {
  UINT32 Magic;
  UINT32 Version;
  UINT32 HeaderSize;
  UINT32 Reserved;
  UINT64 KernelOffset;
  UINT64 KernelSize;
  UINT64 DtbOffset;
  UINT64 DtbSize;
  UINT64 InitrdOffset;
  UINT64 InitrdSize;
  UINT64 CmdlineOffset;
  UINT64 CmdlineSize;
} OPD_LINUX_TAIL;

#endif
