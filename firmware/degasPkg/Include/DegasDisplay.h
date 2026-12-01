#ifndef DEGAS_DISPLAY_H
#define DEGAS_DISPLAY_H
//
// Single source of truth for the OPD2407 display-memory layout and for the
// geometry this firmware publishes or accepts.
//
// OPD2407 hands off ONE landscape surface at the start of the Display Reserved
// span, and four independent observations agree on it:
//
//   DT   opd2407-frontrear.dts, /framebuffer@fc16f000 (simple-framebuffer):
//          reg    = <0x00 0xf93af000 0x00 0x6c50000>
//          width  = <0xaf0> (2800), height = <0x7d0> (2000)
//          stride = <0x2c00> (11264)
//        and the panel node is compatible = "oplus,nt36532w-2800x2000".
//   LK   retained log: "OVL0 L0 con=000021ff ... pitch=00002c00 addr=f93af000"
//        (the OVL layer-base register 0x14402f40 and pitch register 0x14402044
//        hold exactly these values when UEFI starts).
//   UEFI on-device pstore: "OPD FB base=F93AF000 w=2800 h=2000 bpp=32
//        stride=2816 size=157C000 region=6C50000".
//   LK   mblock: start 0xf93af000, size 0x6c50000, name:framebuffer; ATAG
//        videolfb fb_base=0xf93af000, vram=0x6c50000.
//
// 2800 visible pixels with a 2816-pixel (11264-byte) aligned scan line is the
// proven layout; one aligned frame is 11264 * 2000 = 0x157C000 bytes and the
// reservation holds several of them.
//
// The 1220x2712 / 1248-pixel / 4992-byte / 0xfcc2f000 combination that this
// platform package inherited from the Xiaomi 14T ("degas", MT6897) template and
// from docs/LK-FRAMEBUFFER-ANALYSIS.md describes the 14T's LK handoff, not this
// device. It is kept below only as a tolerated alternative so an un-repointed
// .dsc still passes the guards instead of refusing to draw; nothing in this
// firmware publishes it any more.
//
// Consequences that used to be spread across modules as literals:
//   * every stride used for addressing comes from the published mode
//     (Mode->Info->PixelsPerScanLine * 4), never from a literal;
//   * a guard accepts either supported pitch at a base inside the reserved
//     span, because the OVL registers are LK-owned and phase-dependent;
//   * the published base is the start of the reserved span, which is where the
//     OVL actually scans.
//

// Whole reserved span ("Display Reserved" in the UEFI memory map).
#define DEGAS_DISPLAY_RESERVED_BASE   0x0f93af000ULL
#define DEGAS_DISPLAY_RESERVED_SIZE   0x006c50000ULL
#define DEGAS_DISPLAY_RESERVED_END    (DEGAS_DISPLAY_RESERVED_BASE + DEGAS_DISPLAY_RESERVED_SIZE)

// Published surface: the OVL layer starts at the reserved base.
#define DEGAS_DISPLAY_VRAM_BASE       DEGAS_DISPLAY_RESERVED_BASE
#define DEGAS_DISPLAY_VRAM_SIZE       DEGAS_DISPLAY_RESERVED_SIZE
#define DEGAS_DISPLAY_VRAM_END        DEGAS_DISPLAY_RESERVED_END

// Published mode (must match degas.dsc PcdFrameBuffer*; checked at runtime by
// DegasGopDxe so the .dsc and this header cannot drift apart silently).
#define DEGAS_DISPLAY_WIDTH           2800U
#define DEGAS_DISPLAY_HEIGHT          2000U
#define DEGAS_DISPLAY_COLOR_DEPTH     32U
#define DEGAS_DISPLAY_PPSL            2816U
#define DEGAS_DISPLAY_PITCH           (DEGAS_DISPLAY_PPSL * 4U)   // 11264
#define DEGAS_DISPLAY_FRAME_BYTES     ((UINT64)DEGAS_DISPLAY_PITCH * DEGAS_DISPLAY_HEIGHT) // 0x157C000

// Xiaomi 14T donor geometry. Accepted by the guards so a stale .dsc cannot make
// the firmware refuse to draw, but never published by this build.
#define DEGAS_DISPLAY_ALT_BASE        0x0fcc2f000ULL
#define DEGAS_DISPLAY_ALT_WIDTH       1220U
#define DEGAS_DISPLAY_ALT_HEIGHT      2712U
#define DEGAS_DISPLAY_ALT_PPSL        1248U
#define DEGAS_DISPLAY_ALT_PITCH       (DEGAS_DISPLAY_ALT_PPSL * 4U)  // 4992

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

// Width that belongs to a supported pitch, or 0 when unsupported.
STATIC UINT32
DegasDisplayWidthForPitch (
  IN UINT32  Pitch
  )
{
  if (Pitch == DEGAS_DISPLAY_PITCH) {
    return DEGAS_DISPLAY_WIDTH;
  }

  if (Pitch == DEGAS_DISPLAY_ALT_PITCH) {
    return DEGAS_DISPLAY_ALT_WIDTH;
  }

  return 0;
}

// Pixels-per-scan-line that belongs to a supported pitch, or 0 when unsupported.
STATIC UINT32
DegasDisplayPpslForPitch (
  IN UINT32  Pitch
  )
{
  if (Pitch == DEGAS_DISPLAY_PITCH) {
    return DEGAS_DISPLAY_PPSL;
  }

  if (Pitch == DEGAS_DISPLAY_ALT_PITCH) {
    return DEGAS_DISPLAY_ALT_PPSL;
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

// True when the geometry is one this platform can hand off (the published one
// or the tolerated donor alternative). Used by the guards, which must not turn
// a legitimate register state into "refuse to draw".
STATIC BOOLEAN
DegasDisplayGeometrySupported (
  IN UINT32  Width,
  IN UINT32  Height,
  IN UINT32  ColorDepth,
  IN UINT32  PixelsPerScanLine
  )
{
  // Both handoff geometries are 32 bpp.
  if (ColorDepth != DEGAS_DISPLAY_COLOR_DEPTH) {
    return FALSE;
  }

  return ((Width == DEGAS_DISPLAY_WIDTH) &&
          (Height == DEGAS_DISPLAY_HEIGHT) &&
          (PixelsPerScanLine == DEGAS_DISPLAY_PPSL)) ||
         ((Width == DEGAS_DISPLAY_ALT_WIDTH) &&
          (Height == DEGAS_DISPLAY_ALT_HEIGHT) &&
          (PixelsPerScanLine == DEGAS_DISPLAY_ALT_PPSL));
}

#endif
