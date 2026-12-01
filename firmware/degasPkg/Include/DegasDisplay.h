#ifndef DEGAS_DISPLAY_H
#define DEGAS_DISPLAY_H
//
// Single source of truth for the OPD2407 display-memory layout and for the
// geometry the firmware is allowed to publish or accept.
//
// Two different "framebuffer" numbers appear in this firmware, and they are
// NOT two competing truths: they are two windows of one reserved span, and
// mixing them up is what produced the 2800x2000/11264-vs-1220x2712/4992
// disagreement between DegasGopDxe and everything else.
//
//   UEFI memory map (MemoryMapLib "Display Reserved", matches iomem
//   "f93af000-ffffefff : reserved"):
//       [0x0f93af000, 0x0fffff000)   0x6c50000 bytes
//
//   Inside that span, the ATAG video window that LK hands to Android and that
//   the kernel device tree describes (atag,videolfb-fb_base_l = 0xfcc2f000,
//   vramSize 0x33d0000):
//       [0x0fcc2f000, 0x0fffff000)   0x33d0000 bytes
//
// The split is exact: 0x6c50000 - 0x33d0000 = 0x3880000 and
// 0x0f93af000 + 0x3880000 = 0x0fcc2f000.
//
// Proven handoff contract (archive: LK-FRAMEBUFFER-ANALYSIS.md, reproduced
// from the retained LK log and the stock BL2_EXT disassembly): layer 0 base
// 0xfcc2f000, pitch 4992, visible 1220x2712, aligned 1248x2720, 32 bpp,
// pixel word 0xAARRGGBB little-endian.
//
// The OVL layer-base register (0x14402f40) is LK/vendor-owned and may hold
// either window start depending on the boot phase, while the OVL pitch
// register (0x14402044) holds whichever pitch that layer was programmed
// with. Guards therefore validate "one of the supported geometries" instead
// of a single hard-coded constant, and every stride used for addressing is
// taken from the published mode, never from a literal.
//

// Whole reserved span.
#define DEGAS_DISPLAY_RESERVED_BASE   0x0f93af000ULL
#define DEGAS_DISPLAY_RESERVED_SIZE   0x006c50000ULL
#define DEGAS_DISPLAY_RESERVED_END    (DEGAS_DISPLAY_RESERVED_BASE + DEGAS_DISPLAY_RESERVED_SIZE)

// Window inside the span that the GOP publishes and the kernel scans.
#define DEGAS_DISPLAY_VRAM_BASE       0x0fcc2f000ULL
#define DEGAS_DISPLAY_VRAM_SIZE       0x0033d0000ULL
#define DEGAS_DISPLAY_VRAM_END        (DEGAS_DISPLAY_VRAM_BASE + DEGAS_DISPLAY_VRAM_SIZE)

// Published mode (must match degas.dsc PcdFrameBuffer*; checked at runtime by
// DegasGopDxe so the .dsc and this header cannot drift apart silently).
#define DEGAS_DISPLAY_WIDTH           1220U
#define DEGAS_DISPLAY_HEIGHT          2712U
#define DEGAS_DISPLAY_COLOR_DEPTH     32U
#define DEGAS_DISPLAY_PPSL            1248U
#define DEGAS_DISPLAY_PITCH           (DEGAS_DISPLAY_PPSL * 4U)   // 4992

// Alternative geometry seen in the OVL registers. The 2800x2000 panel with a
// 2816-pixel (11264-byte) scan line is the tablet's native panel configuration
// and appeared in an earlier build of this same driver; a guard that rejects
// it turns a perfectly drawable surface into EFI_UNSUPPORTED.
#define DEGAS_DISPLAY_ALT_WIDTH       2800U
#define DEGAS_DISPLAY_ALT_HEIGHT      2000U
#define DEGAS_DISPLAY_ALT_PPSL        2816U
#define DEGAS_DISPLAY_ALT_PITCH       (DEGAS_DISPLAY_ALT_PPSL * 4U)  // 11264

// OVL layer base / pitch registers shared by both layers.
#define DEGAS_OVL0_BASE_REG           0x14402f40U
#define DEGAS_OVL1_BASE_REG           0x14602f40U
#define DEGAS_OVL0_PITCH_REG          0x14402044U
#define DEGAS_OVL1_PITCH_REG          0x14602044U
#define DEGAS_OVL_PITCH_MASK          0x0000ffffU
#define DEGAS_OVL_CONST_BLEND         0x10000000U

// A pitch is usable only if the platform can legitimately hand it off;
// anything else means the register was not programmed by LK/the vendor driver
// and must not be trusted as a stride.
STATIC BOOLEAN
DegasDisplayPitchSupported (
  IN UINT32  Pitch
  )
{
  return (Pitch == DEGAS_DISPLAY_PITCH) || (Pitch == DEGAS_DISPLAY_ALT_PITCH);
}

// Height that belongs to a supported pitch, or 0 when unsupported.
STATIC UINT32
DegasDisplayHeightForPitch (
  IN UINT32  Pitch
  )
{
  if (Pitch == DEGAS_DISPLAY_PITCH) {
    return DEGAS_DISPLAY_HEIGHT;
  }

  if (Pitch == DEGAS_DISPLAY_ALT_PITCH) {
    return DEGAS_DISPLAY_ALT_HEIGHT;
  }

  return 0;
}

// True when [Address, Address+Bytes) lies inside the reserved display span.
STATIC BOOLEAN
DegasDisplayInReserved (
  IN UINT64  Address,
  IN UINT64  Bytes
  )
{
  if ((Bytes == 0) || (Address < DEGAS_DISPLAY_RESERVED_BASE)) {
    return FALSE;
  }

  if (Address >= DEGAS_DISPLAY_RESERVED_END) {
    return FALSE;
  }

  return Bytes <= (DEGAS_DISPLAY_RESERVED_END - Address);
}

// True when the geometry is the one this firmware publishes. FixedPcd values
// are not constant expressions, so this is a runtime check; keeping it here
// lets any module assert the same invariant.
STATIC BOOLEAN
DegasDisplayGeometryConsistent (
  IN UINT32  Width,
  IN UINT32  Height,
  IN UINT32  ColorDepth,
  IN UINT32  PixelsPerScanLine
  )
{
  return (Width == DEGAS_DISPLAY_WIDTH) &&
         (Height == DEGAS_DISPLAY_HEIGHT) &&
         (ColorDepth == DEGAS_DISPLAY_COLOR_DEPTH) &&
         (PixelsPerScanLine == DEGAS_DISPLAY_PPSL);
}

#endif
